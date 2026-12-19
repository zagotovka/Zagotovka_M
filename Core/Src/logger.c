#include "FreeRTOS.h"
#include "message_buffer.h"
#include "task.h"
#include "cmsis_os2.h"
#include "db.h"
#include "main.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

extern UART_HandleTypeDef huart3;
extern struct dbSettings SetSettings;
void SetSettingsConfig(void);

MessageBufferHandle_t xMessageBuffer = NULL;
volatile uint32_t g_log_filter_mask = LOG_MASK_ALL;

/* Счётчик строк, отброшенных из-за переполнения xMessageBuffer (send с
 * нулевым таймаутом). Показывает потери до UART, невидимые в tio. */
static volatile uint32_t s_log_drops = 0;

/* ---- Кольцевой буфер для веб-просмотра логов ---------------------------- */
static char              *s_log_ring      = NULL;   /* pvPortMalloc(LOG_RING_SIZE) */
static volatile uint32_t  s_log_write_pos = 0;      /* монотонный курсор записи */

typedef struct {
    TaskHandle_t task_handle;
    char buffer[192];
    uint16_t len;
} TaskLogBuffer_t;

static TaskLogBuffer_t g_task_bufs[32];// было 16

const char* cat_prefixes[] = {
    "[SYSTEM] ",
    "[MQTT] ",
    "[NET] ",
    "[GSM] ",
    "[SCHEDULER] ",
    "[SENSORS] ",
    "[PID] ",
    "[SETTINGS] ",
    "[ETH] ",
    "[PHY] ",
    "[Z2M] ",
    "[OTA] "
};

const char* logger_get_category_name(LogCategory_t cat) {
    switch(cat) {
        case LOG_CAT_SYSTEM:    return "SYSTEM";
        case LOG_CAT_MQTT:      return "MQTT";
        case LOG_CAT_NET:       return "NET";
        case LOG_CAT_GSM:       return "GSM";
        case LOG_CAT_SCHEDULER: return "SCHEDULER";
        case LOG_CAT_SENSORS:   return "SENSORS";
        case LOG_CAT_PID:       return "PID";
        case LOG_CAT_SETTINGS:  return "SETTINGS";
        case LOG_CAT_ETH:       return "ETH";
        case LOG_CAT_PHY:       return "PHY";
        case LOG_CAT_Z2M:       return "Z2M";
        case LOG_CAT_OTA:       return "OTA";
        default:                return "UNKNOWN";
    }
}

void logger_init(void) {
    static uint8_t s_logger_inited = 0;
    if (s_logger_inited) return;          /* повторный вызов не перезаписывает указатели */
    s_logger_inited = 1;

    xMessageBuffer = xMessageBufferCreate(4096);
    if (xMessageBuffer == NULL) {
        printf("[SYSTEM] WARN: log message buffer alloc failed - FreeRTOS log queue disabled\r\n");
    }
    memset(g_task_bufs, 0, sizeof(g_task_bufs));

    /* Один раз за всё время работы, из кучи — не из .bss (там свободно
     * 64 байта на весь проект, линкер-ASSERT заблокирует static-массив).
     * Неудача не фатальна: UART3-логирование продолжит работать как
     * раньше, просто веб-вьюер будет пуст. */
    s_log_ring = pvPortMalloc(LOG_RING_SIZE);
    if (s_log_ring == NULL) {
        printf("[SYSTEM] WARN: log ring alloc failed (%u B) - web log viewer disabled\r\n",
               (unsigned)LOG_RING_SIZE);
    }
}

void logger_set_mask(uint32_t mask) {
    g_log_filter_mask = mask;
    SetSettings.log_filter_mask = mask;
}

uint32_t logger_get_mask(void) {
    return g_log_filter_mask;
}

uint32_t logger_get_drop_count(void) {
    return s_log_drops;
}

void logger_save_mask(void) {
    SetSettings.log_filter_mask = g_log_filter_mask;
    SetSettingsConfig();
}

void logger_send(LogCategory_t cat, const char *fmt, ...) {
    if (cat >= LOG_CAT_COUNT) return;

    // Fast path: all categories disabled → skip formatting + buffer work
    if (g_log_filter_mask == 0) return;

    // Quick runtime check
    if (!(g_log_filter_mask & (1u << cat))) {
        return;
    }

    char buf[192 + 2];
    buf[0] = (char)cat;

    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(buf + 1, sizeof(buf) - 2, fmt, args);
    va_end(args);

    if (len > 0) {
        int total_len = len + 1; // cat + chars
        if (total_len >= (int)sizeof(buf)) {
            total_len = sizeof(buf) - 1;
        }
        buf[total_len] = '\0';
        total_len++; // include null terminator

        if (xMessageBuffer != NULL) {
            /* Несколько задач-писателей (WebServerTask/CronTask/GSM/Sensors...)
             * могут вызвать logger_send() одновременно. xMessageBuffer
             * официально небезопасен для нескольких писателей без внешней
             * синхронизации (см. документацию FreeRTOS) — без критической
             * секции гонка может повредить границы сообщений в потоке,
             * из-за чего читатель (StartLoggerTask) видит "задвоенные" или
             * оборванные строки. Блокировка короткая (block time = 0). */
            taskENTER_CRITICAL();
            if (xMessageBufferSend(xMessageBuffer, buf, total_len, 0) == 0) {
                s_log_drops++;
            }
            taskEXIT_CRITICAL();
        } else {
            // Before scheduler: print directly to UART
            HAL_UART_Transmit(&huart3, (uint8_t*)cat_prefixes[cat], strlen(cat_prefixes[cat]), 50);
            HAL_UART_Transmit(&huart3, (uint8_t*)(buf + 1), strlen(buf + 1), 200);
        }
    }
}

static TaskLogBuffer_t* get_task_buffer(void) {
    /* Без этой проверки printf() до старта планировщика (до osKernelStart)
     * попадал в полный пайплайн: буферизация в g_task_bufs, парсинг
     * префикса, memcpy в send_buf, xMessageBufferSend/HAL_UART_Transmit
     * с cat_prefixes. В результате первый символ \r\n оказывался
     * записанным по нулевому указателю → corruption word[0] ITCM.
     * Теперь до запуска планировщика всегда safe path — прямой
     * HAL_UART_Transmit в __io_putchar. */
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
        return NULL;
    }

    TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    if (current_task == NULL) {
        return NULL;
    }

    int num_bufs = sizeof(g_task_bufs) / sizeof(g_task_bufs[0]);

    // Quick search without critical section
    for (int i = 0; i < num_bufs; i++) {
        if (g_task_bufs[i].task_handle == current_task) {
            return &g_task_bufs[i];
        }
    }

    // Not found, allocate a slot in critical section
    TaskLogBuffer_t *allocated = NULL;
    taskENTER_CRITICAL();
    // Re-check inside critical section
    for (int i = 0; i < num_bufs; i++) {
        if (g_task_bufs[i].task_handle == current_task) {
            allocated = &g_task_bufs[i];
            break;
        }
    }
    if (!allocated) {
        for (int i = 0; i < num_bufs; i++) {
            if (g_task_bufs[i].task_handle == NULL) {
                g_task_bufs[i].task_handle = current_task;
                g_task_bufs[i].len = 0;
                allocated = &g_task_bufs[i];
                break;
            }
        }
    }
    taskEXIT_CRITICAL();
    return allocated;
}

static LogCategory_t parse_category_from_string(const char *str, int *prefix_len) {
    if (strncmp(str, "[SYSTEM]", 8) == 0) { *prefix_len = 8; return LOG_CAT_SYSTEM; }
    if (strncmp(str, "[MQTT]", 6) == 0) { *prefix_len = 6; return LOG_CAT_MQTT; }
    if (strncmp(str, "[NET]", 5) == 0) { *prefix_len = 5; return LOG_CAT_NET; }
    if (strncmp(str, "[GSM]", 5) == 0) { *prefix_len = 5; return LOG_CAT_GSM; }
    if (strncmp(str, "[SCHEDULER]", 11) == 0) { *prefix_len = 11; return LOG_CAT_SCHEDULER; }
    if (strncmp(str, "[SENSORS]", 9) == 0) { *prefix_len = 9; return LOG_CAT_SENSORS; }
    if (strncmp(str, "[PID]", 5) == 0) { *prefix_len = 5; return LOG_CAT_PID; }
    if (strncmp(str, "[SETTINGS]", 10) == 0) { *prefix_len = 10; return LOG_CAT_SETTINGS; }
    if (strncmp(str, "[ETH]", 5) == 0) { *prefix_len = 5; return LOG_CAT_ETH; }
    if (strncmp(str, "[PHY]", 5) == 0) { *prefix_len = 5; return LOG_CAT_PHY; }
    if (strncmp(str, "[OTA]", 5) == 0) { *prefix_len = 5; return LOG_CAT_OTA; }
    *prefix_len = 0;
    return LOG_CAT_SYSTEM;
}

int __io_putchar(int ch) {
    // If inside interrupt, send directly to UART to avoid blocking or FreeRTOS API calls
    if (__get_IPSR() != 0) {
        uint8_t c = (uint8_t)ch;
        HAL_UART_Transmit(&huart3, &c, 1, 10);
        return ch;
    }

    // Fast path: all categories disabled → skip buffer allocation, parsing, etc.
    if (g_log_filter_mask == 0) return ch;

    TaskLogBuffer_t *buf = get_task_buffer();
    if (!buf) {
        uint8_t c = (uint8_t)ch;
        HAL_UART_Transmit(&huart3, &c, 1, 10);
        return ch;
    }

    buf->buffer[buf->len++] = (char)ch;

    if (ch == '\n' || buf->len >= 190) {
        // null-terminate temporarily for string parsing
        buf->buffer[buf->len] = '\0';

        int pfx_len = 0;
        LogCategory_t cat = parse_category_from_string(buf->buffer, &pfx_len);

        if (g_log_filter_mask & (1u << cat)) {
            char *msg_start = buf->buffer;
            int msg_len = buf->len;

            if (pfx_len > 0) {
                msg_start += pfx_len;
                msg_len -= pfx_len;
                // Skip spaces after prefix
                while (msg_len > 0 && isspace((unsigned char)*msg_start)) {
                    msg_start++;
                    msg_len--;
                }
            }

            char send_buf[192 + 16];
            send_buf[0] = (char)cat;
            memcpy(send_buf + 1, msg_start, msg_len);

            int send_len = msg_len;
            if (buf->len >= 190 && ch != '\n') {
                const char* trunc = " [TRUNCATED]\n";
                int trunc_len = strlen(trunc);
                memcpy(send_buf + 1 + send_len, trunc, trunc_len);
                send_len += trunc_len;
            }
            send_buf[1 + send_len] = '\0';

            if (xMessageBuffer != NULL) {
                /* См. комментарий в logger_send(): несколько задач-писателей,
                 * xMessageBuffer требует критической секции вокруг send. */
                taskENTER_CRITICAL();
                if (xMessageBufferSend(xMessageBuffer, send_buf, send_len + 2, 0) == 0) {
                    s_log_drops++;
                }
                taskEXIT_CRITICAL();
            } else {
                // Before scheduler: print directly to UART
                HAL_UART_Transmit(&huart3, (uint8_t*)cat_prefixes[cat], strlen(cat_prefixes[cat]), 50);
                HAL_UART_Transmit(&huart3, (uint8_t*)msg_start, send_len, 200);
            }
        }
        buf->len = 0;
    }
    return ch;
}

/* ---- Кольцевой буфер для веб-просмотра логов ----------------------------
 * Один писатель (StartLoggerTask), один читатель (WebServerTask).
 * Курсор = монотонное число записанных байт, никаких индексов head/tail
 * и проблем с обёрткой курсора. */

void logger_ring_push(const char *data, int len) {
    if (s_log_ring == NULL || len <= 0) return;
    if ((uint32_t)len > LOG_RING_SIZE) {          /* защита от аномально длинной строки */
        data += (len - LOG_RING_SIZE);
        len = (int)LOG_RING_SIZE;
    }

    taskENTER_CRITICAL();                         /* короткая секция: максимум 1 КБ memcpy */
    uint32_t pos   = s_log_write_pos % LOG_RING_SIZE;
    uint32_t first = LOG_RING_SIZE - pos;         /* сколько влезает до конца кольца */
    if ((uint32_t)len <= first) {
        memcpy(s_log_ring + pos, data, (size_t)len);
    } else {
        memcpy(s_log_ring + pos, data, first);
        memcpy(s_log_ring, data + first, (size_t)len - first);
    }
    s_log_write_pos += (uint32_t)len;
    taskEXIT_CRITICAL();
}

void logger_ring_read(uint32_t since, char *out, size_t out_cap,
                      size_t *out_len, uint32_t *cursor, bool *dropped) {
    if (out_len) *out_len = 0;
    if (cursor)  *cursor  = 0;
    if (dropped) *dropped = false;
    if (s_log_ring == NULL || out == NULL || out_cap == 0) return;
    if (out_cap > LOG_RING_SIZE) out_cap = LOG_RING_SIZE;

    taskENTER_CRITICAL();          /* держим секцию на всё копирование - буфер 1 КБ,
                                    * микросекунды, зато данные гарантированно консистентны */
    uint32_t total  = s_log_write_pos;
    uint32_t avail  = (total > LOG_RING_SIZE) ? LOG_RING_SIZE : total;
    uint32_t oldest = total - avail;               /* самый старый ещё доступный курсор */

    /* Курсор клиента больше текущего: счётчик начался заново, то есть устройство
     * перезагрузилось (либо счётчик прошёл 2^32). Раньше отдавался пустой ответ и
     * строки загрузки, которые прошивка успела записать до следующего запроса,
     * терялись. Теперь отдаём весь доступный буфер и помечаем пропуск. */
    bool restarted = (since > total);
    if (restarted) since = 0;
    uint32_t start = (since > oldest) ? since : oldest;
    bool     lost  = restarted || ((since > 0) && (since < oldest));

    uint32_t n = total - start;
    if (n > out_cap) {                             /* буфер вызывающего меньше накопленного */
        start = total - (uint32_t)out_cap;
        n = (uint32_t)out_cap;
        lost = true;
    }

    for (uint32_t i = 0; i < n; ) {
        uint32_t pos   = (start + i) % LOG_RING_SIZE;
        uint32_t chunk = LOG_RING_SIZE - pos;
        if (chunk > n - i) chunk = n - i;
        memcpy(out + i, s_log_ring + pos, chunk);
        i += chunk;
    }
    taskEXIT_CRITICAL();

    *out_len = n;
    *cursor  = total;
    *dropped = lost;
}
