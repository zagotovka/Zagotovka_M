/*
 * zagotovka.c
 *
 *  Created on: Jul 15, 2024
 *      Author: denis
 */

#include "zagotovka.h"
#include "setings.h"
#include "logger.h"
#include "ds18b20.h"
#include "ds18b20Config.h"
#include "gsm.h"
#include "lwdtc.h" // Для OFFLINE cron
#include "usart_ring.h"
#include <db.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>  /* PRId32 для printf */
#include <stdio.h>  /* для printf */
#include <stdlib.h> // Для функции free()
#include <string.h>
#include <strings.h>  /* strncasecmp */
#include "dtcm_alloc.h"
#include "mqtt_server.h"
#include "ha_discovery.h"
#include "z2m_adapter.h"
#include "cond_eval.h" /* Дополнительные условия срабатывания действий */
/*********************** Moon *****************************/
#include "net.h"
#include <math.h>
#include "fmt_float.h"

/* Shared static buffer from net.c — mongoose event loop is single-threaded */
extern char *g_body;  // allocated in FreeRTOS heap, size = G_BODY_SIZE (net.h)
extern bool s_tls_loaded;  /* TLS cert+key preload cache, invalidated on cert/key update */

static uint8_t *writebuf;  /* DTCM, выделяется в zagotovka_dtcm_init(); полностью
                              перезаписывается memcpy перед каждым чтением */

/* ── Cluster flags <-> JSON array ── */
uint8_t clusters_json_to_flags(const char *json_str) {
  if (!json_str || json_str[0] == '\0') return ZBEE_CL_ONOFF;
  uint8_t flags = 0;
  const char *p = json_str;
  while (*p) {
    while (*p == ' ' || *p == '[' || *p == ',') p++;
    if (*p == ']' || *p == '\0') break;
    long val = strtol(p, (char **)&p, 10);
    if (val == 6)    flags |= ZBEE_CL_ONOFF;
    if (val == 8)    flags |= ZBEE_CL_DIMMER;
    if (val == 768)  flags |= ZBEE_CL_COLOR;
    if (val == 258)  flags |= ZBEE_CL_COVER;
    if (val == 513)  flags |= ZBEE_CL_THERMO;
    if (val == 257)  flags |= ZBEE_CL_LOCK;
  }
  return flags ? flags : ZBEE_CL_ONOFF;
}

int clusters_flags_to_json(uint8_t flags, char *buf, size_t buflen) {
  if (!flags) flags = ZBEE_CL_ONOFF;
  int off = 0;
  buf[off++] = '[';
  if (flags & ZBEE_CL_ONOFF)  off += snprintf(buf + off, buflen - off, "%s6",   off > 1 ? "," : "");
  if (flags & ZBEE_CL_DIMMER) off += snprintf(buf + off, buflen - off, "%s8",   off > 1 ? "," : "");
  if (flags & ZBEE_CL_COLOR)  off += snprintf(buf + off, buflen - off, "%s768", off > 1 ? "," : "");
  if (flags & ZBEE_CL_COVER)  off += snprintf(buf + off, buflen - off, "%s258", off > 1 ? "," : "");
  if (flags & ZBEE_CL_THERMO) off += snprintf(buf + off, buflen - off, "%s513", off > 1 ? "," : "");
  if (flags & ZBEE_CL_LOCK)   off += snprintf(buf + off, buflen - off, "%s257", off > 1 ? "," : "");
  buf[off++] = ']';
  buf[off] = '\0';
  return off;
}

#define PI 3.14159265358979323846
#define RAD (PI / 180.0)
extern int year;
extern int month;
extern int day;

/*********************** delay_us() *****************************/
#include "FreeRTOS.h"
#include "cmsis_os2.h"
extern osThreadId_t my_DgnTaskHandle;
#include "semphr.h"
#include "task.h"

#define DHT22_TIMEOUT_TICKS 2

void json_escape_send(struct mg_connection *c, const char *src) {
    if (!src) return;
    const char *p = src;
    const char *start = src;
    while (*p) {
        if (*p == '"' || *p == '\\' || *p == '\n' || *p == '\r' || *p == '\t') {
            if (p > start) {
                mg_send(c, start, (size_t)(p - start));
            }
            switch (*p) {
                case '"':  mg_send(c, "\\\"", 2); break;
                case '\\': mg_send(c, "\\\\", 2); break;
                case '\n': mg_send(c, "\\n", 2); break;
                case '\r': mg_send(c, "\\r", 2); break;
                case '\t': mg_send(c, "\\t", 2); break;
            }
            start = p + 1;
        }
        p++;
    }
    if (p > start) {
        mg_send(c, start, (size_t)(p - start));
    }
}

static bool srise_ok = false; // флаг выполнения действий восхода
static bool sset_ok = false;  // флаг выполнения действий заката
static time_t lastchk = 0;    // время последней проверки

uint8_t RH1, RH2, TC1, TC2, SUM, CHECK;
float tCelsius = 0;
float tFahrenheit = 0;
float RH = 0;
uint32_t pMillis, cMillis;

// const char* print_port_pin(uint16_t pin, GPIO_TypeDef* port, uint8_t index) {
//     static char pin_name[16]; // Статический буфер для хранения строки
//     // Находим номер пина (позицию установленного бита)
//     uint8_t pin_number = 0;
//     uint16_t temp = pin;
//     while (temp > 1) {
//         temp = temp >> 1;
//         pin_number++;
//     }
//     snprintf(pin_name, sizeof(pin_name), "GPIO_PIN_%d", pin_number);//
//     Формируем строку в формате GPIO_PIN_X
//
//     printf("Initializing DHT22 index = %d on port = %s, pin = %s\n",
//            index,
//            (port == GPIOA) ? "GPIOA" :
//            (port == GPIOB) ? "GPIOB" :
//            (port == GPIOC) ? "GPIOC" :
//            (port == GPIOD) ? "GPIOD" :
//            (port == GPIOE) ? "GPIOE" :
//            (port == GPIOF) ? "GPIOF" :
//            (port == GPIOG) ? "GPIOG" :
//            (port == GPIOH) ? "GPIOH" : "Unknown",
//            pin_name);
//     return pin_name;
// }

void log_headers(const char *headers) {
  if (headers == NULL || strlen(headers) == 0) {
    MG_INFO(("  No headers"));
    return;
  }

  // Разбиваем строку на отдельные заголовки по "\r\n"
  // Используем стековый буфер вместо strdup (malloc) для предотвращения
  // фрагментации кучи
  char header_copy[256];
  size_t len = strlen(headers);
  if (len >= sizeof(header_copy))
    len = sizeof(header_copy) - 1;
  memcpy(header_copy, headers, len);
  header_copy[len] = '\0';

  char *saveptr = NULL;
  char *line = strtok_r(header_copy, "\r\n", &saveptr);
  while (line != NULL) {
    MG_INFO(("  %s", line));
    line = strtok_r(NULL, "\r\n", &saveptr);
  }
}

/*********************** End delay_us() **************************/

/* ─── State Slice version counters ─── */
volatile uint32_t g_ver_common   = 1;
volatile uint32_t g_ver_sensors = 1;
volatile uint32_t g_ver_pid     = 1;
volatile uint32_t g_ver_encoder = 1;
/* Поколение текста cron-действий (dbCrontxt[].activ). Растёт при каждом изменении;
 * StartServiceTask по нему сбрасывает кэш карты cron для PWM fade. */
volatile uint32_t g_cron_gen = 1;
volatile uint32_t g_ver_onewire = 1;
volatile uint32_t g_ver_switch  = 1;
volatile uint32_t g_ver_button  = 1;
volatile uint32_t g_ver_security = 1;
volatile uint32_t g_ver_pins     = 1;
volatile uint32_t g_ver_zigbee   = 1;
volatile uint32_t g_ver_select   = 1;
volatile uint32_t g_ver_timers   = 1;
/* Версия /api/mysett/get: растёт при сохранении настроек, смене маски логов,
 * после любого сохранения конфигурации (менятся счётчики использования условий)
 * и при пересчёте восхода/заката/полнолуния. */
volatile uint32_t g_ver_settings = 1;
volatile uint8_t  g_cron_dirty[NUMTASK];

/* Флаг «в PinsLinks нет свободных слотов» — сбрасывается при входе в parse_*,
 * выставляется при неудачной записи связи. HTTP-хендлеры отдают 507 вместо 200. */
volatile bool g_pintopin_overflow = false;

/* Ошибка разбора условия из JSON ("cexpr"/"cond"): parse_* выставляют её и
 * прерываются, HTTP-хендлер отдаёт 400 с текстом сообщения (как при
 * "conds[%d] too long"), чтобы не сохранить молча обрезанное условие. */
volatile bool g_cond_error = false;
char g_cond_error_msg[128] = {0};

void set_cond_error(const char *msg) {
  g_cond_error = true;
  snprintf(g_cond_error_msg, sizeof(g_cond_error_msg), "%s", msg ? msg : "");
}

/* ─── Условие из JSON: свободное выражение "cexpr" ИЛИ номер "cond" ───
 *
 * Возвращает:
 *   >= 0            индекс условия (COND_IDX_NONE = 0 = без условия);
 *   COND_PARSE_KEEP - ключей условия в теле нет, ничего не менять;
 *   COND_PARSE_ERR  - ошибка, подробности в g_cond_error_msg.
 *
 * "cexpr" приоритетнее: строка "" снимает условие, непустая проходит через
 * cond_valid() и кладётся в пул (дедупликация). Старый веб, шлющий только
 * номер "cond", работает как раньше.
 */
#define COND_PARSE_KEEP (-1)
#define COND_PARSE_ERR (-2)

static int cond_parse_json(struct mg_str body) {
  int expr_ofs = mg_json_get(body, "$.cexpr", NULL);
  if (expr_ofs >= 0) {
    char expr[COND_LEN];
    char msg[128];
    int len = 0;
    if (mg_json_get(body, "$.cexpr", &len) < 0) len = 0;
    if (len < 0) len = 0;
    /* len — длина ТОКЕНА вместе с кавычками, то есть текст имеет len-2
     * символов. Обрезать НЕЛЬЗЯ: молча укороченное условие слабее задуманного,
     * поэтому проверяем точную границу (COND_LEN-1 = 46 символов) и отказ. */
    if (len < 2) {
      snprintf(msg, sizeof(msg), "Condition: value is not a string");
      set_cond_error(msg);
      return COND_PARSE_ERR;
    }
    if ((size_t)(len - 2) >= sizeof(expr)) {
      snprintf(msg, sizeof(msg),
               "Condition too long: %d chars, max %d - refused (not "
               "truncated)", len - 2, (int)COND_LEN - 1);
      set_cond_error(msg);
      return COND_PARSE_ERR;
    }
    /* mg_json_unescape() возвращает длину результата, 0 - ошибка. Для пустой
     * строки "" она тоже возвращает 0, поэтому пустое значение ("снять
     * условие") разбираем отдельно, а не как ошибку. */
    if (len == 2) {
      expr[0] = '\0';
    } else if (mg_json_unescape(body, "$.cexpr", expr, sizeof(expr)) == 0) {
      snprintf(msg, sizeof(msg),
               "Condition: value is not a string or has a broken escape "
               "sequence");
      set_cond_error(msg);
      return COND_PARSE_ERR;
    }
    /* Синтаксис проверяем самим cond_valid(), чтобы отличить опечатку от
     * переполнения пула и показать точное сообщение. */
    if (expr[0] != '\0' && !cond_valid(expr)) {
      snprintf(msg, sizeof(msg),
               "Bad condition syntax: \"%s\" (D1 !D2 DV1>50 B1 T5>25.5 "
               "H4>50 Sr Ss C3)", expr);
      set_cond_error(msg);
      return COND_PARSE_ERR;
    }
    uint8_t idx = cond_intern(expr);
    if (idx == COND_IDX_INVALID) {
      snprintf(msg, sizeof(msg),
               "Condition pool is full (%d slots) - reuse an existing "
               "condition or delete unused links", cond_pool_capacity());
      set_cond_error(msg);
      return COND_PARSE_ERR;
    }
    return (int)idx;
  }

  if (mg_json_get(body, "$.cond", NULL) >= 0) {
    long cv = mg_json_get_long(body, "$.cond", 0);
    if (cv < 0) cv = 0;
    if (cv > COND_POOL_TOTAL) cv = COND_POOL_TOTAL;
    return (int)cv;
  }

  return COND_PARSE_KEEP;
}

void mark_slice_dirty(volatile uint32_t *ver) {
    taskENTER_CRITICAL();
    (*ver)++;
    taskEXIT_CRITICAL();
}

void mark_slice_dirty_from_isr(volatile uint32_t *ver) {
    UBaseType_t uxSaved = taskENTER_CRITICAL_FROM_ISR();
    (*ver)++;
    taskEXIT_CRITICAL_FROM_ISR(uxSaved);
}

/* ─── USB-накопитель: состояние, накопитель несохранённых записей, LD3 ─── */

volatile uint8_t  g_usb_state = USB_ST_ABSENT;
volatile uint16_t g_usb_unsaved_mask = 0;

void usb_state_set(usb_state_t st) {
  if (g_usb_state == (uint8_t)st) return;
  g_usb_state = (uint8_t)st;
  /* /api/state/common отвечает 304 по ETag — без этого поле usb не дойдёт */
  mark_slice_dirty(&g_ver_common);
}

void usb_unsaved_add(uint8_t n) {
  if (n < 1 || n > 9) return; /* usbnum 1..9, см. switch в StartConfigTask */
  taskENTER_CRITICAL();
  uint16_t old = g_usb_unsaved_mask;
  g_usb_unsaved_mask |= (uint16_t)(1u << n);
  taskEXIT_CRITICAL();
  if (old == 0) mark_slice_dirty(&g_ver_common); /* появилось несохранённое */
}

void usb_unsaved_clear(void) {
  taskENTER_CRITICAL();
  uint16_t old = g_usb_unsaved_mask;
  g_usb_unsaved_mask = 0;
  taskEXIT_CRITICAL();
  if (old) mark_slice_dirty(&g_ver_common);
}

/* Красный LD3 (PB14). Сначала пин проверяется на занятость пользователем:
 * если PB14 в pins.ini получит режим не-None (topin != 0), светодиод не
 * трогаем вовсе — индикация остаётся только в веб-баннере. Проверку
 * выполняем лениво каждые 20 тиков (2 с); PinsConf меняет ConfigTask,
 * поэтому гонок с этой задачей нет.
 * Нефатальные паттерны (фатальные обработчики — Error_Handler/NMI/
 * stackoverflow/gsm — используют LD1/LD2/LD3 иначе):
 *   ABSENT/FSERR — две короткие вспышки раз в 2.0 с,
 *   LOST         — частое мигание 5 Гц,
 *   OK           — светодиод погашен. */
void usb_led_tick_100ms(void) {
  static uint8_t ph = 0;      /* фаза паттерна 0..19 (2.0 с) */
  static uint8_t chk = 0;     /* счётчик перепроверки занятости PB14 */
  static uint8_t allowed = 1; /* PB14 в режиме None? */
  GPIO_PinState on = GPIO_PIN_RESET;

  if (++chk >= 20) {
    chk = 0;
    int idx = PinIdxFromId(18); /* PB14 = LD3 [Red] 18, db.c */
    uint8_t a = (idx >= 0 && idx < NUMPIN && PinsConf[idx].topin == 0) ? 1 : 0;
    if (allowed && !a)
      HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, GPIO_PIN_RESET); /* погасить */
    allowed = a;
  }
  if (!allowed) { ph = 0; return; }

  ph = (uint8_t)((ph + 1) % 20);
  switch (g_usb_state) {
  case USB_ST_ABSENT:
  case USB_ST_FSERR:
    on = (ph == 0 || ph == 2) ? GPIO_PIN_SET : GPIO_PIN_RESET;
    break;
  case USB_ST_LOST:
    on = (ph % 2 == 0) ? GPIO_PIN_SET : GPIO_PIN_RESET;
    break;
  case USB_ST_OK:
  default: /* норма: светодиод не используется */
    HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, GPIO_PIN_RESET);
    ph = 0;
    return;
  }
  HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, on);
}

/* Случайный salt в старших битах g_ver_*: ETag меняется между загрузками,
 * иначе браузер с закешированным ETag "1" после перезагрузки получает 304
 * и показывает устаревшую страницу. Вызывается после MX_RNG_Init(). */
void etag_version_seed(void) {
  extern RNG_HandleTypeDef hrng;
  uint32_t r = 0;
  if (HAL_RNG_GenerateRandomNumber(&hrng, &r) != HAL_OK)
    r = HAL_GetTick(); /* fallback: редкий случай, лучше чем ничего */
  uint32_t salt = (r & 0xFFFFu) << 16;
  if (salt == 0) salt = 0x00010000u;
  g_ver_common   = salt | 1;
  g_ver_sensors  = salt | 1;
  g_ver_pid      = salt | 1;
  g_ver_encoder  = salt | 1;
  g_ver_onewire  = salt | 1;
  g_ver_switch   = salt | 1;
  g_ver_button   = salt | 1;
  g_ver_security = salt | 1;
  g_ver_pins     = salt | 1;
  g_ver_zigbee   = salt | 1;
  g_ver_select   = salt | 1;
  g_ver_timers   = salt | 1;
  g_ver_settings = salt | 1;
}

extern uint64_t s_boot_timestamp;
extern osMessageQueueId_t outputQueueHandle;
/* A3: global data_pin removed — each function uses a local copy */
/* A4: global mqttMsg removed — each send site uses a local copy */
extern osMessageQueueId_t outputQueueHandle;
/* mqtt_payload[300] removed — locale in WebServerTask */
extern TIM_HandleTypeDef *htim;  /* выделяется в DTCM через dtcm_htim (main) */
extern ds18b20_pin_t ds18b20[MAX_DS18B20_P];
extern dht22_pin_t *dht22;  /* выделяется в DTCM через dtcm_dht22 (main) */

char s_url[70] = {0};       // Статический буфер для URL
char s_pub_topic[64] = {0}; // Public topic (TX)
int s_qos = 1;
extern int32_t onoffid; // Для parse_onoff_json().
struct mg_connection * volatile s_conn = NULL;

/*
json_decode_string()
    Проверяет входные параметры на корректность.
    Экранированные символы (\n, \r, \t, \", \\) преобразуются в соответствующие
реальные символы. Символы новой строки (\n) добавляются только для строк
заголовков и футеров (-----BEGIN...----- и -----END...-----), чтобы сохранить
читаемость PEM-формата. Для остальных данных символы новой строки игнорируются,
    чтобы данные соответствовали "сжатому" формату TLS_CERT и TLS_KEY.
    Пропускает начальные и конечные кавычки.
    Возвращает true, если декодирование прошло успешно, и false в случае ошибки.
 */
bool json_decode_string(const char *json_str, char *output,
                        size_t output_size) {
  if (json_str == NULL || output == NULL || output_size == 0) {
    return false;
  }

  size_t out_pos = 0;
  size_t i = 0;
  size_t len = strlen(json_str);
  bool in_quotes = false;
  bool is_begin_line =
      false;                // Флаг для определения начала строки с "-----BEGIN"
  bool is_end_line = false; // Флаг для определения начала строки с "-----END"

  // Пропуск начальных кавычек, если они есть
  if (len > 0 && json_str[0] == '"') {
    i++;
    in_quotes = true;
  }

  while (i < len && out_pos < output_size - 1) {
    // Определяем начало строк BEGIN и END
    if (i + 10 <= len && strncmp(&json_str[i], "-----BEGIN", 10) == 0) {
      is_begin_line = true;
      is_end_line = false;
    } else if (i + 8 <= len && strncmp(&json_str[i], "-----END", 8) == 0) {
      is_end_line = true;
      is_begin_line = false;
    }

    // Обработка экранированных символов
    if (json_str[i] == '\\') {
      i++;
      if (i < len) {
        switch (json_str[i]) {
        case 'n':
          // Добавляем перевод строки только после заголовка и перед футером
          if (is_begin_line && out_pos > 0 && output[out_pos - 1] == '-') {
            output[out_pos++] = '\n';
          } else if (is_end_line && out_pos > 0) {
            output[out_pos++] = '\n';
          }
          // В остальных случаях игнорируем символ новой строки
          break;
        case 'r':
          // Игнорируем \r
          break;
        case 't':
          output[out_pos++] = '\t';
          break;
        case '"':
          output[out_pos++] = '"';
          break;
        case '\\':
          output[out_pos++] = '\\';
          break;
        default:
          output[out_pos++] = json_str[i];
          break;
        }
        i++;
      }
      continue;
    }

    // Пропуск кавычек, если они не экранированы
    if (json_str[i] == '"') {
      in_quotes = !in_quotes;
      i++;
      continue;
    }

    // Пропуск пробелов и символов форматирования вне кавычек
    if (!in_quotes && (json_str[i] == ' ' || json_str[i] == '\n' ||
                       json_str[i] == '\r' || json_str[i] == '\t')) {
      i++;
      continue;
    }

    // Копируем обычный символ
    output[out_pos++] = json_str[i];
    i++;

    // Сбрасываем флаги после обработки строк BEGIN и END
    if (is_begin_line && out_pos > 0 && output[out_pos - 1] == '-') {
      is_begin_line = false;
    } else if (is_end_line && out_pos > 0 && output[out_pos - 1] == '-') {
      is_end_line = false;
    }
  }

  // Завершаем строку нулем
  output[out_pos] = '\0';

  // Проверяем, что вся строка была обработана корректно
  if (in_quotes) {
    printf("Error: Unterminated JSON string\n");
    return false;
  }

  return true;
}

char *get_mqtt_url(void) { return s_url; }
char *get_mqtt_topic(void) { return s_pub_topic; }
void set_mqtt_url(const char *url) {
  strncpy(s_url, url, sizeof(s_url) - 1);
  s_url[sizeof(s_url) - 1] = '\0'; // Ensure null-termination
}
void set_mqtt_topic(const char *topic) {
  strncpy(s_pub_topic, topic, sizeof(s_pub_topic) - 1);
  s_pub_topic[sizeof(s_pub_topic) - 1] = '\0'; // Ensure null-termination
}

void handle_select_get(struct mg_connection *c, long offset, long limit) {
  /* Known limitation v1: compact-position pagination is not atomic.
     Cross-request race: if a Zigbee slot is added/removed between sequential
     page requests during a multi-page refresh, compact positions shift,
     causing duplicates or gaps. Self-corrects on next poll cycle (~3s).
     Intra-request race: total is counted in a separate loop before emission;
     if MQTT RX task modifies ZigbeeConf between count and emit, total in
     header may differ from actual data[] length in the same response.
     Acceptable for single-user v1; revisit if multi-client editing needed. */
  if (offset < 0) offset = 0;
  if (limit <= 0) limit = 30;

  long total = (long)NUMPIN + (long)NUMZBEE;

  mg_printf(c,
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/json\r\n"
    "Transfer-Encoding: chunked\r\n"
    "Cache-Control: no-cache\r\n"
    "ETag: \"%lu\"\r\n"
    "\r\n",
    (unsigned long)g_ver_select);

  mg_http_printf_chunk(c,
    "{\"lang\":\"%s\",\"sim800l\":%d,\"ver\":%lu,\"total\":%ld,\"offset\":%ld,\"limit\":%ld,\"data\":[",
    SetSettings.lang, SetSettings.sim800l, (unsigned long)g_ver_select,
    total, offset, limit);

  if (offset >= total) {
    mg_http_printf_chunk(c, "]}");
    mg_http_write_chunk(c, "", 0);
    return;
  }

  long emitted = 0;
  int first = 1;

  for (long i = 0; i < (long)NUMPIN; i++) {
    if (emitted >= offset + limit) break;
    if (emitted < offset) { emitted++; continue; }
    const struct dbPinsInfo *info = &PinsInfo[i];
    struct dbPinsConf conf;
    taskENTER_CRITICAL();
    conf = PinsConf[i];
    taskEXIT_CRITICAL();
    
    char esc_pins[48];
    json_escape_str(esc_pins, info->pins, sizeof(esc_pins));
    
    if (conf.topin == 2 || conf.topin == 5) {
      /* Power On State: только для Device и PWM (эффективное значение) */
      mg_http_printf_chunk(c,
        "%s{\"id\":%ld,\"pins\":\"%s\",\"topin\":%d,\"pwm\":%d,\"ponr\":%d}",
        (first ? "" : ","), i + 1, esc_pins, conf.topin, info->pwm,
        (int)ponr_eff_pin((int)i));
    } else {
      mg_http_printf_chunk(c,
        "%s{\"id\":%ld,\"pins\":\"%s\",\"topin\":%d,\"pwm\":%d}",
        (first ? "" : ","), i + 1, esc_pins, conf.topin, info->pwm);
    }
    first = 0;
    emitted++;
  }

  static char clbuf[32];
  for (int i = 0; i < NUMZBEE && emitted < offset + limit; i++) {
    if (emitted < offset) { emitted++; continue; }

    ZigbeeVirtualPin zb;
    taskENTER_CRITICAL();
    zb = ZigbeeConf[i];
    taskEXIT_CRITICAL();

    if (zb.topin == 0 && zb.zbee_ieee[0] == '\0' && zb.zbee_label[0] == '\0') {
      mg_http_printf_chunk(c,
        "%s{\"id\":%ld,\"pins\":\"\",\"topin\":0}",
        (first ? "" : ","), (long)ZbeeIdFromIdx(i));
      first = 0;
      emitted++;
      continue;
    }

    clusters_flags_to_json(zb.cluster_flags, clbuf, sizeof(clbuf));
    
    char esc_zbee_label[64];
    json_escape_str(esc_zbee_label, zb.zbee_label, sizeof(esc_zbee_label));
    char esc_zbee_ieee[64];
    json_escape_str(esc_zbee_ieee, zb.zbee_ieee, sizeof(esc_zbee_ieee));
    char esc_z2m[64];
    json_escape_str(esc_z2m, zb.info, sizeof(esc_z2m));
    
    mg_http_printf_chunk(c,
    "%s{\"id\":%ld,\"pins\":\"%s\",\"topin\":%d,"
    "\"zbee_ieee\":\"%s\",\"zbee_endpoint\":%d,"
    "\"clusters\":%s,\"zbee_attribute\":%d,"
    "\"zbee_label\":\"%s\",\"role\":%d,\"ponr\":%d,\"zm\":%d,\"z2m\":\"%s\"}",
    (first ? "" : ","), (long)ZbeeIdFromIdx(i),
    zb.zbee_ieee[0] != '\0' ? esc_zbee_label : "",
    zb.topin,
    esc_zbee_ieee, zb.zbee_endpoint,
    clbuf, zb.zbee_attribute,
    esc_zbee_label,
    zb.zbee_role,
    (int)ponr_eff_zbee(i),
    z2m_enabled() ? 1 : 0,
    z2m_enabled() ? esc_z2m : "");
    first = 0;
    emitted++;
  }

  mg_http_printf_chunk(c, "]}");
  mg_http_write_chunk(c, "", 0);
}
void handle_select_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    unsigned long heap_before = (unsigned long) xPortGetFreeHeapSize();
    parse_select_json(hm->body.buf, PinsConf, NUMPIN);
    unsigned long heap_after = (unsigned long) xPortGetFreeHeapSize();
    MG_DEBUG(("select/set body=%lu bytes, heap %lu -> %lu (delta %ld)",
              (unsigned long) hm->body.len, heap_before, heap_after,
              (long) heap_before - (long) heap_after));
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}

/* ── /api/pins/get?topin=2,11,3&from=0&limit=40
   Только пины (физические и Zigbee), у которых topin входит в список.
   За один ответ не больше limit записей; "next" - позиция в объединённом
   списке физических и Zigbee-записей для продолжения (параметр from) или -1.
   Необязательный zdim=1: из Zigbee-слотов только диммеры (тот же критерий, что
   type "dimmer" в /api/zigbee/get), чтобы окна не грузили полные записи Zigbee. */
#define PINS_GET_MAX_TYPES  12
#define PINS_GET_DEF_LIMIT  40
#define PINS_GET_MAX_LIMIT  60

static bool zbee_probe_active_for(const char *ieee, uint8_t ep);

void handle_pins_get(struct mg_connection *c, struct mg_http_message *hm) {
  uint8_t types[PINS_GET_MAX_TYPES];
  int ntypes = 0;
  char buf[48];
  long from = 0, limit = PINS_GET_DEF_LIMIT;

  if (mg_http_get_var(&hm->query, "topin", buf, sizeof(buf)) > 0) {
    const char *p = buf;
    while (*p && ntypes < PINS_GET_MAX_TYPES) {
      char *end = NULL;
      long v = strtol(p, &end, 10);
      if (end == p) break;
      if (v >= 0 && v <= 255) types[ntypes++] = (uint8_t)v;
      p = end;
      if (*p == ',') p++;
    }
  }
  if (ntypes == 0) {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"error\":\"topin required\"}");
    return;
  }
  if (mg_http_get_var(&hm->query, "from", buf, sizeof(buf)) > 0)
    from = mg_json_get_long(mg_str(buf), "$", 0);
  if (mg_http_get_var(&hm->query, "limit", buf, sizeof(buf)) > 0)
    limit = mg_json_get_long(mg_str(buf), "$", PINS_GET_DEF_LIMIT);
  if (from < 0) from = 0;
  if (limit <= 0) limit = PINS_GET_DEF_LIMIT;
  if (limit > PINS_GET_MAX_LIMIT) limit = PINS_GET_MAX_LIMIT;

  const long total = (long)NUMPIN + (long)NUMZBEE;

  mg_printf(c,
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/json\r\n"
    "Transfer-Encoding: chunked\r\n"
    "Cache-Control: no-cache\r\n"
    "\r\n");
  mg_http_printf_chunk(c, "{\"data\":[");

  long emitted = 0, next = -1;
  int first = 1;

  for (long i = from; i < total; i++) {
    int topin;
    char label[30];
    label[0] = '\0';

    if (i < (long)NUMPIN) {
      taskENTER_CRITICAL();
      topin = PinsConf[i].topin;
      taskEXIT_CRITICAL();
    } else {
      long z = i - (long)NUMPIN;
      taskENTER_CRITICAL();
      topin = ZigbeeConf[z].topin;
      if (ZigbeeConf[z].zbee_ieee[0] != '\0') {
        memcpy(label, ZigbeeConf[z].zbee_label, sizeof(label));
        label[sizeof(label) - 1] = '\0';
      }
      taskEXIT_CRITICAL();
    }

    int match = 0;
    for (int t = 0; t < ntypes; t++) {
      if (types[t] == topin) { match = 1; break; }
    }
    if (!match) continue;

    if (emitted >= limit) { next = i; break; }

    char esc_label[64];
    json_escape_str(esc_label, label, sizeof(esc_label));
    mg_http_printf_chunk(c, "%s{\"id\":%ld,\"pins\":\"%s\",\"topin\":%d}",
                         first ? "" : ",",
                         (i < (long)NUMPIN) ? i + 1 : (long)ZbeeIdFromIdx((int)(i - (long)NUMPIN)),
                         (i < (long)NUMPIN) ? PinsInfo[i].pins : esc_label, topin);
    first = 0;
    emitted++;
  }

  mg_http_printf_chunk(c, "],\"next\":%ld}", next);
  mg_http_write_chunk(c, "", 0);
}

/* ── /api/sensors/get: компактный постраничный список датчиков OneWire ──
   Нужен окну Edit PID. Заменяет полный /api/state/onewire (все пины, пределы, действия, info).
   Параметры: type=1,2 (1 - DS18B20, 2 - DHT22; по умолчанию оба), from, limit.
   Ответ: {"data":[{"id","pin","typsensr","s_number","valid","t"}],"next":N|-1}.
   s_number - серийный номер DS18B20 (hex) или пустая строка для DHT22.
   Порядок обхода тот же, что в /api/state/onewire: пины с topin==4 по возрастанию id. */
#define SENS_GET_DEF_LIMIT 20
#define SENS_GET_MAX_LIMIT 40

void handle_sensors_get(struct mg_connection *c, struct mg_http_message *hm) {
  char buf[32];
  int want_ds = 0, want_dht = 0;
  long from = 0, limit = SENS_GET_DEF_LIMIT;

  if (mg_http_get_var(&hm->query, "type", buf, sizeof(buf)) > 0) {
    const char *p = buf;
    while (*p) {
      char *end = NULL;
      long v = strtol(p, &end, 10);
      if (end == p) break;
      if (v == 1) want_ds = 1;
      if (v == 2) want_dht = 1;
      p = end;
      if (*p == ',') p++;
    }
  }
  if (!want_ds && !want_dht) { want_ds = 1; want_dht = 1; }

  if (mg_http_get_var(&hm->query, "from", buf, sizeof(buf)) > 0)
    from = mg_json_get_long(mg_str(buf), "$", 0);
  if (mg_http_get_var(&hm->query, "limit", buf, sizeof(buf)) > 0)
    limit = mg_json_get_long(mg_str(buf), "$", SENS_GET_DEF_LIMIT);
  if (from < 0) from = 0;
  if (limit <= 0) limit = SENS_GET_DEF_LIMIT;
  if (limit > SENS_GET_MAX_LIMIT) limit = SENS_GET_MAX_LIMIT;

  mg_printf(c,
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/json\r\n"
    "Transfer-Encoding: chunked\r\n"
    "Cache-Control: no-cache\r\n"
    "\r\n");
  mg_http_printf_chunk(c, "{\"data\":[");

  long idx = 0, emitted = 0, next = -1;
  int first = 1;

  for (int i = 0; i < NUMPIN && next < 0; i++) {
    if (PinsConf[i].topin != 4) continue;

    if (want_ds) {
      for (int j = 0; j < MAX_DS18B20_P && next < 0; j++) {
        if (ds18b20[j].id != (uint8_t)(i + 1) || ds18b20[j].typsensr != 1) continue;
        for (int k = 0; k < ds18b20[j].numsens && k < MAX_DS18B20_PER_PIN; k++) {
          if (idx < from) { idx++; continue; }
          if (emitted >= limit) { next = idx; break; }

          uint8_t addr[8];
          float temp;
          int valid;
          char pin[5];
          taskENTER_CRITICAL();
          memcpy(addr, ds18b20[j].sensors[k].addr, sizeof(addr));
          temp  = ds18b20[j].sensors[k].temp;
          valid = ds18b20[j].sensors[k].valid ? 1 : 0;
          memcpy(pin, ds18b20[j].pin, sizeof(pin));
          taskEXIT_CRITICAL();
          pin[sizeof(pin) - 1] = '\0';

          char s_t[16];
          fmt_float(s_t, sizeof(s_t), valid ? temp : 0.0f, 1);
          mg_http_printf_chunk(c,
            "%s{\"id\":%d,\"pin\":\"%s\",\"typsensr\":1,"
            "\"s_number\":\"%02X%02X%02X%02X%02X%02X%02X%02X\","
            "\"valid\":%d,\"t\":%s}",
            first ? "" : ",", i + 1, pin,
            addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], addr[6], addr[7],
            valid, s_t);
          first = 0;
          emitted++;
          idx++;
        }
      }
    }

    if (want_dht && next < 0) {
      for (int j = 0; j < MAX_DHT22_P && next < 0; j++) {
        if (dht22[j].id != (uint8_t)(i + 1) || dht22[j].typsensr != 2) continue;
        if (idx < from) { idx++; continue; }
        if (emitted >= limit) { next = idx; break; }

        float temp;
        int valid;
        char pin[5];
        taskENTER_CRITICAL();
        temp  = dht22[j].temp;
        valid = dht22[j].valid ? 1 : 0;
        memcpy(pin, dht22[j].pin, sizeof(pin));
        taskEXIT_CRITICAL();
        pin[sizeof(pin) - 1] = '\0';

        char s_t[16];
        fmt_float(s_t, sizeof(s_t), valid ? temp : 0.0f, 1);
        mg_http_printf_chunk(c,
          "%s{\"id\":%d,\"pin\":\"%s\",\"typsensr\":2,\"s_number\":\"\","
          "\"valid\":%d,\"t\":%s}",
          first ? "" : ",", i + 1, pin, valid, s_t);
        first = 0;
        emitted++;
        idx++;
      }
    }
  }

  mg_http_printf_chunk(c, "],\"next\":%ld}", next);
  mg_http_write_chunk(c, "", 0);
}

/* ── Каскадное удаление связей при установке NONE ── */

// Удаляет из строки "6:1,93:2,94.1:1" все токены с указанным ID
// Работает in-place. Возвращает количество удалённых токенов.
static int strip_id_from_action(char *action_str, int target_id) {
  if (!action_str || action_str[0] == '\0') return 0;

  char buf[256];
  strncpy(buf, action_str, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';

  int removed = 0;
  char *out = action_str;
  char *saveptr = NULL;
  char *token = strtok_r(buf, ",", &saveptr);

  while (token) {
    int id = 0;

    if (sscanf(token, "%d", &id) == 1 && id == target_id) {
      removed++;
    } else if (strncmp(token, "pwm:", 4) == 0) {
      int pwm_id = 0;
      if (sscanf(token + 4, "%d", &pwm_id) == 1 && pwm_id == target_id) {
        removed++;
        for (int skip = 0; skip < 3; skip++) {
          token = strtok_r(NULL, ",", &saveptr);
        }
      } else {
        if (out != action_str) *out++ = ',';
        out += snprintf(out, 256 - (out - action_str), "%s", token);
        for (int skip = 0; skip < 3; skip++) {
          token = strtok_r(NULL, ",", &saveptr);
          if (token) {
            *out++ = ',';
            out += snprintf(out, 256 - (out - action_str), "%s", token);
          }
        }
      }
    } else {
      if (out != action_str) *out++ = ',';
      out += snprintf(out, 256 - (out - action_str), "%s", token);
    }
    token = strtok_r(NULL, ",", &saveptr);
  }
  *out = '\0';
  return removed;
}

// Формат srise_pins/sset_pins: "offset/actions" (напр. "30/6:1,93:2")
static int strip_id_from_sunrise_sunset(char *str, int target_id) {
  if (!str || str[0] == '\0') return 0;

  char *slash = strchr(str, '/');
  if (!slash) {
    return strip_id_from_action(str, target_id);
  }

  char offset_buf[20];
  size_t offset_len = slash - str;
  if (offset_len >= sizeof(offset_buf)) offset_len = sizeof(offset_buf) - 1;
  memcpy(offset_buf, str, offset_len);
  offset_buf[offset_len] = '\0';

  char *actions_part = slash + 1;
  int removed = strip_id_from_action(actions_part, target_id);

  if (removed > 0) {
    char new_str[256];
    snprintf(new_str, sizeof(new_str), "%s/%s", offset_buf, actions_part);
    strncpy(str, new_str, 255);
    str[255] = '\0';
  }

  return removed;
}

/* Освобождает слот датчика OneWire (DS18B20 или DHT22), привязанный к
 * физическому пину pin_id. Вызывается, когда пин перестал быть OneWire
 * (NONE или другой тип). Без этого слот с typsensr != 0 остаётся занятым:
 * попадает в /api/state/remote, сохраняется в файл и занимает один из
 * MAX_DS18B20_P слотов, из-за чего новый OneWire пин настроить нельзя.
 * Возвращает true, если какой-либо слот был освобождён. */
static bool onewire_slot_release(int pin_id) {
  bool released = false;
  if (!IsPinId(pin_id)) return false; /* Zigbee-id сюда не относятся */

  for (int i = 0; i < MAX_DS18B20_P; i++) {
    if (ds18b20[i].typsensr != 1 || ds18b20[i].id != (uint8_t)pin_id) continue;
    ds18b20[i].onoff = 0; /* StartDs18b20Task пропускает слот с onoff == 0 */
    taskENTER_CRITICAL();
    memset(&ds18b20[i], 0, sizeof(ds18b20[i]));
    taskEXIT_CRITICAL();
    released = true;
  }
  if (dht22 != NULL) {
    for (int i = 0; i < MAX_DHT22_P; i++) {
      if (dht22[i].typsensr != 2 || dht22[i].id != (uint8_t)pin_id) continue;
      dht22[i].onoff = 0;
      taskENTER_CRITICAL();
      memset(&dht22[i], 0, sizeof(dht22[i]));
      taskEXIT_CRITICAL();
      released = true;
    }
  }
  return released;
}

// Каскадная очистка всех связей для удалённого пина (физического или Zigbee)
static void cascade_delete_pin_id(int deleted_id) {
  extern struct dbPinToPin *PinsLinks;  /* выделяется в DTCM через dtcm_pinslinks (main) */
  extern struct dbCron dbCrontxt[NUMTASK];
  extern struct dbSettings SetSettings;
  extern osMessageQueueId_t usbQueueHandle;
  extern volatile uint32_t g_ver_pins;
  extern volatile uint32_t g_ver_button;
  extern volatile uint32_t g_ver_encoder;
  extern volatile uint32_t g_cron_gen;
  extern volatile uint32_t g_ver_security;
  extern volatile uint32_t g_ver_switch;
  extern volatile uint32_t g_ver_onewire;
  extern volatile uint32_t g_ver_sensors;
  extern volatile uint32_t g_ver_zigbee;
  extern volatile uint32_t g_ver_select;
  extern volatile uint32_t g_ver_common;

  bool changed_pins = false;
  bool changed_pintopin = false;
  bool changed_cron = false;
  bool changed_onewire = false;
  bool changed_zigbee = false;
  bool changed_settings = false;

  int deleted_idx = PinIdxFromId((uint16_t)deleted_id);

  /* 0. Гасим физический выход ДО сброса topin (шаг 1): повторной
   * инициализации пинов при NONE нет — PWM держал бы последний CCR,
   * а DEVICE-выход последний уровень GPIO до перезагрузки */
  if (deleted_idx >= 0 && deleted_idx < NUMPIN) {
    if (PinsConf[deleted_idx].topin == 5) { /* PWM */
      PinsConf[deleted_idx].dvalue = 0;
      if (htim[deleted_idx].Instance != NULL)
        __HAL_TIM_SET_COMPARE(&htim[deleted_idx], PinsInfo[deleted_idx].tim_channel, 0);
    } else if (PinsConf[deleted_idx].topin == 2) { /* DEVICE (GPIO-выход) */
      HAL_GPIO_WritePin(PinsInfo[deleted_idx].gpio_name,
                        PinsInfo[deleted_idx].hal_pin, GPIO_PIN_RESET);
    }
  }

  // 1. Физический пин: полная очистка собственных полей
  if (deleted_idx >= 0 && deleted_idx < NUMPIN) {
    PinsConf[deleted_idx].topin = 0;
    PinsConf[deleted_idx].sclick[0] = '\0';
    PinsConf[deleted_idx].dclick[0] = '\0';
    PinsConf[deleted_idx].lpress[0] = '\0';
    PinsConf[deleted_idx].zbee_bind_id = 0;
    PinsConf[deleted_idx].info[0] = '\0';
    PinsConf[deleted_idx].onoff = 0;
    PinsConf[deleted_idx].dvalue = 0;
    PinsConf[deleted_idx].pwm_flags = 0;
    PinsConf[deleted_idx].encoderb = 255;
    PinsConf[deleted_idx].encbpin[0] = '\0';
    PinsConf[deleted_idx].on = 0;
    PinsConf[deleted_idx].pwm = 0;
    PinsConf[deleted_idx].pwmmax = 0;
    changed_pins = true;
  }

  // 2. PinsLinks — обнулить записи с idin или idout == deleted_id
  for (int i = 0; i < NUMPINLINKS; i++) {
    if (PinsLinks[i].idin == deleted_id || PinsLinks[i].idout == deleted_id) {
      memset(&PinsLinks[i], 0, sizeof(PinsLinks[i]));
      changed_pintopin = true;
    }
  }

  // 3. Encoder — сбросить zbee_bind_id и ссылки на удалённый Encoder B
  for (int i = 0; i < NUMPIN; i++) {
    if (PinsConf[i].zbee_bind_id == (uint16_t)deleted_id) {
      PinsConf[i].zbee_bind_id = 0;
      changed_pins = true;
    }
    if (deleted_id >= 1 && deleted_id <= NUMPIN &&
        PinsConf[i].encoderb == (uint8_t)deleted_id) {
      PinsConf[i].encoderb = 255;
      PinsConf[i].encbpin[0] = '\0';
      changed_pins = true;
    }
  }

  // 4. Button/Security actions — очистить sclick/dclick/lpress
  for (int i = 0; i < NUMPIN; i++) {
    if (strip_id_from_action(PinsConf[i].sclick, deleted_id) > 0) changed_pins = true;
    if (strip_id_from_action(PinsConf[i].dclick, deleted_id) > 0) changed_pins = true;
    if (strip_id_from_action(PinsConf[i].lpress, deleted_id) > 0) changed_pins = true;
    /* Инлайн-условия, ссылающиеся на удалённый ID, снимаем */
    if (cond_strip_id(PinsConf[i].sclick, deleted_id) > 0) changed_pins = true;
    if (cond_strip_id(PinsConf[i].dclick, deleted_id) > 0) changed_pins = true;
    if (cond_strip_id(PinsConf[i].lpress, deleted_id) > 0) changed_pins = true;
  }

  // 5. Timer/Cron — очистить activ
  for (int i = 0; i < NUMTASK; i++) {
    if (strip_id_from_action(dbCrontxt[i].activ, deleted_id) > 0) changed_cron = true;
    if (cond_strip_id(dbCrontxt[i].activ, deleted_id) > 0) changed_cron = true;
  }

  // 6. OneWire DS18B20 — очистить actup/actlow
  for (int i = 0; i < MAX_DS18B20_P; i++) {
    for (int j = 0; j < ds18b20[i].numsens; j++) {
      if (strip_id_from_action(ds18b20[i].sensors[j].actup, deleted_id) > 0) changed_onewire = true;
      if (strip_id_from_action(ds18b20[i].sensors[j].actlow, deleted_id) > 0) changed_onewire = true;
      if (cond_strip_id(ds18b20[i].sensors[j].actup, deleted_id) > 0) changed_onewire = true;
      if (cond_strip_id(ds18b20[i].sensors[j].actlow, deleted_id) > 0) changed_onewire = true;
    }
  }

  // 7. OneWire DHT22 — очистить actup/actlow/actuh/actlh
  for (int i = 0; i < MAX_DHT22_P; i++) {
    if (strip_id_from_action(dht22[i].actup, deleted_id) > 0) changed_onewire = true;
    if (strip_id_from_action(dht22[i].actlow, deleted_id) > 0) changed_onewire = true;
    if (strip_id_from_action(dht22[i].actuh, deleted_id) > 0) changed_onewire = true;
    if (strip_id_from_action(dht22[i].actlh, deleted_id) > 0) changed_onewire = true;
    if (cond_strip_id(dht22[i].actup, deleted_id) > 0) changed_onewire = true;
    if (cond_strip_id(dht22[i].actlow, deleted_id) > 0) changed_onewire = true;
    if (cond_strip_id(dht22[i].actuh, deleted_id) > 0) changed_onewire = true;
    if (cond_strip_id(dht22[i].actlh, deleted_id) > 0) changed_onewire = true;
  }

  // 7b. OneWire: освободить сам слот датчика, привязанный к удаляемому пину
  if (onewire_slot_release(deleted_id)) changed_onewire = true;

  // 8. Zigbee Virtual Buttons — очистить action pool
  for (int i = 0; i < NUMZBEE; i++) {
    uint8_t idx = ZigbeeConf[i].action_pool_idx;
    if (idx < NUMACTIONPOOL) {
      if (strip_id_from_action(ZigbeeActionPoolArr[idx].sclick, deleted_id) > 0) changed_zigbee = true;
      if (strip_id_from_action(ZigbeeActionPoolArr[idx].dclick, deleted_id) > 0) changed_zigbee = true;
      if (strip_id_from_action(ZigbeeActionPoolArr[idx].lpress, deleted_id) > 0) changed_zigbee = true;
      if (cond_strip_id(ZigbeeActionPoolArr[idx].sclick, deleted_id) > 0) changed_zigbee = true;
      if (cond_strip_id(ZigbeeActionPoolArr[idx].dclick, deleted_id) > 0) changed_zigbee = true;
      if (cond_strip_id(ZigbeeActionPoolArr[idx].lpress, deleted_id) > 0) changed_zigbee = true;
      if (ZigbeeActionPoolArr[idx].sclick[0] == '\0' &&
          ZigbeeActionPoolArr[idx].dclick[0] == '\0' &&
          ZigbeeActionPoolArr[idx].lpress[0] == '\0') {
        zbee_action_free(idx);
        ZigbeeConf[i].action_pool_idx = ACTION_POOL_IDX_NONE;
      }
    }
  }

  // 9. Sunrise/Sunset — очистить srise_pins/sset_pins
  if (strip_id_from_sunrise_sunset(SetSettings.srise_pins, deleted_id) > 0) changed_settings = true;
  if (strip_id_from_sunrise_sunset(SetSettings.sset_pins, deleted_id) > 0) changed_settings = true;
  if (cond_strip_id(SetSettings.srise_pins, deleted_id) > 0) changed_settings = true;
  if (cond_strip_id(SetSettings.sset_pins, deleted_id) > 0) changed_settings = true;

  // 9c. Библиотека условий — снять условия, ссылающиеся на удалённый ID
  if (cond_lib_neutralize_id(deleted_id)) changed_settings = true;

  // 9b. PID — слоты, привязанные к удаляемому пину
  bool changed_pid = false;
  for (int i = 0; i < PID_MAX_SLOTS; i++) {
    if (PidConf[i].pwm_pin_id == (uint16_t)deleted_id) {
      /* PWM-пин удалён: слот теряет смысл целиком */
      if (PidConf[i].tune_state == PID_TUNE_STEP ||
          PidConf[i].tune_state == PID_TUNE_BIAS) {
        pid_autotune_stop(i);
      }
      pid_set_pwm(i, 0); /* до memset: использует pwm_pin_id */
      taskENTER_CRITICAL();
      memset(&PidConf[i], 0, sizeof(PidConf[i]));
      taskEXIT_CRITICAL();
      changed_pid = true;
    } else if (PidConf[i].sensor_pin_id == (uint16_t)deleted_id) {
      /* Датчик удалён: отвязываем и выключаем регулятор, пресет сохраняем */
      PidConf[i].onoff = 0;
      PidConf[i].selsens = PID_SENS_NONE;
      PidConf[i].sensor_pin_id = 0;
      PidConf[i].sensor_sub_idx = 0;
      PidConf[i].sernum[0] = '\0';
      pid_set_pwm(i, 0);
      PidConf[i].pwm_out = 0;
      PidConf[i].integral = 0.0f;
      changed_pid = true;
    }
  }

  // 10. Сохранение изменений на флешку
  if (usbQueueHandle) {
    uint8_t usbnum;
    if (changed_pins)     { usbnum = 1; xQueueSend(usbQueueHandle, &usbnum, 0); }
    if (changed_settings) { usbnum = 2; xQueueSend(usbQueueHandle, &usbnum, 0); }
    if (changed_cron)     { usbnum = 3; xQueueSend(usbQueueHandle, &usbnum, 0); }
    if (changed_pintopin) { usbnum = 4; xQueueSend(usbQueueHandle, &usbnum, 0); }
    if (changed_onewire)  { usbnum = 5; xQueueSend(usbQueueHandle, &usbnum, 0); }
    if (changed_pid)      { usbnum = 6; xQueueSend(usbQueueHandle, &usbnum, 0); }
    if (changed_zigbee)   { usbnum = 7; xQueueSend(usbQueueHandle, &usbnum, 0); }
    /* Встроенный пул выражений: cond_lib_neutralize_id() мог обнулить слот */
    if (cond_pool_take_dirty()) { usbnum = 8; if (xQueueSend(usbQueueHandle, &usbnum, 0) != pdPASS) cond_pool_set_dirty(); }
  }

  // 11. Инкремент версий (dirty status для ETag)
  mark_slice_dirty(&g_ver_pins);
  mark_slice_dirty(&g_ver_button);
  mark_slice_dirty(&g_ver_encoder);
  mark_slice_dirty(&g_ver_security);
  mark_slice_dirty(&g_ver_switch);
  mark_slice_dirty(&g_ver_onewire);
  mark_slice_dirty(&g_ver_sensors);
  mark_slice_dirty(&g_ver_zigbee);
  mark_slice_dirty(&g_ver_select);
  mark_slice_dirty(&g_ver_common);
  if (changed_pid) mark_slice_dirty(&g_ver_pid);
  if (changed_cron) mark_slice_dirty(&g_ver_timers);
  g_cron_gen++;
}

void parse_select_json(const char *json_string, struct dbPinsConf *PinsConf,
                       uint8_t num_pins) {
  struct mg_str body = mg_str_n(json_string, strlen(json_string));

  char *lang = mg_json_get_str(body, "$.lang");
  if (lang) {
    strncpy(SetSettings.lang, lang, sizeof(SetSettings.lang) - 1);
    SetSettings.lang[sizeof(SetSettings.lang) - 1] = '\0';
    mg_free(lang);
  }
  SetSettings.sim800l = (uint8_t)mg_json_get_long(body, "$.sim800l", 0);

  int arr_ofs = mg_json_get(body, "$.data", NULL);
  if (arr_ofs < 0) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  struct mg_str arr = mg_str_n(json_string + arr_ofs,
                               strlen(json_string) - (size_t)arr_ofs);

  size_t pos = 0;
  int zbee_count = 0;
  bool ow_released = false; /* слот OneWire освобождён сменой типа пина */
  struct mg_str key, elem;
  while ((pos = mg_json_next(arr, pos, &key, &elem)) > 0) {
    long id = mg_json_get_long(elem, "$.id", -1);
    if (id >= 1 && id <= num_pins) {
      int pin_idx = (int)id - 1;
      uint8_t new_topin = (uint8_t)mg_json_get_long(elem, "$.topin", 0);
      if (new_topin == 0 && PinsConf[pin_idx].topin != 0) {
        cascade_delete_pin_id((int)id);
      } else if (PinsConf[pin_idx].topin == 4 && new_topin != 4) {
        /* OneWire -> другой тип (не NONE): слот датчика освобождаем здесь,
         * каскад в этом случае не вызывается */
        if (onewire_slot_release((int)id)) ow_released = true;
      }
      uint8_t old_topin = PinsConf[pin_idx].topin;
      PinsConf[pin_idx].topin = new_topin;
      /* Power On State: значение из веба (только Device и PWM). При смене типа
       * без явного значения режим сбрасывается в "по умолчанию" (0 = как раньше). */
      long pv = mg_json_get_long(elem, "$.ponr", -1);
      if (new_topin == 2 || new_topin == 5) {
        if (pv >= 0) PinsConf[pin_idx].ponr = ponr_sanitize(new_topin, pv);
        else if (old_topin != new_topin) PinsConf[pin_idx].ponr = PONR_LEGACY;
      } else if (old_topin != new_topin && (old_topin == 2 || old_topin == 5)) {
        PinsConf[pin_idx].ponr = PONR_LEGACY;
      }
    } else if (IsZigbeePin((uint16_t)id)) {
      int zbi = ZbeeIdx((uint16_t)id);
      if (zbi < 0 || zbi >= NUMZBEE) {
        MG_ERROR(("select/set: id=%ld out of ZigbeeConf range (zbi=%d), dropped", id, zbi));
        continue;
      }
      long zb_topin = mg_json_get_long(elem, "$.topin", -1);
	if (zb_topin == 0) {
		/* Освобождаем запись пула ДО обнуления структуры — иначе action_pool_idx
		 * "зависает" в 0 (memset обнуляет в 0, а не в ACTION_POOL_IDX_NONE=0xFF),
		 * и следующее новое устройство, попавшее в этот слот через
		 * alloc_zbee_slot(), может молча унаследовать чужие SINGLE/DOUBLE/LONG
		 * CLICK из ZigbeeActionPoolArr[0]. */
		if (ZigbeeConf[zbi].action_pool_idx < NUMACTIONPOOL) {
			zbee_action_free(ZigbeeConf[zbi].action_pool_idx);
		}
		memset(&ZigbeeConf[zbi], 0, sizeof(ZigbeeConf[zbi]));
        ZigbeeConf[zbi].action_pool_idx = ACTION_POOL_IDX_NONE;
        ZigbeeConf[zbi].zbee_endpoint = 1;
        cascade_delete_pin_id((int)id);
      } else {
        char *ieee = mg_json_get_str(elem, "$.zbee_ieee");
        bool ieee_changed = false;
        if (ieee) {
          ieee_changed = (strcmp(ZigbeeConf[zbi].zbee_ieee, ieee) != 0);
          strncpy(ZigbeeConf[zbi].zbee_ieee, ieee, sizeof(ZigbeeConf[zbi].zbee_ieee) - 1);
          ZigbeeConf[zbi].zbee_ieee[sizeof(ZigbeeConf[zbi].zbee_ieee) - 1] = '\0';
          /* Нормализуем: padding невалидных символов + lowercase — иначе
           * слот не совпадёт с lowercase-IEEE из MQTT-топиков */
          zbee_validate_ieee(ZigbeeConf[zbi].zbee_ieee);
          for (int k = 0; k < 16; k++) {
            if (ZigbeeConf[zbi].zbee_ieee[k] >= 'A' && ZigbeeConf[zbi].zbee_ieee[k] <= 'F')
              ZigbeeConf[zbi].zbee_ieee[k] += 32;
          }
          mg_free(ieee);
        }
        char *label = mg_json_get_str(elem, "$.zbee_label");
        if (label) {
          strncpy(ZigbeeConf[zbi].zbee_label, label, sizeof(ZigbeeConf[zbi].zbee_label) - 1);
          ZigbeeConf[zbi].zbee_label[sizeof(ZigbeeConf[zbi].zbee_label) - 1] = '\0';
          mg_free(label);
        }
        ZigbeeConf[zbi].zbee_endpoint = (uint8_t)mg_json_get_long(elem, "$.zbee_endpoint", 1);
        ZigbeeConf[zbi].zbee_attribute = (uint16_t)mg_json_get_long(elem, "$.zbee_attribute", 0);
        char *clusters_str = mg_json_get_str(elem, "$.clusters");
        if (clusters_str) {
          ZigbeeConf[zbi].cluster_flags = clusters_json_to_flags(clusters_str);
          mg_free(clusters_str);
        } else {
          ZigbeeConf[zbi].cluster_flags = ZBEE_CL_ONOFF;
        }
        ZigbeeConf[zbi].topin = (ZigbeeConf[zbi].zbee_ieee[0] != '\0') ? 11 : 0;
        {
          /* Power On State Zigbee-слота (по умолчанию NONE - ничего не делать) */
          long pv = mg_json_get_long(elem, "$.ponr", -1);
          if (pv >= 0) ZigbeeConf[zbi].ponr = ponr_sanitize(11, pv);
        }

        /* Зонд запускаем ПОСЛЕ назначения всех полей */
        if (ieee_changed && ZigbeeConf[zbi].zbee_ieee[0] != '\0') {
            ZigbeeConf[zbi].cluster_flags = 0;
            if (z2m_enabled()) {
                ZigbeeConf[zbi].info[0] = '\0';   /* имя старого устройства не должно остаться */
                z2m_request_resub();
            }
            SendZigbeeReadProbe(ZigbeeConf[zbi].zbee_ieee, ZigbeeConf[zbi].zbee_endpoint);
        }
      }
      zbee_count++;
    }
  }

  MG_DEBUG(("select/set parsed: zbee_count=%d", zbee_count));


  mark_slice_dirty(&g_ver_select);
  mark_slice_dirty(&g_ver_timers);


  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
  uint8_t usbnum = 1;
  xQueueSend(usbQueueHandle, &usbnum, 0);
  usbnum = 2;
  xQueueSend(usbQueueHandle, &usbnum, 0);
  if (ow_released) {
    mark_slice_dirty(&g_ver_onewire);
    mark_slice_dirty(&g_ver_sensors);
    usbnum = 5;
    xQueueSend(usbQueueHandle, &usbnum, 0);
  }
  if (zbee_count > 0) {
    usbnum = 7;
    xQueueSend(usbQueueHandle, &usbnum, 0);
  }
}

/* mg_json_get_str() не умеет пустые строки: для токена "" внутренняя проверка
 * len > 2 отсекает его и функция возвращает NULL, из-за чего пустое значение
 * молча игнорировалось и в настройках оставалось старое (User/Password
 * MQTT-сервера невозможно было очистить). Обёртка ниже возвращает
 * malloc'нутую строку (в т.ч. пустую ""), если ключ присутствует в JSON
 * и является строкой; отсутствие ключа / не-строка / битые escape — NULL
 * (старое значение сохраняется, как и раньше).
 * Определена до первого использования (parse_switch_json и все parse_* ниже). */
static char *json_get_str_allow_empty(struct mg_str json, const char *path) {
  char *result = NULL;
  int len = 0, off = mg_json_get(json, path, &len);
  if (off >= 0 && len >= 2 && json.buf[off] == '"') {
    if (len == 2) {
      result = (char *) mg_calloc(1, 1);          // "" — пустая строка
    } else if ((result = (char *) mg_calloc(1, (size_t) len)) != NULL &&
               mg_json_unescape(json, path, result, (size_t) len) == 0) {
      mg_free(result);
      result = NULL;
    }
  }
  return result;
}

/* ===================== PWM helpers (PWM без энкодера) ===================== */

/* true, если PWM-пином управляет PID-слот. pwm_id - ИНДЕКС (0..NUMPIN-1),
 * в PidConf хранится логический ID = индекс + 1 (0 = не назначен) */
bool pwm_owned_by_pid(uint8_t pwm_id) {
  if (pwm_id >= NUMPIN) return false;
  for (int p = 0; p < PID_MAX_SLOTS; p++) {
    if (PidConf[p].pwm_pin_id == (uint16_t)(pwm_id + 1)) return true;
  }
  return false;
}

/* true, если на PWM-пин ссылается связь от Encoder A (topin == 8) */
bool pwm_has_encoder_link(uint8_t pwm_id) {
  for (int a = 0; a < NUMPINLINKS; a++) {
    if (PinsLinks[a].idout != (short)(pwm_id + 1)) continue;
    int e = PinsLinks[a].idin;
    if (e >= 1 && e <= NUMPIN && PinsConf[e - 1].topin == 8) return true;
  }
  return false;
}

/* Рубильник PWM. Закрыт, если:
 *  - связанный энкодер выключен (прежнее поведение), либо
 *  - энкодера нет, бит PWMF_SWITCH установлен и PinsConf[pwm].onoff == 0.
 * Старые PWM (cron, PID) без бита PWMF_SWITCH всегда открыты. */
bool pwm_gate_open(uint8_t pwm_id) {
  if (pwm_id >= NUMPIN) return false;
  bool has_enc = false;
  for (int a = 0; a < NUMPINLINKS; a++) {
    if (PinsLinks[a].idout != (short)(pwm_id + 1)) continue;
    int e = PinsLinks[a].idin;
    if (e >= 1 && e <= NUMPIN && PinsConf[e - 1].topin == 8) {
      has_enc = true;
      if (PinsConf[e - 1].onoff == 0) return false;
    }
  }
  if (!has_enc && (PinsConf[pwm_id].pwm_flags & PWMF_SWITCH) &&
      PinsConf[pwm_id].onoff == 0)
    return false;
  return true;
}

/* Записать в CCR текущий dvalue с учётом рубильника */
void pwm_write_duty(uint8_t pwm_id) {
  if (pwm_id >= NUMPIN || PinsConf[pwm_id].topin != 5) return;
  if (PinsInfo[pwm_id].tim == NULL) return;
  uint32_t pulse = 0;
  if (pwm_gate_open(pwm_id)) {
    pulse = (uint32_t)((uint64_t)PinsConf[pwm_id].dvalue *
                       PinsConf[pwm_id].pwmmax / 100ULL);
  }
  __HAL_TIM_SET_COMPARE(&htim[pwm_id], PinsInfo[pwm_id].tim_channel, pulse);
}

/* Установить duty 0..100 % (Zigbee-диммер, API): dvalue + CCR */
/* pwm_id - ИНДЕКС пина (0..NUMPIN-1), не логический ID */
void pwm_set_percent(uint8_t pwm_id, int percent) {
  if (pwm_id >= NUMPIN || PinsConf[pwm_id].topin != 5) return;
  if (is_pin_in_autotune(pwm_id)) return; /* AutoTune lock */
  if (percent < 0) percent = 0;
  if (percent > 100) percent = 100;
  PinsConf[pwm_id].dvalue = percent;
  pwm_write_duty(pwm_id);
}

/* Применить полярность из бита PWMF_INVERT на лету: меняем только CCxP
 * (и OISx у TIM1/TIM8), бит включения канала CCxE не трогаем. */
void pwm_apply_polarity(uint8_t pwm_id) {
  if (pwm_id >= NUMPIN || PinsConf[pwm_id].topin != 5) return;
  TIM_TypeDef *t = PinsInfo[pwm_id].tim;
  if (t == NULL) return;
  uint32_t ch = PinsInfo[pwm_id].tim_channel; /* 0,4,8,12 = сдвиг в CCER */
  bool inv = (PinsConf[pwm_id].pwm_flags & PWMF_INVERT) != 0;
  uint32_t ccp = (uint32_t)TIM_CCER_CC1P << ch;
  taskENTER_CRITICAL();
  uint32_t v = t->CCER;
  v = inv ? (v | ccp) : (v & ~ccp);
  t->CCER = v;
  if (t == TIM1 || t == TIM8) {
    uint32_t ois = (uint32_t)TIM_CR2_OIS1 << (ch >> 1);
    uint32_t c2 = t->CR2;
    c2 = inv ? (c2 | ois) : (c2 & ~ois);
    t->CR2 = c2;
  }
  taskEXIT_CRITICAL();
}

void parse_onoff_json(const char *json_string, struct dbPinsConf *PinsConf,
                      int num_pins) {
  struct mg_str body = mg_str_n(json_string, strlen(json_string));

  long id_val = mg_json_get_long(body, "$.id", -1);
  long onoff_val = mg_json_get_long(body, "$.onoff", -1);

  if (id_val < 0 || onoff_val < 0) {
    LOG_Z2M("onoff: REJECT invalid JSON id=%ld onoff=%ld\r\n", id_val, onoff_val);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  onoffid = (int32_t)id_val;
  uint8_t onoff = (uint8_t)onoff_val;

  int zbi = -1;
  if (IsZigbeePin(onoffid)) {
    /* ZigbeeConf slot: новые ID 90..289 */
    zbi = ZbeeIdx(onoffid);
  }

  if (zbi >= 0) {
    ZigbeeConf[zbi].onoff = onoff;
    /* On/Off - только Master Enable для этого ID. Ползунок не управляет
     * устройством и не запускает связи/действия. Физическое управление идет
     * через /api/zigbee/command, флаг Zigbee-страницы - /api/zigbee/enable. */
    LOG_Z2M("onoff: id=%d enable=%d (flag only)\r\n", ZbeeIdFromIdx(zbi), onoff);

    /* Сохраняем на USB */
    extern osMessageQueueId_t usbQueueHandle;
    uint32_t usbnum = 7;
    if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);

    /* OnOff Zigbee-PIR меняет строку на странице Security — обновляем её ETag */
    if (zbee_is_pir(&ZigbeeConf[zbi])) mark_slice_dirty(&g_ver_security);

    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  if (onoffid >= 1 && onoffid <= num_pins) {
    int pin_idx = (int)onoffid - 1;
    PinsConf[pin_idx].onoff = onoff;
    printf("Updated pin %" PRId32 ": onoff = %d\n", onoffid, onoff);

    /* PWM-строка без энкодера: рубильник живёт на самом PWM-пине. Бит
     * PWMF_SWITCH ставится при первом использовании ползунка, поэтому старые
     * PWM (cron, PID) не гаснут после обновления. PID-пин рубильника не имеет. */
    if (PinsConf[pin_idx].topin == 5 && !pwm_owned_by_pid((uint8_t)pin_idx) &&
        !pwm_has_encoder_link((uint8_t)pin_idx) &&
        !is_pin_in_autotune((uint8_t)pin_idx)) {
      PinsConf[pin_idx].pwm_flags |= PWMF_SWITCH;
      pwm_write_duty((uint8_t)pin_idx);
    }

/* Сброс связанного PWM в 0 при выключении - только у энкодера (мера
     * безопасности). У Switch/Button/Security ползунок - только флаг. */
    for (int a = 0; PinsConf[pin_idx].topin == 8 && a < NUMPINLINKS; a++) {
      if (PinsLinks[a].idin == (int)onoffid) {
        int out_id = PinsLinks[a].idout;
        if (out_id < 1 || out_id > NUMPIN) continue; /* Zigbee/мусор — не PWM */
        int idpwm = out_id - 1;
        if (PinsConf[idpwm].topin == 5) {
          if (is_pin_in_autotune(idpwm)) continue;
          uint32_t pulse = 0;
          if (onoff != 0) {
            pulse = (uint32_t)((uint64_t)PinsConf[idpwm].dvalue *
                               PinsConf[idpwm].pwmmax / 100ULL);
          }
          __HAL_TIM_SET_COMPARE(&htim[idpwm], PinsInfo[idpwm].tim_channel, pulse);
          printf("onoff->PWM pin %d: pulse=%lu\n", out_id, (unsigned long)pulse);
        }
      }
    }

    /*********************************************************/
    mqtt_queue_send_safe(8, (uint8_t)pin_idx, 0, 0);
    /*********************************************************/

    /* Deferred USB save: debounce 5s — rapid on/off toggles batch into one write */
    {
      static uint32_t s_onoff_last_save_tick = 0;
      uint32_t now = HAL_GetTick();
      if ((now - s_onoff_last_save_tick) >= 5000) {
        int usbnum = 1;
        xQueueSend(usbQueueHandle, &usbnum, 0);
        s_onoff_last_save_tick = now;
      }
    }

  } else {
    printf("Invalid id: %" PRId32 "\n", onoffid);
  }

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}

void handle_onoff_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    parse_onoff_json(hm->body.buf, PinsConf, NUMPIN);
    /* Mark the relevant version counter dirty immediately so ETag changes.
       SetPinConfig() also does this, but only after the save queue drains;
       if the filesystem is unavailable the version would never increment. */
    if (onoffid >= 1 && onoffid <= NUMPIN) {
      switch (PinsConf[onoffid - 1].topin) {
        case 1:  mark_slice_dirty(&g_ver_button);   break;
        case 3:  mark_slice_dirty(&g_ver_switch);    break;
        case 5:  mark_slice_dirty(&g_ver_encoder);   break;
        case 8:  mark_slice_dirty(&g_ver_encoder);   break;
        case 10: mark_slice_dirty(&g_ver_security);  break;
      }
      mark_slice_dirty(&g_ver_pins);
    }
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}

void handle_pintopin_get(struct mg_connection *c) {
  /* Стримим напрямую в сокет чанками: лимит g_body (32К) не ограничивает
   * количество связей (при NUMPINLINKS > ~700 JSON не влезает в g_body). */
  mg_printf(c, "HTTP/1.1 200 OK\r\n"
               "Content-Type: application/json\r\n"
               "Transfer-Encoding: chunked\r\n"
               "Connection: close\r\n\r\n");

  char buf[512];
  size_t n = 0;
  n += (size_t)snprintf(buf + n, sizeof(buf) - n, "[");

  bool first = true;
  for (int i = 0; i < NUMPINLINKS; i++) {
    struct dbPinToPin link;
    taskENTER_CRITICAL();
    link = PinsLinks[i];
    taskEXIT_CRITICAL();

    if (link.idin == 0 && link.idout == 0)
      continue;

    /* Флашим буфер, если очередная запись может не поместиться.
     * Порог 192: запись стала длиннее на ~60 байт из-за "cexpr"
     * (выражение до 46 символов + кавычки). */
    if (sizeof(buf) - n < 192) {
      mg_http_write_chunk(c, buf, n);
      n = 0;
    }

    char esc_pp_pins[16];
    char ce_raw[COND_LEN];
    char ce_expr[2 * COND_LEN + 8];
    json_escape_str(esc_pp_pins, link.pins, sizeof(esc_pp_pins));
    cond_text_copy(link.cond, ce_raw, sizeof(ce_raw));
    json_escape_str(ce_expr, ce_raw, sizeof(ce_expr));

    int w = snprintf(buf + n, sizeof(buf) - n,
                     "%s{\"idin\":%d,\"idout\":%d,\"pins\":\"%s\",\"cond\":%d,"
                     "\"cexpr\":\"%s\"}",
                     first ? "" : ",", link.idin, link.idout, esc_pp_pins,
                     link.cond, ce_expr);
    if (w < 0 || (size_t)w >= sizeof(buf) - n)
      break; /* не должно происходить: флаш при остатке < 192 */
    n += (size_t)w;
    first = false;
  }

  n += (size_t)snprintf(buf + n, sizeof(buf) - n, "]");
  mg_http_write_chunk(c, buf, n);
  mg_http_write_chunk(c, "", 0); /* терминальный чанк — keep-alive сохраняется */
}

#define PINTOPIN_PAGE_DEF_LIMIT 40
#define PINTOPIN_PAGE_MAX_LIMIT 60

static bool pintopin_idin_is_switch(int id) {
  if (IsPinId(id)) return PinsConf[id - 1].topin == 3;
  if (IsZigbeePin(id)) return ZigbeeConf[ZbeeIdx(id)].zbee_role == ZBEE_ROLE_SWITCH;
  return false;
}

bool handle_pintopin_get_ex(struct mg_connection *c, struct mg_http_message *hm) {
  char buf[16];
  bool paged = false, kind_switch = false;
  long from = 0, limit = PINTOPIN_PAGE_DEF_LIMIT, only_idin = -1;

  if (mg_http_get_var(&hm->query, "from", buf, sizeof(buf)) > 0) {
    from = mg_json_get_long(mg_str(buf), "$", 0);
    paged = true;
  }
  if (mg_http_get_var(&hm->query, "limit", buf, sizeof(buf)) > 0) {
    limit = mg_json_get_long(mg_str(buf), "$", PINTOPIN_PAGE_DEF_LIMIT);
    paged = true;
  }
  if (mg_http_get_var(&hm->query, "idin", buf, sizeof(buf)) > 0) {
    only_idin = mg_json_get_long(mg_str(buf), "$", -1);
    paged = true;
  }
  if (mg_http_get_var(&hm->query, "kind", buf, sizeof(buf)) > 0) {
    kind_switch = (strcmp(buf, "switch") == 0);
    paged = true;
  }
  if (!paged) {
    handle_pintopin_get(c);
    return false;
  }
  if (from < 0) from = 0;
  if (limit <= 0) limit = PINTOPIN_PAGE_DEF_LIMIT;
  if (limit > PINTOPIN_PAGE_MAX_LIMIT) limit = PINTOPIN_PAGE_MAX_LIMIT;

  mg_printf(c, "HTTP/1.1 200 OK\r\n"
               "Content-Type: application/json\r\n"
               "Transfer-Encoding: chunked\r\n"
               "Cache-Control: no-cache\r\n"
               "\r\n");
  mg_http_printf_chunk(c, "{\"ver\":%lu,\"data\":[", (unsigned long)g_ver_switch);

  long emitted = 0, next = -1;
  bool first = true;

  for (long k = from; k < NUMPINLINKS; k++) {
    struct dbPinToPin link;
    taskENTER_CRITICAL();
    link = PinsLinks[k];
    taskEXIT_CRITICAL();

    if (link.idin == 0 && link.idout == 0) continue;
    if (only_idin >= 0 && link.idin != only_idin) continue;
    if (kind_switch && !pintopin_idin_is_switch(link.idin)) continue;
    if (emitted >= limit) { next = k; break; }

    char esc_pp_pins[16];
    char ce_raw[COND_LEN];
    char ce_expr[2 * COND_LEN + 8];
    char rec[200];
    json_escape_str(esc_pp_pins, link.pins, sizeof(esc_pp_pins));
    cond_text_copy(link.cond, ce_raw, sizeof(ce_raw));
    json_escape_str(ce_expr, ce_raw, sizeof(ce_expr));

    int w = snprintf(rec, sizeof(rec),
                     "%s{\"idin\":%d,\"idout\":%d,\"pins\":\"%s\",\"cond\":%d,"
                     "\"cexpr\":\"%s\"}",
                     first ? "" : ",", link.idin, link.idout, esc_pp_pins,
                     link.cond, ce_expr);
    if (w < 0 || (size_t)w >= sizeof(rec)) continue;
    mg_http_write_chunk(c, rec, (size_t)w);
    first = false;
    emitted++;
  }

  mg_http_printf_chunk(c, "],\"next\":%ld}", next);
  mg_http_write_chunk(c, "", 0);
  return true;
}

void handle_switch_set(struct mg_connection *c, struct mg_http_message *hm) {
  if (hm->body.len > 0) {
    //	printf("We got a switch JSON: %.*s\n", (int) hm->body.len,
    // hm->body.buf);
    parse_switch_json(hm->body.buf, PinsConf, PinsInfo, NUMPIN);
    /* Некорректное/слишком длинное условие — 400 с текстом, ничего не сохранено */
    if (g_cond_error) {
      mg_http_reply(c, 400, s_json_header,
                    "{\"status\":false,\"message\":\"%s\"}",
                    g_cond_error_msg);
      return;
    }
    /* Новый слот встроенного пула выражений -> сохранить cond.ini */
    if (cond_pool_take_dirty()) {
      uint8_t poolnum = 8;
      if (xQueueSend(usbQueueHandle, &poolnum, 0) != pdPASS) cond_pool_set_dirty();
    }
    /* ETag меняем сразу, как в handle_onoff_set: Zigbee-ветка пишет конфиг
     * через SetZigbeeConfig() (usbnum=7), который g_ver_switch НЕ трогает,
     * а физическая — только когда разгрузится очередь USB-записи
     * (SetPinConfig). Без немедленного инкремента браузер получает 304
     * и показывает старое info, даже если значение уже очищено в RAM. */
    mark_slice_dirty(&g_ver_switch);
    /* Нет свободных слотов в PinsLinks — сообщаем клиенту, а не молча теряем связь */
    if (g_pintopin_overflow) {
      mg_http_reply(c, 507, "Content-Type: application/json\r\n",
                    "{\"status\":false,\"message\":\"No free slots in "
                    "PinsLinks (limit %d). Remove unused connections "
                    "first.\"}", NUMPINLINKS);
    } else {
      char response[256]; // Формируем корректный JSON-ответ
      snprintf(
          response, sizeof(response),
          "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
          (unsigned long)hm->body.len);
      // printf("Sending response: %s\n", response);//чтобы увидеть, какой именно
      // ответ формируется перед отправкой клиенту:
      mg_http_reply(c, 200, "Content-Type: application/json\r\n", "%s",
                    response); // Отправляем ответ клиенту
    }
  } else {                   // Обработка пустого тела запроса
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}
void handle_switch_get(struct mg_connection *c) {
  handle_switches(c);
}
void gen_switch_json(const struct dbPinsInfo *pins_info,
                     const struct dbPinsConf *pins_conf, int num_pins,
                     char *buffer, int buffer_size) {
  int offset = 0;
  int first_switch = 1; // Флаг для определения первого переключателя
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "{\"lang\":\"%s\",\"switches\":[", SetSettings.lang);
  
  // Физические пины с topin == 3
  for (uint8_t i = 0; i < num_pins && offset < buffer_size; i++) {
    if (pins_conf[i].topin == 3) { // If pin is a SWITCH
      if (!first_switch) { // Если это не первый элемент, добавляем запятую
        offset += snprintf(buffer + offset, buffer_size - offset, ",");
      } else {
        first_switch = 0; // Сбрасываем флаг после первого переключателя
      }
      offset +=
          snprintf(buffer + offset, buffer_size - offset,
                   "{\"topin\":%d,\"id\":%d,\"pins\":\"%s\",\"ptype\":%d,"
                   "\"pinact\":{},\"info\":\"%s\",\"onoff\":%d}",
                   pins_conf[i].topin, i + 1, pins_info[i].pins, pins_conf[i].ptype,
                   pins_conf[i].info, pins_conf[i].onoff);
    }
  }
  
  // Zigbee выключатели (zbee_role == ZBEE_ROLE_SWITCH)
  for (uint8_t i = 0; i < NUMZBEE && offset < buffer_size; i++) {
    if (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH) {
      if (!first_switch) {
        offset += snprintf(buffer + offset, buffer_size - offset, ",");
      } else {
        first_switch = 0;
      }
      int zigbee_id = ZbeeIdFromIdx(i);
      
      // Payload: если vbtn_mode == PASSTHROUGH и pt_single задан, используем его
      char esc_pins[64];
      if (ZigbeeConf[i].vbtn_mode == VBTN_MODE_PASSTHROUGH &&
          ZigbeeConf[i].pt_single[0] != '\0') {
        snprintf(esc_pins, sizeof(esc_pins), "%s", ZigbeeConf[i].pt_single);
      } else {
    	  snprintf(esc_pins, sizeof(esc_pins), "ZB_%.16s", ZigbeeConf[i].zbee_ieee);
      }
      
      offset +=
          snprintf(buffer + offset, buffer_size - offset,
                   "{\"topin\":11,\"id\":%d,\"pins\":\"%s\",\"ptype\":0,"
                   "\"pinact\":{},\"info\":\"%s\",\"onoff\":%d,\"state\":%d}",
                   zigbee_id, esc_pins, ZigbeeConf[i].info,
                   ZigbeeConf[i].onoff, ZigbeeConf[i].state);
    }
  }
  
  if (offset < buffer_size) {
    offset += snprintf(buffer + offset, buffer_size - offset, "]}");
  }
  //    printf("Generated switch JSON:\n%s\n", buffer);
}
// void initialize_PinsLinks() {
//    for (int i = 0; i < NUMPINLINKS; i++) {
//        PinsLinks[i].idin = -1;
//        PinsLinks[i].idout = -1;
//        PinsLinks[i].flag = 0;
//    }
//    printf("PinsLinks initialized\r\n");

// Для проверки инициализации
//    for (int i = 0; i < NUMPINLINKS; i++) {
//        printf("DEBUG: After init - PinsLinks[%d]: idin=%d, idout=%d,
//        flag=%d\r\n",
//               i, PinsLinks[i].idin, PinsLinks[i].idout, PinsLinks[i].flag);
//    }
//}

/*******************************************************************************************************************/
void parse_switch_json(char *json, struct dbPinsConf *PinsConf,
                       const struct dbPinsInfo *PinsInfo, int count) {
  struct mg_str body = mg_str_n(json, strlen(json));
  g_pintopin_overflow = false;
  g_cond_error = false;

  long id_val = mg_json_get_long(body, "$.id", -1);
  if (id_val < 0) {
    printf("Error: 'id' is not a number or not found\r\n");
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  /* Условие для создаваемой связи: свободное выражение "cexpr" или номер
   * библиотеки "cond" (0 = нет). Разбираем ДО любых изменений, чтобы
   * некорректное условие не оставило связи наполовину сохранёнными. */
  int cond_val = cond_parse_json(body);
  if (cond_val == COND_PARSE_ERR) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  /* Ключей условия нет — у новой связи условия не будет (как раньше) */
  if (cond_val == COND_PARSE_KEEP) cond_val = COND_IDX_NONE;

  /* Номер связи (idout), к которой относится условие. Нужен, потому что у
   * выключателя бывает несколько связей с РАЗНЫМИ условиями, а в теле запроса
   * приходит весь pinact списка. -1 = старый веб, условие ко всем новым. */
  long condtarget = mg_json_get_long(body, "$.condtarget", -1);

  /* ── Zigbee выключатель (новые ID 90..289) ── */
  if (IsZigbeePin((uint16_t)id_val)) {
    int zbi = ZbeeIdx((uint16_t)id_val);
    if (zbi < 0 || zbi >= NUMZBEE) {
      printf("Zigbee switch ID out of bounds %ld\r\n", id_val);
      if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
      return;
    }
    if (mg_json_get(body, "$.onoff", NULL) >= 0) {
      ZigbeeConf[zbi].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", ZigbeeConf[zbi].onoff);
      char *info = json_get_str_allow_empty(body, "$.info");
      if (info) {
        strncpy(ZigbeeConf[zbi].info, info, sizeof(ZigbeeConf[zbi].info) - 1);
        ZigbeeConf[zbi].info[sizeof(ZigbeeConf[zbi].info) - 1] = '\0';
        mg_free(info);
      }
      int usbnum = 7;
      xQueueSend(usbQueueHandle, &usbnum, 0);
    }

    /* Связи для Zigbee — PinsLinks[idin >= NUMPIN] */
    if (mg_json_get(body, "$.setrpins", NULL) >= 0) {
      char *pins = mg_json_get_str(body, "$.pins");
      if (pins) {
        /* Очищаем старую связь для этого idin */
        for (int j = 0; j < NUMPINLINKS; j++) {
          if (PinsLinks[j].idin == (short)id_val) {
            memset(&PinsLinks[j], 0, sizeof(PinsLinks[j]));
          }
        }
        int pa_ofs = mg_json_get(body, "$.pinact", NULL);
        if (pa_ofs >= 0) {
          struct mg_str pa = mg_str_n(json + pa_ofs, strlen(json) - (size_t)pa_ofs);
          size_t pos = 0;
          struct mg_str key, val;
          while ((pos = mg_json_next(pa, pos, &key, &val)) > 0) {
            if (val.len > 0 && key.len > 0) {
              const char *kbuf = key.buf;
              size_t klen_raw = key.len;
              if (klen_raw >= 2 && kbuf[0] == '"' && kbuf[klen_raw - 1] == '"') {
                kbuf++;
                klen_raw -= 2;
              }
              char keybuf[16];
              size_t klen = klen_raw < sizeof(keybuf) - 1 ? klen_raw : sizeof(keybuf) - 1;
              memcpy(keybuf, kbuf, klen);
              keybuf[klen] = '\0';
              int pin_id = atoi(keybuf);

              int findex = -1;
              for (int j = 0; j < NUMPINLINKS; j++) {
                if (PinsLinks[j].idin == 0 && PinsLinks[j].idout == 0) {
                  findex = j;
                  break;
                }
              }
              if (findex != -1) {
                PinsLinks[findex].idin = (short)id_val;
                PinsLinks[findex].idout = (short)pin_id;
                if (pin_id >= 1 && pin_id <= NUMPIN) {
                  strncpy(PinsLinks[findex].pins, PinsInfo[pin_id - 1].pins,
                          sizeof(PinsLinks[findex].pins) - 1);
                } else {
                  /* Фиксированный маркер — реальное имя собирается в handle_switches() */
                  memcpy(PinsLinks[findex].pins, "ZBEE", 4);
                }
                PinsLinks[findex].pins[sizeof(PinsLinks[findex].pins) - 1] = '\0';
                /* Zigbee-связи пересоздаются целиком (условие при этом
                 * терялось). Старый веб (без "condtarget") - условие ко всем
                 * связям, как раньше; новый веб присылает "condtarget", и тогда
                 * условие получает только выбранная связь. */
                PinsLinks[findex].cond =
                    (condtarget < 0 || condtarget == pin_id) ? (uint8_t)cond_val : 0;
              } else {
                g_pintopin_overflow = true;
                printf("No free space in PinsLinks (idin=%ld)!\r\n", id_val);
              }
            }
          }
        }
        mg_free(pins);
      }
      int usbnum = 4;
      xQueueSend(usbQueueHandle, &usbnum, 0);
    }
    if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  /* ── Физический пин (id 1..NUMPIN) ── */
  int id = (int)id_val;
  if (id < 1 || id > count) {
    printf("switch ID out of bounds %d\r\n", id);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int pin_idx = id - 1;

  if (mg_json_get(body, "$.ptype", NULL) >= 0) {
    long ptype_val = mg_json_get_long(body, "$.ptype", -1);
    if (ptype_val >= 0) {
      PinsConf[pin_idx].ptype = (uint8_t)ptype_val;
    }
    char *info = json_get_str_allow_empty(body, "$.info");
    if (info) {
      strncpy(PinsConf[pin_idx].info, info, sizeof(PinsConf[pin_idx].info) - 1);
      PinsConf[pin_idx].info[sizeof(PinsConf[pin_idx].info) - 1] = '\0';
      mg_free(info);
    }
    PinsConf[pin_idx].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", PinsConf[pin_idx].onoff);
    int usbnum = 1;
    xQueueSend(usbQueueHandle, &usbnum, 0);
  } else if (mg_json_get(body, "$.setrpins", NULL) >= 0) {
	    /* Имя пина в связи ставится ниже из PinsInfo; PinsLinks[pin_idx] здесь не трогаем */
    int pa_ofs = mg_json_get(body, "$.pinact", NULL);
    if (pa_ofs >= 0) {
      struct mg_str pa = mg_str_n(json + pa_ofs, strlen(json) - (size_t)pa_ofs);
      size_t pos = 0;
      struct mg_str key, val;
      while ((pos = mg_json_next(pa, pos, &key, &val)) > 0) {
        if (val.len > 0 && key.len > 0) {
          const char *kbuf = key.buf;
          size_t klen_raw = key.len;
          if (klen_raw >= 2 && kbuf[0] == '"' && kbuf[klen_raw - 1] == '"') {
            kbuf++;
            klen_raw -= 2;
          }
          char keybuf[16];
          size_t klen = klen_raw < sizeof(keybuf) - 1 ? klen_raw : sizeof(keybuf) - 1;
          memcpy(keybuf, kbuf, klen);
          keybuf[klen] = '\0';
          int pin_id = atoi(keybuf);
          char valbuf[16];
          const char *vbuf = val.buf;
          size_t vlen_raw = val.len;
          if (vlen_raw >= 2 && vbuf[0] == '"' && vbuf[vlen_raw - 1] == '"') {
            vbuf++;
            vlen_raw -= 2;
          }
          size_t vlen = vlen_raw < sizeof(valbuf) - 1 ? vlen_raw : sizeof(valbuf) - 1;
          memcpy(valbuf, vbuf, vlen);
          valbuf[vlen] = '\0';

          int findex = -1;
          int eindex = -1;
          for (int i = 0; i < NUMPINLINKS; i++) {
            if (PinsLinks[i].idin == id && PinsLinks[i].idout == pin_id) {
              eindex = i;
              break;
            }
            if (findex == -1 && PinsLinks[i].idin == 0) {
              findex = i;
            }
          }
          int indextu = (eindex != -1) ? eindex : findex;
          if (indextu != -1) {
            PinsLinks[indextu].idin = id;
            PinsLinks[indextu].idout = pin_id;
            if (pin_id >= 1 && pin_id <= NUMPIN) {
              strncpy(PinsLinks[indextu].pins, PinsInfo[pin_id - 1].pins,
                      sizeof(PinsLinks[indextu].pins) - 1);
            } else {
              /* Фиксированный маркер — реальное имя собирается в handle_switches() */
              memcpy(PinsLinks[indextu].pins, "ZBEE", 4);
            }
            PinsLinks[indextu].pins[sizeof(PinsLinks[indextu].pins) - 1] = '\0';
            /* Старый веб (без "condtarget"): условие — только НОВОЙ связи,
             * чтобы полный pinact из модалки не перетирал условия остальных.
             * Новый веб присылает "condtarget" — тогда условие правится у
             * конкретной связи, даже уже существующей. */
            if (eindex == -1 && condtarget < 0) {
              PinsLinks[indextu].cond = (uint8_t)cond_val;
            }
            if (condtarget == pin_id) {
              PinsLinks[indextu].cond = (uint8_t)cond_val;
            }
          } else {
            g_pintopin_overflow = true;
            printf("No free space in PinsLinks array. Last checked: findex=%d, "
                   "eindex=%d\r\n",
                   findex, eindex);
          }
        }
      }
    }
    int usbnum = 4;
    xQueueSend(usbQueueHandle, &usbnum, 0);
  } else {
    printf("Unknown JSON type received: %s\n", json);
  }

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}
/*******************************************************************************************************************/
void handle_button_get(struct mg_connection *c, struct mg_http_message *hm) {
  handle_buttons(c, hm);
}
/* ── Проверка длины строковых полей JSON: отказывать, а не обрезать ──
 * Обрезанное действие может тихо ослабить условие блокировки
 * ("6:1?D2&D3" -> "6:1?D2"), поэтому переполнение = ответ 400 без сохранения.
 * Возвращает true, если ответ 400 уже отправлен. */
static bool reply_if_str_too_long(struct mg_connection *c, struct mg_str body,
                                  const char *const *paths, const int *limits,
                                  int count) {
  for (int i = 0; i < count; i++) {
    char *v = mg_json_get_str(body, paths[i]);
    if (!v) continue;
    int len = (int)strlen(v);
    mg_free(v);
    if (len >= limits[i]) {
      char msg[128];
      snprintf(msg, sizeof(msg),
               "{\"status\":false,\"message\":\"Field %s too long: %d chars, "
               "max %d - refused (not truncated)\"}",
               paths[i], len, limits[i] - 1);
      printf("[set] REJECT %s: %d chars (max %d)\r\n", paths[i], len,
             limits[i] - 1);
      mg_http_reply(c, 400, s_json_header, "%s", msg);
      if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
      return true;
    }
  }
  return false;
}

static bool json_action_is_real(struct mg_str body, const char *path) {
  char *v = mg_json_get_str(body, path);
  bool real = (v != NULL && v[0] != '\0' && strcmp(v, "None") != 0);
  if (v) mg_free(v);
  return real;
}

void handle_button_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    struct mg_str body = mg_str_n(hm->body.buf, hm->body.len);
    long id_val = mg_json_get_long(body, "$.id", -1);

    {
      /* Строки действий (с условиями) не должны обрезаться: отказ целиком */
      const char *const act_paths[] = {"$.sclick", "$.dclick", "$.lpress"};
      const int act_limits[] = {125, 125, 125};
      if (reply_if_str_too_long(c, body, act_paths, act_limits, 3)) return;
    }

    if (IsZigbeePin((int)id_val)) {
      int zbi = ZbeeIdx((int)id_val);
      if (ZigbeeConf[zbi].zbee_role == ZBEE_ROLE_TRIGGER) {
        if (ZigbeeConf[zbi].action_pool_idx == ACTION_POOL_IDX_NONE &&
            (json_action_is_real(body, "$.sclick") ||
             json_action_is_real(body, "$.dclick") ||
             json_action_is_real(body, "$.lpress"))) {
          /* Слот пула нужен, только если есть настоящее действие. Раньше при
           * исчерпании пула (NUMACTIONPOOL слотов на все Zigbee-кнопки) действия
           * молча не сохранялись, а ответ был status:true. Теперь - 507. */
          ZigbeeConf[zbi].action_pool_idx = zbee_action_alloc();
          if (ZigbeeConf[zbi].action_pool_idx == ACTION_POOL_IDX_NONE) {
            mg_http_reply(c, 507, extra_headers,
                          "{\"status\":false,\"message\":\"No free slots in "
                          "Zigbee action pool (limit %d). Clear the actions of "
                          "another Zigbee button first.\"}", NUMACTIONPOOL);
            return;
          }
        }
        uint8_t idx = ZigbeeConf[zbi].action_pool_idx;
        char *action_str = mg_json_get_str(body, "$.sclick");
        if (action_str && idx < NUMACTIONPOOL) {
          strncpy(ZigbeeActionPoolArr[idx].sclick, action_str,
                  sizeof(ZigbeeActionPoolArr[idx].sclick) - 1);
          ZigbeeActionPoolArr[idx].sclick[sizeof(ZigbeeActionPoolArr[idx].sclick) - 1] = '\0';
          mg_free(action_str);
        } else if (action_str) { mg_free(action_str); }
        char *dclick_str = mg_json_get_str(body, "$.dclick");
        if (dclick_str && idx < NUMACTIONPOOL) {
          strncpy(ZigbeeActionPoolArr[idx].dclick, dclick_str,
                  sizeof(ZigbeeActionPoolArr[idx].dclick) - 1);
          ZigbeeActionPoolArr[idx].dclick[sizeof(ZigbeeActionPoolArr[idx].dclick) - 1] = '\0';
          mg_free(dclick_str);
        } else if (dclick_str) { mg_free(dclick_str); }
        char *lpress_str = mg_json_get_str(body, "$.lpress");
        if (lpress_str && idx < NUMACTIONPOOL) {
          strncpy(ZigbeeActionPoolArr[idx].lpress, lpress_str,
                  sizeof(ZigbeeActionPoolArr[idx].lpress) - 1);
          ZigbeeActionPoolArr[idx].lpress[sizeof(ZigbeeActionPoolArr[idx].lpress) - 1] = '\0';
          mg_free(lpress_str);
        } else if (lpress_str) { mg_free(lpress_str); }
        char *info = json_get_str_allow_empty(body, "$.info");
        if (info) {
          strncpy(ZigbeeConf[zbi].zbee_label, info,
                  sizeof(ZigbeeConf[zbi].zbee_label) - 1);
          ZigbeeConf[zbi].zbee_label[sizeof(ZigbeeConf[zbi].zbee_label) - 1] = '\0';
          mg_free(info);
        }

        extern volatile uint32_t g_ver_button;
        mark_slice_dirty(&g_ver_button);

        extern osMessageQueueId_t usbQueueHandle;
        uint32_t usbnum = 7;
        if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);

        mg_http_reply(c, 200, extra_headers,
                      "{\"status\":true,\"message\":\"Zigbee button updated\"}");
        return;
      }
      mg_http_reply(c, 400, extra_headers,
                    "{\"status\":false,\"message\":\"Zigbee trigger not found\"}");
      return;
    }

    parse_button_json(hm->body.buf, PinsConf, PinsInfo, NUMPIN);
    if (g_pintopin_overflow) {
      MG_INFO(("Response headers for connection %ld:", c->id));
      log_headers(extra_headers);
      mg_http_reply(c, 507, extra_headers,
                    "{\"status\":false,\"message\":\"No free slots in "
                    "PinsLinks (limit %d). Remove unused connections "
                    "first.\"}", NUMPINLINKS);
      return;
    }
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}
void gen_button_json(const struct dbPinsInfo *pins_info,
                     struct dbPinsConf *pins_conf, int num_pins, char *buffer,
                     int buffer_size) {
  int offset = 0;
  int first_button = 1; // Флаг для определения первой кнопки

  offset += snprintf(buffer + offset, buffer_size - offset,
                     "{\"lang\":\"%s\",\"buttons\":[", SetSettings.lang);
  for (int i = 0; i < num_pins && offset < buffer_size; i++) {
    if (pins_conf[i].topin == 1) { // If pin is a BUTTON
      if (!first_button) { // Если это не первый элемент, добавляем запятую
        offset += snprintf(buffer + offset, buffer_size - offset, ",");
      } else {
        first_button = 0; // Сбрасываем флаг после первой кнопки
      }
      offset += snprintf(
          buffer + offset, buffer_size - offset,
          "{\"topin\":%d,\"id\":%d,\"pins\":\"%s\",\"ptype\":%d,"
          "\"sclick\":\"%s\",\"dclick\":\"%s\",\"lpress\":\"%s\","
          "\"pinact\":{",
          pins_conf[i].topin, i + 1, pins_info[i].pins, pins_conf[i].ptype,
          pins_conf[i].sclick, pins_conf[i].dclick, pins_conf[i].lpress);

      // ZERG, Здесь логика для заполнения pinact (pinact":{})
      offset += snprintf(buffer + offset, buffer_size - offset, "},");

      offset += snprintf(buffer + offset, buffer_size - offset,
                         "\"info\":\"%s\",\"onoff\":%d}", pins_conf[i].info,
                         pins_conf[i].onoff);
    }
  }
  if (offset < buffer_size) {
    offset += snprintf(buffer + offset, buffer_size - offset, "]}");
  }
  //    printf("Generated BUTTON JSON:\n%s\n", buffer);
}
void parse_button_json(char *json, struct dbPinsConf *PinsConf,
                       const struct dbPinsInfo *PinsInfo, int count) {
  struct mg_str body = mg_str_n(json, strlen(json));
  g_pintopin_overflow = false;

  long id_val = mg_json_get_long(body, "$.id", -1);
  if (id_val < 0) {
    printf("Error: 'id' is not a number or not found\n");
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int id = (int)id_val;
  if (id < 1 || id > count) {
    printf("button ID out of bounds %d\r\n", id);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int pin_idx = id - 1;

  if (mg_json_get(body, "$.setrpins", NULL) >= 0) {
    int pa_ofs = mg_json_get(body, "$.pinact", NULL);
    if (pa_ofs >= 0) {
        /* Имя пина в связи ставится ниже из PinsInfo; PinsLinks[pin_idx] здесь не трогаем */
      struct mg_str pa = mg_str_n(json + pa_ofs, strlen(json) - (size_t)pa_ofs);
      size_t pos = 0;
      struct mg_str key, val;
      while ((pos = mg_json_next(pa, pos, &key, &val)) > 0) {
        if (val.len > 0 && key.len > 0) {
          const char *kbuf = key.buf;
          size_t klen_raw = key.len;
          if (klen_raw >= 2 && kbuf[0] == '"' && kbuf[klen_raw - 1] == '"') {
            kbuf++;
            klen_raw -= 2;
          }
          char keybuf[16];
          size_t klen = klen_raw < sizeof(keybuf) - 1 ? klen_raw : sizeof(keybuf) - 1;
          memcpy(keybuf, kbuf, klen);
          keybuf[klen] = '\0';
          int pin_id = atoi(keybuf);
          char valbuf[16];
          const char *vbuf = val.buf;
          size_t vlen_raw = val.len;
          if (vlen_raw >= 2 && vbuf[0] == '"' && vbuf[vlen_raw - 1] == '"') {
            vbuf++;
            vlen_raw -= 2;
          }
          size_t vlen = vlen_raw < sizeof(valbuf) - 1 ? vlen_raw : sizeof(valbuf) - 1;
          memcpy(valbuf, vbuf, vlen);
          valbuf[vlen] = '\0';

          int findex = -1;
          int eindex = -1;
          for (int i = 0; i < NUMPINLINKS; i++) {
            if (PinsLinks[i].idin == id && PinsLinks[i].idout == pin_id) {
              eindex = i;
              break;
            }
            if (findex == -1 && PinsLinks[i].idin == 0) {
              findex = i;
            }
          }

          int indextu = (eindex != -1) ? eindex : findex;
          if (indextu != -1) {
            PinsLinks[indextu].idin = id;
            PinsLinks[indextu].idout = pin_id;
            if (pin_id >= 1 && pin_id <= NUMPIN) {
              strncpy(PinsLinks[indextu].pins, PinsInfo[pin_id - 1].pins,
                      sizeof(PinsLinks[indextu].pins) - 1);
            } else {
              strncpy(PinsLinks[indextu].pins, valbuf,
                      sizeof(PinsLinks[indextu].pins) - 1);
            }
            PinsLinks[indextu].pins[sizeof(PinsLinks[indextu].pins) - 1] = '\0';
          } else {
            g_pintopin_overflow = true;
            printf("No free space in PinsLinks array. Last checked: "
                   "findex=%d, eindex=%d\r\n",
                   findex, eindex);
          }

          /* pinact removed —节约 BSS */

        }
      }
      int usbnum = 4;
      xQueueSend(usbQueueHandle, &usbnum, 0);
    }
  } else {
    long ptype_val = mg_json_get_long(body, "$.ptype", -1);
    if (ptype_val >= 0) {
      PinsConf[pin_idx].ptype = (uint8_t)ptype_val;
    }
    char *sclick = mg_json_get_str(body, "$.sclick");
    if (sclick) {
      strncpy(PinsConf[pin_idx].sclick, sclick, sizeof(PinsConf[pin_idx].sclick) - 1);
      PinsConf[pin_idx].sclick[sizeof(PinsConf[pin_idx].sclick) - 1] = '\0';
      mg_free(sclick);
    }
    char *dclick = mg_json_get_str(body, "$.dclick");
    if (dclick) {
      strncpy(PinsConf[pin_idx].dclick, dclick, sizeof(PinsConf[pin_idx].dclick) - 1);
      PinsConf[pin_idx].dclick[sizeof(PinsConf[pin_idx].dclick) - 1] = '\0';
      mg_free(dclick);
    }
    char *lpress = mg_json_get_str(body, "$.lpress");
    if (lpress) {
      strncpy(PinsConf[pin_idx].lpress, lpress, sizeof(PinsConf[pin_idx].lpress) - 1);
      PinsConf[pin_idx].lpress[sizeof(PinsConf[pin_idx].lpress) - 1] = '\0';
      mg_free(lpress);
    }
    char *info = json_get_str_allow_empty(body, "$.info");
    if (info) {
      strncpy(PinsConf[pin_idx].info, info, sizeof(PinsConf[pin_idx].info) - 1);
      PinsConf[pin_idx].info[sizeof(PinsConf[pin_idx].info) - 1] = '\0';
      mg_free(info);
    }
    PinsConf[pin_idx].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", PinsConf[pin_idx].onoff);
    usbnum = 1;
    xQueueSend(usbQueueHandle, &usbnum, 0);
  }

  {
    char *pins_val = mg_json_get_str(body, "$.pins");
    if (pins_val) {
      if (strcmp(PinsInfo[pin_idx].pins, pins_val) != 0) {
        printf("Warning: Pins in JSON (%s) do not match PinsInfo (%s)\n",
               pins_val, PinsInfo[pin_idx].pins);
      }
      mg_free(pins_val);
    }
  }
  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}

void handle_encoder_get(struct mg_connection *c) {
  handle_encoders(c, NULL);
}

void handle_encoder_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    parse_encoder_json(hm->body.buf, PinsConf, PinsLinks, PinsInfo, NUMPIN);
    if (g_cond_error) {
      mg_http_reply(c, 400, extra_headers,
                    "{\"status\":false,\"message\":\"%s\"}",
                    g_cond_error_msg);
      return;
    }
    if (cond_pool_take_dirty()) {
      uint8_t poolnum = 8;
      if (xQueueSend(usbQueueHandle, &poolnum, 0) != pdPASS) cond_pool_set_dirty();
    }
    if (g_pintopin_overflow) {
      MG_INFO(("Response headers for connection %ld:", c->id));
      log_headers(extra_headers);
      mg_http_reply(c, 507, extra_headers,
                    "{\"status\":false,\"message\":\"No free slots in "
                    "PinsLinks (limit %d). Remove unused connections "
                    "first.\"}", NUMPINLINKS);
      return;
    }
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}
void gen_encoder_json(const struct dbPinsInfo *pins_info,
                      const struct dbPinsConf *pins_conf, uint8_t num_pins,
                      char *buffer, int buffer_size,
                      const struct dbPinToPin *PinsLinks, int num_pin_links) {
  int offset = 0;
  int encoder_count = 0;
  offset +=
      snprintf(buffer + offset, buffer_size - offset,
               "{\n  \"lang\": \"%s\",\n  \"encoders\": [", SetSettings.lang);

  for (uint8_t i = 0; i < num_pins && offset < buffer_size; i++) {
    if (pins_conf[i].topin == 8) { // "Encoder A"
      if (encoder_count > 0) {
        offset += snprintf(buffer + offset, buffer_size - offset, ",");
      }
      offset += snprintf(buffer + offset, buffer_size - offset, "\n    {\n");
      uint8_t encoderb_id = pins_conf[i].encoderb;
      if (encoderb_id == 0 ||
          encoderb_id > num_pins) { // Мы никогда не используем пин с ID=0 (PA0)
                                    // в качестве входа EncoderB —
                                    // StartEncoderTask() его ПРОПУСКАЕТ!
        encoderb_id = 255;
      }
      // Найдем связанный PWM-пин и его dvalue
      int pwm_dvalue = 0;
      int pwm_freq = 0;
      int pwm_max = 0;
      int enc_cond = 0; /* условие на связи энкодера (первая найденная) */
      bool found_pwm = false;
      for (uint8_t j = 0; j < num_pins; j++) {
        if (pins_conf[j].topin == 5) { // Проверяем, что это 'PWM'
          for (uint8_t k = 0; k < num_pin_links; k++) {
            if (PinsLinks[k].idin == (short)(i + 1) &&
                PinsLinks[k].idout == (short)(j + 1)) {
              pwm_dvalue = pins_conf[j].dvalue;
              pwm_freq = pins_conf[j].pwm;
              pwm_max = pins_conf[j].pwmmax;
              if (!found_pwm) enc_cond = PinsLinks[k].cond;
              found_pwm = true;
              break;
            }
          }
          if (found_pwm)
            break;
        }
      }

      const char *encb_pin_name = (encoderb_id != 255 && encoderb_id <= num_pins)
                                      ? pins_info[encoderb_id - 1].pins
                                      : "";

      /* Текст условия выгружаем вместе с номером: при переносе конфига на
       * другой контроллер номер слота встроенного пула может не совпасть. */
      char ce_raw[COND_LEN];
      char ce_expr[2 * COND_LEN + 8];
      cond_text_copy((uint8_t)enc_cond, ce_raw, sizeof(ce_raw));
      json_escape_str(ce_expr, ce_raw, sizeof(ce_expr));
      offset += snprintf(buffer + offset, buffer_size - offset,
                         "      \"topin\": %d,\n"
                         "      \"id\": %d,\n"
                         "      \"pins\": \"%s\",\n"
                         "      \"encoderb\": %d,\n"
                         "      \"encdrbpin\": \"%s\",\n"
                         "      \"dvalue\": %d,\n"
                         "      \"pwm\": %d,\n"
                         "      \"pwmmax\": %d,\n"
                         "      \"ponr\": %d,\n"
                         "      \"zbee_bind\": %d,\n"
                         "      \"cond\": %d,\n"
                         "      \"cexpr\": \"%s\",\n",
                         pins_conf[i].topin, i + 1, pins_info[i].pins, encoderb_id,
                         encb_pin_name, pwm_dvalue, pwm_freq, pwm_max,
                         pins_conf[i].ponr, pins_conf[i].zbee_bind_id,
                         enc_cond, ce_expr);
      // Обработка pinact
      offset += snprintf(buffer + offset, buffer_size - offset,
                         "      \"pinact\": {");
      uint8_t pinact_count = 0;
      for (uint8_t j = 0; j < num_pins; j++) {
        if (pins_conf[j].topin == 5) { // Проверяем, что это 'PWM'.
          for (uint8_t k = 0; k < num_pin_links; k++) {
            if (PinsLinks[k].idin == (short)(i + 1) &&
                PinsLinks[k].idout == (short)(j + 1) &&
                PinsLinks[k].pins[0] != '\0') {
              if (pinact_count > 0) {
                offset += snprintf(buffer + offset, buffer_size - offset, ", ");
              }
              offset +=
                  snprintf(buffer + offset, buffer_size - offset, "\"%s\": %d",
                           PinsLinks[k].pins, PinsLinks[k].idout);
              pinact_count++;
            }
          }
        }
      }
      offset += snprintf(buffer + offset, buffer_size - offset, "},\n");

      char gen_esc_info[64];
      json_escape_str(gen_esc_info, pins_conf[i].info, sizeof(gen_esc_info));
      offset += snprintf(buffer + offset, buffer_size - offset,
                         "      \"info\": \"%s\",\n"
                         "      \"onoff\": %d\n"
                         "    }",
                         gen_esc_info, pins_conf[i].onoff);
      encoder_count++;
    }
  }
  offset += snprintf(buffer + offset, buffer_size - offset, "\n  ]\n}");
  if (offset >= buffer_size) {
    printf("Error: JSON buffer overflow\n");
    buffer[buffer_size - 1] = '\0';
  }
  //    if (encoder_count > 0) {
  //        printf("Generated encoder JSON:\n%s\n", buffer);
  //        printf("Summary: Found %d encoders\n", encoder_count);
  //    } else {
  //        printf("No encoders found.\n");
  //    }
}
/* Применить частоту и dvalue к PWM-пину j (прежний код из Edit-ветки).
 * pwm_json - миллигерцы, dvalue_json - проценты 0..100. */
/* j - ИНДЕКС пина в PinsConf[] (с нуля), не логический ID */
static void pwm_apply_freq_duty(uint8_t j, long pwm_json, long dvalue_json) {
  if (pwm_json == 0) {
    /* Частота очищена пользователем: пин без частоты, выход в неактивном
     * уровне. Частоту таймера не трогаем: ей могут пользоваться соседние пины. */
    PinsConf[j].pwm = 0;
    PinsConf[j].pwmmax = 0;
    PinsConf[j].dvalue = 0;
    if (htim[j].Instance != NULL)
      __HAL_TIM_SET_COMPARE(&htim[j], PinsInfo[j].tim_channel, 0);
    return;
  }
  uint64_t timer_clk_mhz;
  if (PinsInfo[j].tim == TIM1 || PinsInfo[j].tim == TIM8 ||
      PinsInfo[j].tim == TIM9 || PinsInfo[j].tim == TIM10 ||
      PinsInfo[j].tim == TIM11) {
    timer_clk_mhz = 216000000ULL * 1000ULL;
  } else {
    timer_clk_mhz = 108000000ULL * 1000ULL;
  }
  uint32_t target_freq = (uint32_t)pwm_json;
  if (target_freq == 0 || target_freq > timer_clk_mhz)
    target_freq = 10000000;
  PinsConf[j].pwm = target_freq;

  uint32_t prescaler = 0;
  uint32_t period = (uint32_t)((timer_clk_mhz / (uint64_t)target_freq) - 1);
  while (period > 65535) {
    prescaler++;
    period = (uint32_t)((timer_clk_mhz /
                         ((uint64_t)target_freq * (prescaler + 1))) - 1);
  }
  PinsConf[j].pwmmax = period;

  int new_dvalue = (int)dvalue_json;
  if (new_dvalue < 0) new_dvalue = 0;
  if (new_dvalue > 100) new_dvalue = 100;
  PinsConf[j].dvalue = new_dvalue;

  __HAL_TIM_SET_PRESCALER(&htim[j], prescaler);
  __HAL_TIM_SET_AUTORELOAD(&htim[j], period);
  uint32_t pulse_json = (uint32_t)((uint64_t)new_dvalue * period / 100ULL);
  __HAL_TIM_SET_COMPARE(&htim[j], PinsInfo[j].tim_channel, pulse_json);

  printf("Updated PWM [%d] %s: freq=%lu mHz, period=%lu, psc=%lu, "
         "dvalue=%d%% = %lu steps\r\n",
         j + 1, PinsInfo[j].pins, (unsigned long)PinsConf[j].pwm,
         (unsigned long)period, (unsigned long)prescaler,
         new_dvalue, (unsigned long)pulse_json);
}

/* Edit строки "PWM без энкодера" (kind:"pwm", topin == 5).
 * Настройки пишутся в сам PWM-пин, topin не меняется: иначе Save превратил бы
 * PWM-пин в Encoder A. */
static void parse_pwm_row_edit(struct mg_str body, int id) {
  bool pid = pwm_owned_by_pid((uint8_t)id);
  bool locked = is_pin_in_autotune((uint8_t)id);
  long dvalue_json = mg_json_get_long(body, "$.dvalue", -1);
  long pwm_json = mg_json_get_long(body, "$.pwm", -1);
  bool has_pol = mg_json_get(body, "$.pol", NULL) >= 0;
  bool has_onoff = mg_json_get(body, "$.onoff", NULL) >= 0;

  if (!locked) {
    /* У PID свой dvalue (он перезаписывает его каждый цикл): берём текущий */
    long dv = pid ? (long)PinsConf[id].dvalue : dvalue_json;
    if (dv >= 0 && pwm_json >= 0 && !(pid && pwm_json == 0))
      pwm_apply_freq_duty((uint8_t)id, pwm_json, dv);

    if (has_pol) {
      long pol = mg_json_get_long(body, "$.pol", 0);
      if (pol) PinsConf[id].pwm_flags |= PWMF_INVERT;
      else PinsConf[id].pwm_flags &= (uint8_t)~PWMF_INVERT;
      pwm_apply_polarity((uint8_t)id);
    }

    /* Рубильник: только без PID (у PID свой переключатель) */
    if (!pid && has_onoff) {
      PinsConf[id].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", PinsConf[id].onoff);
      PinsConf[id].pwm_flags |= PWMF_SWITCH;
    }
    if (!pid) pwm_write_duty((uint8_t)id);
  } else {
    printf("PWM row %d: hardware settings locked by AutoTune\r\n", id + 1);
  }

  {
    long pv = mg_json_get_long(body, "$.ponr", -1);
    if (pv >= 0) {
      PinsConf[id].ponr = ponr_sanitize(5, pv);
      mark_slice_dirty(&g_ver_select); /* страница выбора пинов показывает режим */
    }
  }
  char *info = json_get_str_allow_empty(body, "$.info");
  if (info) {
    strncpy(PinsConf[id].info, info, sizeof(PinsConf[id].info) - 1);
    PinsConf[id].info[sizeof(PinsConf[id].info) - 1] = '\0';
    mg_free(info);
  }
  PinsConf[id].zbee_bind_id =
      (uint16_t)mg_json_get_long(body, "$.zbee_bind", PinsConf[id].zbee_bind_id);
  printf("PWM row edit: id=%d, pins=%s, pwm=%d, dvalue=%d, flags=0x%02X, "
         "onoff=%d, zbee_bind=%d\r\n",
         id + 1, PinsInfo[id].pins, PinsConf[id].pwm, PinsConf[id].dvalue,
         PinsConf[id].pwm_flags, PinsConf[id].onoff, PinsConf[id].zbee_bind_id);
  mark_slice_dirty(&g_ver_encoder);
  mark_slice_dirty(&g_ver_pins);
  int usbnum = 1;
  xQueueSend(usbQueueHandle, &usbnum, 0);
}

void parse_encoder_json(const char *json, struct dbPinsConf *PinsConf,
                        struct dbPinToPin *PinsLinks,
                        struct dbPinsInfo *PinsInfo, uint8_t count) {
  struct mg_str body = mg_str_n(json, strlen(json));
  uint8_t usbnum = 255;
  g_pintopin_overflow = false;
  g_cond_error = false;

  long id_val = mg_json_get_long(body, "$.id", -1);
  if (id_val < 0) {
    printf("Error: 'id' is not a number or not found\n");
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int id = (int)id_val;
  if (id < 1 || id > count) {
    printf("encoder ID out of bounds %d\r\n", id);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int pin_idx = id - 1;

  /* Условие на связь энкодера: свободное выражение "cexpr" либо номер
   * библиотеки "cond" (0 = нет). Применяется, только если ключ прислан;
   * разбираем до изменений, чтобы ошибка не оставила энкодер наполовину
   * сохранённым. */
  int cond_val = cond_parse_json(body);
  if (cond_val == COND_PARSE_ERR) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  bool has_topin = mg_json_get(body, "$.topin", NULL) >= 0;
  bool has_dvalue = mg_json_get(body, "$.dvalue", NULL) >= 0;
  bool has_pwm = mg_json_get(body, "$.pwm", NULL) >= 0;
  bool has_pwmmax = mg_json_get(body, "$.pwmmax", NULL) >= 0;
  bool is_edit_type = has_topin && (has_dvalue || has_pwm || has_pwmmax);
  bool has_pol = mg_json_get(body, "$.pol", NULL) >= 0;
  long pol_json = mg_json_get_long(body, "$.pol", 0);

  /* Строка PWM без энкодера: пишем настройки в сам PWM-пин, topin не трогаем */
  if (PinsConf[pin_idx].topin == 5) {
    parse_pwm_row_edit(body, pin_idx);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  if (is_edit_type) {
	    /* Имя пина берётся только из таблицы PinsInfo (const, Flash); из браузера не принимаем */
    PinsConf[pin_idx].topin = (uint8_t)mg_json_get_long(body, "$.topin", PinsConf[pin_idx].topin);

    long dvalue_json = mg_json_get_long(body, "$.dvalue", -1);
    long pwm_json = mg_json_get_long(body, "$.pwm", -1);
    for (uint8_t j = 0; j < count; j++) {
      if (PinsConf[j].topin == 5) {
        for (int k = 0; k < NUMPINLINKS; k++) {
          if (PinsLinks[k].idin == id && PinsLinks[k].idout == j + 1) {
            if (is_pin_in_autotune(j)) break;
            if (dvalue_json >= 0 && pwm_json >= 0 &&
                !(pwm_owned_by_pid((uint8_t)j) && pwm_json == 0))
              pwm_apply_freq_duty((uint8_t)j, pwm_json, dvalue_json);
            /* CH Polarity: применяется независимо от pwm/dvalue */
            if (has_pol) {
              if (pol_json) PinsConf[j].pwm_flags |= PWMF_INVERT;
              else PinsConf[j].pwm_flags &= (uint8_t)~PWMF_INVERT;
              pwm_apply_polarity((uint8_t)j);
            }
            break;
          }
        }
      }
    }
    {
      long pv = mg_json_get_long(body, "$.ponr", -1);
      if (pv >= 0) {
        uint8_t pm = ponr_sanitize(5, pv);
        PinsConf[pin_idx].ponr = pm;
        /* Режим энкодера распространяется на привязанные PWM-пины */
        for (int k = 0; k < NUMPINLINKS; k++) {
          if (PinsLinks[k].idin != (short)id) continue;
          int out = PinsLinks[k].idout;
          if (out >= 1 && out <= NUMPIN && PinsConf[out - 1].topin == 5)
            PinsConf[out - 1].ponr = pm;
        }
        mark_slice_dirty(&g_ver_select);
      }
    }
    char *info = json_get_str_allow_empty(body, "$.info");
    if (info) {
      strncpy(PinsConf[pin_idx].info, info, sizeof(PinsConf[pin_idx].info) - 1);
      PinsConf[pin_idx].info[sizeof(PinsConf[pin_idx].info) - 1] = '\0';
      mg_free(info);
    }
    PinsConf[pin_idx].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", PinsConf[pin_idx].onoff);
    PinsConf[pin_idx].zbee_bind_id = (uint16_t)mg_json_get_long(body, "$.zbee_bind", PinsConf[pin_idx].zbee_bind_id);
    printf("Type 2 (Edit): id=%d, pins=%s, topin=%d, ponr=%d, info=%s, "
           "onoff=%d\r\n",
           id, PinsInfo[pin_idx].pins, PinsConf[pin_idx].topin, PinsConf[pin_idx].ponr,
           PinsConf[pin_idx].info, PinsConf[pin_idx].onoff);
    usbnum = 1;
    xQueueSend(usbQueueHandle, &usbnum, 0);

  } else {
    char *pins = mg_json_get_str(body, "$.pins");
    if (pins) {
      strncpy(PinsInfo[pin_idx].pins, pins, sizeof(PinsInfo[pin_idx].pins) - 1);
      PinsInfo[pin_idx].pins[sizeof(PinsInfo[pin_idx].pins) - 1] = '\0';
      mg_free(pins);
    }

    PinsConf[pin_idx].encoderb = (uint8_t)mg_json_get_long(body, "$.encoderb", PinsConf[pin_idx].encoderb);

    /* Пустая строка тоже значима: Reset pin очищает Encoder B. */
    char *encdrbpin = json_get_str_allow_empty(body, "$.encdrbpin");
    if (encdrbpin) {
      strncpy(PinsConf[pin_idx].encbpin, encdrbpin, sizeof(PinsConf[pin_idx].encbpin) - 1);
      PinsConf[pin_idx].encbpin[sizeof(PinsConf[pin_idx].encbpin) - 1] = '\0';
      mg_free(encdrbpin);
    }

    int pa_ofs = mg_json_get(body, "$.pinact", NULL);
    if (pa_ofs >= 0) {
      struct mg_str pa = mg_str_n(json + pa_ofs, strlen(json) - (size_t)pa_ofs);
      size_t pos = 0;
      struct mg_str key, val;
      bool pa_any = false;
      while ((pos = mg_json_next(pa, pos, &key, &val)) > 0) {
        if (key.len > 0 && val.len > 0) {
          pa_any = true;
          // mg_json_next возвращает ключ с кавычками — убираем их
          const char *kbuf = key.buf;
          size_t klen_raw = key.len;
          if (klen_raw >= 2 && kbuf[0] == '"' && kbuf[klen_raw - 1] == '"') {
            kbuf++;
            klen_raw -= 2;
          }
          char keybuf[16];
          size_t klen = klen_raw < sizeof(keybuf) - 1 ? klen_raw : sizeof(keybuf) - 1;
          memcpy(keybuf, kbuf, klen);
          keybuf[klen] = '\0';
          int value = (int)mg_json_get_long(
              mg_str_n(val.buf, val.len), "$", 0);
          /* PWM переходит под рубильник энкодера: свой рубильник снимаем */
          if (value >= 1 && value <= NUMPIN && PinsConf[value - 1].topin == 5)
            PinsConf[value - 1].pwm_flags &= (uint8_t)~PWMF_SWITCH;

          bool found = false;
          for (int i = 0; i < NUMPINLINKS; i++) {
            if (PinsLinks[i].idin == id && PinsLinks[i].idout == value) {
              strncpy(PinsLinks[i].pins, keybuf, sizeof(PinsLinks[i].pins) - 1);
              PinsLinks[i].pins[sizeof(PinsLinks[i].pins) - 1] = '\0';
              /* У энкодера одна связь - условие можно менять при пересохранении
               * (только если ключ "cond" присутствует в запросе) */
              if (cond_val >= 0) PinsLinks[i].cond = (uint8_t)cond_val;
              found = true;
              printf("Updated PinsLinks: idin=%d, idout=%d, pins=%s\r\n",
                     PinsLinks[i].idin, PinsLinks[i].idout, PinsLinks[i].pins);
              break;
            }
          }
          if (!found) {
            int free_i = -1;
            for (int i = 0; i < NUMPINLINKS; i++) {
              if (PinsLinks[i].idin == 0 && PinsLinks[i].idout == 0) {
                free_i = i;
                break;
              }
            }
            if (free_i != -1) {
              PinsLinks[free_i].idin = (short)id;
              PinsLinks[free_i].idout = (short)value;
              strncpy(PinsLinks[free_i].pins, keybuf,
                      sizeof(PinsLinks[free_i].pins) - 1);
              PinsLinks[free_i].pins[sizeof(PinsLinks[free_i].pins) - 1] = '\0';
              PinsLinks[free_i].cond = (uint8_t)(cond_val >= 0 ? cond_val : 0);
              printf("Added PinsLinks: idin=%d, idout=%d, pins=%s\r\n",
                     PinsLinks[free_i].idin, PinsLinks[free_i].idout,
                     PinsLinks[free_i].pins);
            } else {
              g_pintopin_overflow = true;
              printf("No free space in PinsLinks!\r\n");
            }
          }
        }
      }
      if (!pa_any) {
        /* Пустой pinact означает, что связь снята (Reset pin в окне
         * Connection): удаляем все PinsLinks этого энкодера вместе с
         * условием. Иначе старая связь оставалась бы на устройстве. */
        for (int i = 0; i < NUMPINLINKS; i++) {
          if (PinsLinks[i].idin == (short)id) {
            memset(&PinsLinks[i], 0, sizeof(PinsLinks[i]));
          }
        }
      }
    }
    PinsConf[pin_idx].zbee_bind_id = (uint16_t)mg_json_get_long(body, "$.zbee_bind", PinsConf[pin_idx].zbee_bind_id);
    printf("Type 1 (Connection): id=%d, pins=%s, encoderB=%d, encdrBpin=%s, zbee_bind=%d\r\n",
           id, PinsInfo[pin_idx].pins, PinsConf[pin_idx].encoderb, PinsConf[pin_idx].encbpin,
           PinsConf[pin_idx].zbee_bind_id);
    usbnum = 1;
    xQueueSend(usbQueueHandle, &usbnum, 0);
    usbnum = 4;
    xQueueSend(usbQueueHandle, &usbnum, 0);
  }
  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}

/* /api/cron/get?from=0&limit=N
   from  - ID первой записи (по умолчанию 0).
   limit - максимум записей в ответе; 0 - только заголовок (ver, numline, total, lang)
           для опроса; по умолчанию NUMTASK.
   Размер ответа ограничен: как только в c->send накоплено TIMERS_GET_SOFT_BYTES,
   выдача обрывается, "next" - ID для продолжения или -1, если всё отдано.
   Пустые строки отдаются компактно: {"id":N}, клиент достраивает недостающие поля.
   Тело ответа целиком копится в c->send (рост буфера кратно MG_IO_SIZE с копированием),
   поэтому ограничение размера ответа напрямую ограничивает пик кучи. */
#define TIMERS_GET_SOFT_BYTES  3600

void handle_timers_get(struct mg_connection *c, struct mg_http_message *hm) {
  char buf[16];
  long from = 0, limit = NUMTASK;

  if (hm != NULL) {
    if (mg_http_get_var(&hm->query, "from", buf, sizeof(buf)) > 0)
      from = mg_json_get_long(mg_str(buf), "$", 0);
    if (mg_http_get_var(&hm->query, "limit", buf, sizeof(buf)) > 0)
      limit = mg_json_get_long(mg_str(buf), "$", NUMTASK);
  }
  if (from < 0) from = 0;
  if (limit < 0 || limit > NUMTASK) limit = NUMTASK;

  const unsigned long ver = (unsigned long)g_ver_timers;
  const size_t start_len = c->send.len;

  mg_printf(c,
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/json\r\n"
    "Transfer-Encoding: chunked\r\n"
    "Cache-Control: no-cache\r\n"
    "ETag: \"%lu\"\r\n"
    "\r\n",
    ver);

  mg_http_printf_chunk(c,
    "{\"lang\":\"%s\",\"numline\":%d,\"ver\":%lu,\"total\":%ld,\"from\":%ld,\"timers\":[",
    SetSettings.lang, SetSettings.numline, ver, (long)NUMTASK, from);

  long emitted = 0, next = -1;
  int first = 1;

  for (long i = from; i < NUMTASK; i++) {
    if (emitted >= limit) { next = i; break; }

    struct dbCron cron;
    taskENTER_CRITICAL();
    cron = dbCrontxt[i];
    taskEXIT_CRITICAL();

    if (cron.cron[0] == '\0' && cron.activ[0] == '\0' &&
        cron.info[0] == '\0' && cron.onoff == 0) {
      mg_http_printf_chunk(c, "%s{\"id\":%ld}", first ? "" : ",", i);
    } else {
      char esc_cron[72], esc_activ[512], esc_info[64];
      json_escape_str(esc_cron, cron.cron, sizeof(esc_cron));
      json_escape_str(esc_activ, cron.activ, sizeof(esc_activ));
      json_escape_str(esc_info, cron.info, sizeof(esc_info));
      mg_http_printf_chunk(c,
        "%s{\"id\":%ld,\"cron\":\"%s\",\"activ\":\"%s\","
        "\"info\":\"%s\",\"onoff\":%d}",
        first ? "" : ",", i, esc_cron, esc_activ, esc_info, cron.onoff);
    }
    first = 0;
    emitted++;

    if (i + 1 < NUMTASK && (c->send.len - start_len) >= TIMERS_GET_SOFT_BYTES) {
      next = i + 1;
      break;
    }
  }

  mg_http_printf_chunk(c, "],\"next\":%ld}", next);
  mg_http_write_chunk(c, "", 0);
}
void handle_timers_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    char response[256];
    /* Скрипт таймера (с условиями) не должен обрезаться */
    struct mg_str tbody = mg_str_n(hm->body.buf, hm->body.len);
    const char *const act_paths[] = {"$.activ"};
    const int act_limits[] = {255};
    if (reply_if_str_too_long(c, tbody, act_paths, act_limits, 1)) return;
    parse_timers_json(hm->body.buf, dbCrontxt, NUMTASK);
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu,\"ver\":%lu}",
        (unsigned long)hm->body.len, (unsigned long)g_ver_timers);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}

void parse_numline_json(char *json_string, struct dbSettings *SetSettings) {
  if (json_string == NULL || SetSettings == NULL) {
    fprintf(stderr, "Invalid input parameters\n");
    return;
  }
  struct mg_str body = mg_str_n(json_string, strlen(json_string));
  long numline = mg_json_get_long(body, "$.numline", -1);
  if (numline > 0 && numline <= NUMTASK) {
    SetSettings->numline = (uint8_t)numline;
    mark_slice_dirty(&g_ver_timers);
  } else if (numline == -1) {
    fprintf(stderr, "Missing or invalid 'numline' in JSON\n");
  }
  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
  usbnum = 2;
  xQueueSend(usbQueueHandle, &usbnum, 0);
}
void handle_numline_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    char response[256];
    parse_numline_json(hm->body.buf, &SetSettings);
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}
void gen_timer_json(const struct dbCron *dbCrontxt, int num_timers,
                    char *buffer, int buffer_size) {
  int offset = 0;
  int first_timer = 1; // Флаг для определения первого таймера
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "{\"lang\":\"%s\",\"numline\":%d,\"timers\":[",
                     SetSettings.lang, SetSettings.numline);
  for (int i = 0; i < num_timers && offset < buffer_size; i++) {
    if (!first_timer) { // Если это не первый элемент, добавляем запятую
      offset += snprintf(buffer + offset, buffer_size - offset, ",");
    } else {
      first_timer = 0; // Сбрасываем флаг после первого таймера
    }
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "{ \"id\": %d, \"cron\": \"%s\", \"activ\": \"%s\", "
                       "\"info\": \"%s\", \"onoff\": %d }",
                       i, dbCrontxt[i].cron, dbCrontxt[i].activ,
                       dbCrontxt[i].info, dbCrontxt[i].onoff);
  }
  if (offset < buffer_size) {
    offset += snprintf(buffer + offset, buffer_size - offset, "]}");
  }
  //    printf("Generated timer JSON:\n%s\n", buffer);
}
void parse_timers_json(char *json_string, struct dbCron *dbCrontxt, int count) {
  if (json_string == NULL || dbCrontxt == NULL || count <= 0) {
    fprintf(stderr, "Invalid input parameters\n");
    return;
  }
  struct mg_str body = mg_str_n(json_string, strlen(json_string));

  long id_val = mg_json_get_long(body, "$.id", -1);
  if (id_val < 0 || id_val >= NUMTASK) {
    fprintf(stderr, "Invalid or missing 'id' in JSON\n");
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int id = (int)id_val;

  char temp_cron[35];
  char temp_activ[255];
  char temp_info[30];
  uint8_t temp_onoff = 0;

  bool has_cron = false;
  bool has_activ = false;
  bool has_info = false;
  bool has_onoff = false;

  char *cron_str = mg_json_get_str(body, "$.cron");
  if (cron_str) {
    strncpy(temp_cron, cron_str, sizeof(temp_cron) - 1);
    temp_cron[sizeof(temp_cron) - 1] = '\0';
    has_cron = true;
    mg_free(cron_str);
  }
  char *activ_str = mg_json_get_str(body, "$.activ");
  if (activ_str) {
    strncpy(temp_activ, activ_str, sizeof(temp_activ) - 1);
    temp_activ[sizeof(temp_activ) - 1] = '\0';
    has_activ = true;
    mg_free(activ_str);
  }
  char *info_str = json_get_str_allow_empty(body, "$.info");
  if (info_str) {
    strncpy(temp_info, info_str, sizeof(temp_info) - 1);
    temp_info[sizeof(temp_info) - 1] = '\0';
    has_info = true;
    mg_free(info_str);
  }
  if (mg_json_get(body, "$.onoff", NULL) >= 0) {
    temp_onoff = (uint8_t)mg_json_get_long(body, "$.onoff", 0);
    has_onoff = true;
  }

  if (has_cron || has_activ || has_info || has_onoff) {
    taskENTER_CRITICAL();
    if (has_cron) {
      memcpy(dbCrontxt[id].cron, temp_cron, sizeof(dbCrontxt[id].cron));
    }
    if (has_activ) {
      memcpy(dbCrontxt[id].activ, temp_activ, sizeof(dbCrontxt[id].activ));
    }
    if (has_info) {
      memcpy(dbCrontxt[id].info, temp_info, sizeof(dbCrontxt[id].info));
    }
    if (has_onoff) {
      dbCrontxt[id].onoff = temp_onoff;
    }
    if (has_cron) {
      g_cron_dirty[id] = 1;
    }
    taskEXIT_CRITICAL();
    g_cron_gen++;
    mark_slice_dirty(&g_ver_timers);
  }

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
  usbnum = 3;
  xQueueSend(usbQueueHandle, &usbnum, 0);
}

/* ──── emit_escaped_blob: ключ + строка с JSON-экранированием ────
 * src_max — размер буфера источника: сканирование ограничено им, поэтому
 * битая (не завершённая нулём) строка не приведёт к чтению за пределами
 * буфера. */
static void emit_escaped_blob(struct mg_connection *c,
                              const char *name,
                              const char *src, size_t src_max,
                              char *out, int out_sz) {
  int pos;
  pos = snprintf(out, out_sz, "\"%s\":\"", name);
  mg_http_write_chunk(c, out, (size_t)pos);

  const char *nul = (const char *)memchr(src, '\0', src_max);
  const char *end = nul ? nul : src + src_max;
  pos = 0;
  while (src < end) {
    if (pos > out_sz - 8) {
      mg_http_write_chunk(c, out, (size_t)pos);
      pos = 0;
    }
    if (*src == '"') {
      out[pos++] = '\\'; out[pos++] = '"';
    } else if (*src == '\\') {
      out[pos++] = '\\'; out[pos++] = '\\';
    } else if (*src == '\n') {
      out[pos++] = '\\'; out[pos++] = 'n';
    } else if (*src == '\r') {
      out[pos++] = '\\'; out[pos++] = 'r';
    } else if (*src == '\t') {
      out[pos++] = '\\'; out[pos++] = 't';
    } else if ((unsigned char)*src < 0x20) {
      pos += snprintf(out + pos, out_sz - pos, "\\u%04x", (unsigned char)*src);
    } else {
      out[pos++] = *src;
    }
    src++;
  }
  if (pos)
    mg_http_write_chunk(c, out, (size_t)pos);

  mg_http_write_chunk(c, "\",", 2);
}

/* ──── блочные emit-функции для /api/mysett/get ──── */

static void emit_system_basic(struct mg_connection *c,
                              const struct dbSettings *s, char *buf) {
  emit_escaped_blob(c, "lang", s->lang, sizeof(s->lang), buf, 512);
  char s_ln[16]; fmt_float(s_ln, sizeof(s_ln), s->lon_de, 6);
  char s_lt[16]; fmt_float(s_lt, sizeof(s_lt), s->lat_de, 6);
  int len = snprintf(buf, 512, "\"lon_de\":%s,\"lat_de\":%s,", s_ln, s_lt);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "sunrise", s->sunrise, sizeof(s->sunrise), buf, 512);
  len = snprintf(buf, 512, "\"onsunrise\":%d,", s->onsunrise);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "sunset", s->sunset, sizeof(s->sunset), buf, 512);
  len = snprintf(buf, 512, "\"onsunset\":%d,", s->onsunset);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "dlength", s->dlength, sizeof(s->dlength), buf, 512);
}

static void emit_sunrise_pins(struct mg_connection *c,
                              const struct dbSettings *s, char *buf) {
  emit_escaped_blob(c, "sunrise_pins", s->srise_pins, sizeof(s->srise_pins), buf, 512);
}

static void emit_sunset_pins(struct mg_connection *c,
                             const struct dbSettings *s, char *buf) {
  emit_escaped_blob(c, "sunset_pins", s->sset_pins, sizeof(s->sset_pins), buf, 512);
}

static void emit_mqtt(struct mg_connection *c,
                      const struct dbSettings *s, char *buf) {
  int len = snprintf(buf, 512,
      "\"check_mqtt\":%d,\"mqtt_prt\":%d,",
      s->check_mqtt, s->mqtt_prt);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "mqtt_clt", s->mqtt_clt, sizeof(s->mqtt_clt), buf, 512);
  emit_escaped_blob(c, "mqtt_usr", s->mqtt_usr, sizeof(s->mqtt_usr), buf, 512);
  emit_escaped_blob(c, "mqtt_pswd", s->mqtt_pswd, sizeof(s->mqtt_pswd), buf, 512);
  emit_escaped_blob(c, "txmqttop", s->txmqttop, sizeof(s->txmqttop), buf, 512);
  emit_escaped_blob(c, "rxmqttop", s->rxmqttop, sizeof(s->rxmqttop), buf, 512);
  emit_escaped_blob(c, "rxzbtop", s->rxzbtop, sizeof(s->rxzbtop), buf, 512);
  emit_escaped_blob(c, "mqtt_hst", s->mqtt_hst, sizeof(s->mqtt_hst), buf, 512);
}

static void emit_mqtt_server(struct mg_connection *c,
                             const struct dbSettings *s, char *buf) {
  int len = snprintf(buf, 512,
      "\"check_mqtt_srv\":%d,\"mqtt_srv_prt\":%d,\"mqtt_srv_maxcli\":%d,",
      s->check_mqtt_srv, s->mqtt_srv_prt, s->mqtt_srv_maxcli);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "mqtt_srv_usr",  s->mqtt_srv_usr,  sizeof(s->mqtt_srv_usr), buf, 512);
  emit_escaped_blob(c, "mqtt_srv_pswd", s->mqtt_srv_pswd, sizeof(s->mqtt_srv_pswd), buf, 512);
  len = snprintf(buf, 512, "\"check_ha_disc\":%d,", s->check_ha_disc);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "ha_prefix",     s->ha_prefix,     sizeof(s->ha_prefix), buf, 512);
  len = snprintf(buf, 512,
      "\"zb_mode\":%d,\"crd_en\":%d,\"crd_type\":%d,\"crd_port\":%d,\"wd_en\":%d,\"ha_port\":%d,",
      s->zb_mode, s->crd_en, s->crd_type, s->crd_port, s->wd_en, s->ha_port);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "crd_host",    s->crd_host,    sizeof(s->crd_host), buf, 512);
  emit_escaped_blob(c, "crd_adapter", s->crd_adapter, sizeof(s->crd_adapter), buf, 512);
  emit_escaped_blob(c, "crd_serial",  s->crd_serial,  sizeof(s->crd_serial), buf, 512);
  emit_escaped_blob(c, "ha_host",     s->ha_host,     sizeof(s->ha_host), buf, 512);
}

__attribute__((section(".itcm"))) static void emit_ip(struct mg_connection *c,
                    const struct dbSettings *s, char *buf) {
  int len = snprintf(buf, 512,
      "\"check_ip\":%d,"
      "\"ip_addr\":\"%d.%d.%d.%d\","
      "\"sb_mask\":\"%d.%d.%d.%d\","
      "\"gateway\":\"%d.%d.%d.%d\",",
      s->check_ip,
      s->ip_addr0, s->ip_addr1, s->ip_addr2, s->ip_addr3,
      s->sb_mask0, s->sb_mask1, s->sb_mask2, s->sb_mask3,
      s->gateway0, s->gateway1, s->gateway2, s->gateway3);
  mg_http_write_chunk(c, buf, (size_t)len);
}

static void emit_admin(struct mg_connection *c,
                       const struct dbSettings *s, char *buf) {
  char s_tz[16]; fmt_float(s_tz, sizeof(s_tz), s->timezone, 0);
  int len = snprintf(buf, 512, "\"macaddr\":\"00-00-00-00-00-00\",");
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "adm_name", s->adm_name, sizeof(s->adm_name), buf, 512);
  emit_escaped_blob(c, "adm_pswd", s->adm_pswd, sizeof(s->adm_pswd), buf, 512);
  emit_escaped_blob(c, "token", s->token, sizeof(s->token), buf, 512);
  len = snprintf(buf, 512, "\"timezone\":%s,", s_tz);
  mg_http_write_chunk(c, buf, (size_t)len);
  emit_escaped_blob(c, "fullmoon", s->fullmoon, sizeof(s->fullmoon), buf, 512);
}

static void emit_offldt(struct mg_connection *c,
                        const struct dbSettings *s, char *buf) {
  int len = snprintf(buf, 512,
      "\"offldt\":\"d:%d.%d.%d t:%02d:%02d:%02d\",",
      s->mday, s->mon, s->year,
      s->hour, s->min, s->sec);
  mg_http_write_chunk(c, buf, (size_t)len);
}

static void emit_usehttps_logmask(struct mg_connection *c,
                                   const struct dbSettings *s, char *buf) {
  int len = snprintf(buf, 512,
      "\"usehttps\":%d,\"log_filter_mask\":%lu,",
      s->usehttps, (unsigned long)s->log_filter_mask);
  mg_http_write_chunk(c, buf, (size_t)len);
}

/* Библиотека условий (12 записей) для Encoder/Switch/PID */
static void emit_conds(struct mg_connection *c, const struct dbSettings *s,
                       char *buf) {
  int len = snprintf(buf, 512, "\"conds\":[");
  mg_http_write_chunk(c, buf, (size_t)len);
  for (int i = 0; i < NUMCOND; i++) {
    char esc_cond[128];
    json_escape_str(esc_cond, s->conds[i], sizeof(esc_cond));
    len = snprintf(buf, 512, "%s\"%s\"", i ? "," : "", esc_cond);
    mg_http_write_chunk(c, buf, (size_t)len);
  }
  len = snprintf(buf, 512, "],");
  mg_http_write_chunk(c, buf, (size_t)len);

  /* Сколько мест используют каждое условие: связи Encoder/Switch, слоты PID
   * И инлайн-ссылки "?C<n>" в строках действий (кнопки, cron, датчики,
   * Zigbee-пул, sunrise/sunset). Иначе перезапись общего условия неожиданно
   * меняет поведение "невидимых" мест. */
  int used[NUMCOND] = {0};
  if (PinsLinks) {
    for (int i = 0; i < NUMPINLINKS; i++) {
      uint8_t cd = PinsLinks[i].cond;
      if (cd >= 1 && cd <= NUMCOND) used[cd - 1]++;
    }
  }
  if (PidConf) {
    for (int i = 0; i < PID_MAX_SLOTS; i++) {
      uint8_t cd = PidConf[i].cond;
      if (cd >= 1 && cd <= NUMCOND) used[cd - 1]++;
    }
  }
  for (int i = 0; i < NUMPIN; i++) {
    cond_count_crefs(PinsConf[i].sclick, used);
    cond_count_crefs(PinsConf[i].dclick, used);
    cond_count_crefs(PinsConf[i].lpress, used);
  }
  for (int i = 0; i < NUMTASK; i++) {
    cond_count_crefs(dbCrontxt[i].activ, used);
  }
  for (int i = 0; i < MAX_DS18B20_P; i++) {
    for (int j = 0; j < ds18b20[i].numsens; j++) {
      cond_count_crefs(ds18b20[i].sensors[j].actup, used);
      cond_count_crefs(ds18b20[i].sensors[j].actlow, used);
    }
  }
  if (dht22) {
    for (int i = 0; i < MAX_DHT22_P; i++) {
      cond_count_crefs(dht22[i].actup, used);
      cond_count_crefs(dht22[i].actlow, used);
      cond_count_crefs(dht22[i].actuh, used);
      cond_count_crefs(dht22[i].actlh, used);
    }
  }
  for (int i = 0; i < NUMACTIONPOOL; i++) {
    cond_count_crefs(ZigbeeActionPoolArr[i].sclick, used);
    cond_count_crefs(ZigbeeActionPoolArr[i].dclick, used);
    cond_count_crefs(ZigbeeActionPoolArr[i].lpress, used);
  }
  cond_count_crefs(SetSettings.srise_pins, used);
  cond_count_crefs(SetSettings.sset_pins, used);
  /* Ссылки "?C<n>" из встроенного пула выражений (Switch/Encoder/PID) */
  for (int i = 1; i <= COND_POOL_TOTAL; i++) {
    const char *e = cond_text((uint8_t)i);
    if (e[0] != '\0') cond_count_crefs(e, used);
  }

  len = snprintf(buf, 512, "\"conds_used\":[");
  mg_http_write_chunk(c, buf, (size_t)len);
  for (int i = 0; i < NUMCOND; i++) {
    len = snprintf(buf, 512, "%s%d", i ? "," : "", used[i]);
    mg_http_write_chunk(c, buf, (size_t)len);
  }
  len = snprintf(buf, 512, "],");
  mg_http_write_chunk(c, buf, (size_t)len);
  /* Ёмкость и занятость встроенного пула: веб показывает подсказку при
   * переполнении, пользователь видит, куда делось свободное место. */
  len = snprintf(buf, 512, "\"cond_pool\":{\"used\":%d,\"total\":%d},",
                 cond_pool_used(), cond_pool_capacity());
  mg_http_write_chunk(c, buf, (size_t)len);
}

/* ──── Кэш файловых настроек для устранения starvation в mg_mgr_poll ──── */
char *s_cached_tls_ca   = NULL;
char *s_cached_domain   = NULL;
char *s_cached_tg_token = NULL;
static bool s_mysett_cache_valid     = false;
extern osMutexId_t s_mysett_mutexHandle;  /* создаётся в main() (CubeMX) */

static void zbee_probe_dtcm_init(void);
static void zbee_learn_dtcm_init(void);

void zagotovka_dtcm_init(void) {
    s_cached_tls_ca   = (char *)dtcm_cache_tls_ca;
    s_cached_domain   = (char *)dtcm_cache_domain;
    s_cached_tg_token = (char *)dtcm_cache_tg_token;

    /* ow_conf + writebuf + s_zbee_probe_pool + obs_copy → DTCM (pool — NOLOAD) */
    ow_conf  = dtcm_malloc(sizeof(onewire_config_t) * (MAX_DS18B20_P + MAX_DHT22_P));
    writebuf = dtcm_malloc(sizeof(HTTPSsettings));
    zbee_probe_dtcm_init();
    zbee_learn_dtcm_init();
    if (!ow_conf || !writebuf) {
        printf("[DTCM] FATAL: zagotovka BSS→DTCM allocation failed! used=%u free=%u\r\n",
               (unsigned)dtcm_alloc_get_used(), (unsigned)dtcm_alloc_get_free());
        while (1) { __asm volatile("bkpt #0"); }  /* Останавливаем систему! */
    }
    memset(ow_conf, 0, sizeof(onewire_config_t) * (MAX_DS18B20_P + MAX_DHT22_P));
    /* writebuf и obs_copy всегда полностью перезаписываются memcpy перед чтением — memset не нужен */
}

void mysett_cache_reload(void) {
    if (s_mysett_mutexHandle)
        osMutexAcquire(s_mysett_mutexHandle, osWaitForever);
    /* Геттеры возвращают false, если валидной записи во Flash нет, и тогда
     * НЕ трогают буфер. Буферы лежат в NOLOAD-части DTCM-пула, поэтому после
     * неудачного геттера там может остаться мусор — очищаем принудительно,
     * иначе в /api/mysett/get уйдут сырые байты и JSON сломается. */
    if (!https_get_tls_cert(s_tls_cert, DTCM_BUF_TLS_CERT))
        s_tls_cert[0] = '\0';
    if (!https_get_tls_key(s_tls_key, DTCM_BUF_TLS_KEY))
        s_tls_key[0] = '\0';
    if (!https_get_tls_ca(s_cached_tls_ca, DTCM_BUF_CACHE_TLS_CA))
        s_cached_tls_ca[0] = '\0';
    if (!https_get_domain(s_cached_domain, DTCM_BUF_CACHE_DOMAIN))
        s_cached_domain[0] = '\0';
    if (!https_get_telegram_token(s_cached_tg_token, DTCM_BUF_CACHE_TG_TOKEN))
        s_cached_tg_token[0] = '\0';
    s_mysett_cache_valid = true;
    if (s_mysett_mutexHandle)
        osMutexRelease(s_mysett_mutexHandle);
}

/* ──── stream_mysett_json: потоковая отправка без f_read и taskYIELD ──── */
static void stream_mysett_json(struct mg_connection *c,
                               const struct dbSettings *s, uint32_t ver) {
  char buf[512];

  if (s_mysett_mutexHandle)
    osMutexAcquire(s_mysett_mutexHandle, osWaitForever);

  if (!s_mysett_cache_valid) {
    if (s_mysett_mutexHandle)
      osMutexRelease(s_mysett_mutexHandle);
    mg_http_write_chunk(c, "{\"error\":\"cache not ready\"}", 27);
    mg_http_write_chunk(c, "", 0);
    return;
  }

  {
    int vlen = snprintf(buf, sizeof(buf), "{\"ver\":%lu,", (unsigned long)ver);
    mg_http_write_chunk(c, buf, (size_t)vlen);
  }

  emit_system_basic(c, s, buf);
  emit_sunrise_pins(c, s, buf);
  emit_sunset_pins(c, s, buf);
  emit_mqtt(c, s, buf);
  emit_mqtt_server(c, s, buf);
  emit_ip(c, s, buf);
  emit_admin(c, s, buf);
  emit_offldt(c, s, buf);
  emit_usehttps_logmask(c, s, buf);
  emit_conds(c, s, buf);

  if (s_cached_tg_token[0] != '\0') {
    const char str[] = "\"telegram_token\":\"[TELEGRAM TOKEN CONFIGURED]\",";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  } else {
    const char str[] = "\"telegram_token\":\"\",";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  }

  if (s_tls_cert[0] != '\0')
    emit_escaped_blob(c, "tls_cert", s_tls_cert, DTCM_BUF_TLS_CERT,
                      buf, sizeof(buf));
  else {
    const char str[] = "\"tls_cert\":\"\",";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  }

  if (s_cached_tls_ca[0] != '\0') {
    const char str[] = "\"tls_ca\":\"[CA CERTIFICATE CONFIGURED]\",";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  } else {
    const char str[] = "\"tls_ca\":\"\",";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  }

  /* domain печатается с JSON-экранированием: сырые управляющие байты
   * (мусор из незаписанной Flash-записи) ломали JSON.parse на клиенте */
  emit_escaped_blob(c, "domain", s_cached_domain, DTCM_BUF_CACHE_DOMAIN,
                    buf, sizeof(buf));

  if (s_tls_key[0] != '\0') {
    const char str[] = "\"tls_key\":\"[PRIVATE KEY CONFIGURED]\"";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  } else {
    const char str[] = "\"tls_key\":\"\"";
    mg_http_write_chunk(c, str, sizeof(str) - 1);
  }

  mg_http_write_chunk(c, "}", 1);
  mg_http_write_chunk(c, "", 0);

  if (s_mysett_mutexHandle)
    osMutexRelease(s_mysett_mutexHandle);
}

/* ──── handle_mysett_get: HTTP GET /api/mysett/get ──── */
void handle_mysett_get(struct mg_connection *c) {
  /* Кэш ещё не готов (идёт перезагрузка после Save): ответ без ETag, иначе
   * клиент запомнит бы ETag ошибки и дальше получал бы 304 вместо данных. */
  if (!s_mysett_cache_valid) {
    mg_http_reply(c, 503, s_json_header, "{\"error\":\"cache not ready\"}");
    return;
  }

  /* Версия берётся до копирования настроек: если данные изменятся во время
   * сборки, клиент получит старый ETag и перезапросит (безопасная сторона). */
  uint32_t ver = g_ver_settings;

  struct dbSettings s;
  taskENTER_CRITICAL();
  s = SetSettings;
  taskEXIT_CRITICAL();

  mg_printf(c, "HTTP/1.1 200 OK\r\n"
          "Content-Type: application/json\r\n"
          "Transfer-Encoding: chunked\r\n"
          "Cache-Control: no-cache\r\n"
          "ETag: \"%lu\"\r\n"
          "\r\n", (unsigned long)ver);
  stream_mysett_json(c, &s, ver);
}

void handle_mysett_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len > 0) {
    /* Строки не должны обрезаться; условия дополнительно проверяем синтаксисом */
    struct mg_str tbody = mg_str_n(hm->body.buf, hm->body.len);
    {
      const char *const set_paths[] = {"$.sunrise_pins", "$.sunset_pins"};
      const int set_limits[] = {250, 250};
      if (reply_if_str_too_long(c, tbody, set_paths, set_limits, 2)) return;
    }
    for (int ci = 0; ci < NUMCOND; ci++) {
      char path[24];
      snprintf(path, sizeof(path), "$.conds[%d]", ci);
      char *v = mg_json_get_str(tbody, path);
      if (!v) continue;
      int len = (int)strlen(v);
      if (len >= (int)sizeof(SetSettings.conds[ci])) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "{\"status\":false,\"message\":\"conds[%d] too long: %d chars, "
                 "max %d\"}", ci, len, (int)sizeof(SetSettings.conds[ci]) - 1);
        mg_free(v);
        mg_http_reply(c, 400, s_json_header, "%s", msg);
        if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
        return;
      }
      if (len > 0 && !cond_valid(v)) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "{\"status\":false,\"message\":\"conds[%d]: invalid condition "
                 "syntax (refused)\"}", ci);
        mg_free(v);
        mg_http_reply(c, 400, s_json_header, "%s", msg);
        printf("[set] REJECT conds[%d]: invalid syntax\r\n", ci);
        if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
        return;
      }
      mg_free(v);
    }

    parse_mysett_json(hm->body.buf, &SetSettings);
    s_mysett_cache_valid = false;
    mysett_cache_reload();
    mark_slice_dirty(&g_ver_pid);
    mark_slice_dirty(&g_ver_settings);
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);

    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}

void mqtt_publish_logfilter_status(void) {
  /* Вызывается после любой смены маски логов (HTTP и MQTT): версия настроек растёт */
  mark_slice_dirty(&g_ver_settings);
  if (s_conn == NULL && !SetSettings.check_mqtt_srv) return;
  uint32_t mask = logger_get_mask();
  char payload[512];
  snprintf(payload, sizeof(payload),
           "{\n"
           "  \"status\": true,\n"
           "  \"mask\": %lu,\n"
           "  \"categories\": {\n"
           "    \"SYSTEM\": %s,\n"
           "    \"MQTT\": %s,\n"
           "    \"NET\": %s,\n"
           "    \"GSM\": %s,\n"
           "    \"SCHEDULER\": %s,\n"
           "    \"SENSORS\": %s,\n"
           "    \"PID\": %s,\n"
           "    \"SETTINGS\": %s,\n"
           "    \"ETH\": %s,\n"
           "    \"PHY\": %s\n"
           "  }\n"
           "}\n",
           (unsigned long)mask,
           (mask & LOG_MASK_SYSTEM) ? "true" : "false",
           (mask & LOG_MASK_MQTT) ? "true" : "false",
           (mask & LOG_MASK_NET) ? "true" : "false",
           (mask & LOG_MASK_GSM) ? "true" : "false",
           (mask & LOG_MASK_SCHEDULER) ? "true" : "false",
           (mask & LOG_MASK_SENSORS) ? "true" : "false",
           (mask & LOG_MASK_PID) ? "true" : "false",
           (mask & LOG_MASK_SETTINGS) ? "true" : "false",
           (mask & LOG_MASK_ETH) ? "true" : "false",
           (mask & LOG_MASK_PHY) ? "true" : "false");
  send_mqtt_message(s_conn, "/log/filter/status", payload);
}

void handle_logfilter(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (mg_strcasecmp(hm->method, mg_str("POST")) == 0) {
    if (hm->body.len > 0) {
      struct mg_str body = mg_str_n(hm->body.buf, hm->body.len);
      uint32_t current_mask = logger_get_mask();
      if (mg_json_get(body, "$.mask", NULL) >= 0) {
        current_mask = (uint32_t)mg_json_get_long(body, "$.mask", current_mask);
      } else if (mg_json_get(body, "$.categories", NULL) >= 0) {
        const char* cat_keys[] = {"SYSTEM", "MQTT", "NET", "GSM", "SCHEDULER", "SENSORS", "PID", "SETTINGS", "ETH", "PHY"};
        LogCategory_t cat_vals[] = {LOG_CAT_SYSTEM, LOG_CAT_MQTT, LOG_CAT_NET, LOG_CAT_GSM, LOG_CAT_SCHEDULER, LOG_CAT_SENSORS, LOG_CAT_PID, LOG_CAT_SETTINGS, LOG_CAT_ETH, LOG_CAT_PHY};
        for (int i = 0; i < 10; i++) {
          char path[64];
          snprintf(path, sizeof(path), "$.categories.%s", cat_keys[i]);
          bool cat_val = false;
          if (mg_json_get_bool(body, path, &cat_val)) {
            if (cat_val) {
              current_mask |= (1u << cat_vals[i]);
            } else {
              current_mask &= ~(1u << cat_vals[i]);
            }
          }
        }
      }
      logger_set_mask(current_mask);
      SetSettingsConfig();
      mqtt_publish_logfilter_status();
    }
  }

  // Возвращаем текущую маску
  uint32_t mask = logger_get_mask();
  mg_http_reply(c, 200, extra_headers,
                "{\n"
                "  \"status\": true,\n"
                "  \"mask\": %lu,\n"
                "  \"categories\": {\n"
                "    \"SYSTEM\": %s,\n"
                "    \"MQTT\": %s,\n"
                "    \"NET\": %s,\n"
                "    \"GSM\": %s,\n"
                "    \"SCHEDULER\": %s,\n"
                "    \"SENSORS\": %s,\n"
                "    \"PID\": %s,\n"
                "    \"SETTINGS\": %s,\n"
                "    \"ETH\": %s,\n"
                "    \"PHY\": %s\n"
                "  }\n"
                "}\n",
                (unsigned long)mask,
                (mask & LOG_MASK_SYSTEM) ? "true" : "false",
                (mask & LOG_MASK_MQTT) ? "true" : "false",
                (mask & LOG_MASK_NET) ? "true" : "false",
                (mask & LOG_MASK_GSM) ? "true" : "false",
                (mask & LOG_MASK_SCHEDULER) ? "true" : "false",
                (mask & LOG_MASK_SENSORS) ? "true" : "false",
                (mask & LOG_MASK_PID) ? "true" : "false",
                (mask & LOG_MASK_SETTINGS) ? "true" : "false",
                (mask & LOG_MASK_ETH) ? "true" : "false",
                (mask & LOG_MASK_PHY) ? "true" : "false");
}

/*
    Проверяет входные параметры на корректность.
    Добавляет открывающую и закрывающую кавычки.
    Экранирует специальные символы (\n, \r, \t, ", \).
    Следит за тем, чтобы выходной буфер не переполнился.
    Возвращает true, если экранирование прошло успешно, и false в случае
   ошибки.
 */
bool json_encode_string(const char *input, char *output, size_t output_size) {
  if (input == NULL || output == NULL ||
      output_size < 3) { // Минимум 3 байта для пустой строки: `""\0`
    return false;
  }

  size_t out_pos = 0;
  size_t len = strlen(input);

  // Добавляем открывающую кавычку
  if (out_pos < output_size - 1) {
    output[out_pos++] = '"';
  } else {
    return false;
  }

  // Обрабатываем каждый символ входной строки
  for (size_t i = 0; i < len; i++) {
    if (out_pos >=
        output_size - 2) { // Оставляем место для закрывающей кавычки и \0
      return false;
    }

    switch (input[i]) {
    case '\n':
      if (out_pos + 2 < output_size) {
        output[out_pos++] = '\\';
        output[out_pos++] = 'n';
      } else {
        return false;
      }
      break;
    case '\r':
      if (out_pos + 2 < output_size) {
        output[out_pos++] = '\\';
        output[out_pos++] = 'r';
      } else {
        return false;
      }
      break;
    case '\t':
      if (out_pos + 2 < output_size) {
        output[out_pos++] = '\\';
        output[out_pos++] = 't';
      } else {
        return false;
      }
      break;
    case '"':
      if (out_pos + 2 < output_size) {
        output[out_pos++] = '\\';
        output[out_pos++] = '"';
      } else {
        return false;
      }
      break;
    case '\\':
      if (out_pos + 2 < output_size) {
        output[out_pos++] = '\\';
        output[out_pos++] = '\\';
      } else {
        return false;
      }
      break;
    default:
      output[out_pos++] = input[i];
      break;
    }
  }

  // Добавляем закрывающую кавычку
  if (out_pos < output_size - 1) {
    output[out_pos++] = '"';
  } else {
    return false;
  }

  // Завершаем строку нулем
  output[out_pos] = '\0';
  return true;
}
// TODO
void gen_mysett_json(const struct dbSettings *settings, char *buffer,
                     int buffer_size) {
  int offset = 0;
  char buffer_temp[1024]; // Буфер для временного хранения

  // Start JSON object
  offset += snprintf(buffer + offset, buffer_size - offset, "{\n");
  // Основные настройки
  offset += snprintf(buffer + offset, buffer_size - offset,
                     " \"lang\": \"%s\",\n", settings->lang);
  { char s[16]; fmt_float(s, sizeof(s), settings->lon_de, 6);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"lon_de\": %s,\n", s); }
  { char s[16]; fmt_float(s, sizeof(s), settings->lat_de, 6);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"lat_de\": %s,\n", s); }
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"sunrise\": \"%s\",\n", settings->sunrise);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"onsunrise\": %d,\n", settings->onsunrise);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"sunset\": \"%s\",\n", settings->sunset);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"onsunset\": %d,\n", settings->onsunset);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"dlength\": \"%s\",\n", settings->dlength);

  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"sunrise_pins\":\"%s\",\n", settings->srise_pins);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"sunset_pins\":\"%s\",\n", settings->sset_pins);

  /* Библиотека условий (условия для связей и PID) */
  offset += snprintf(buffer + offset, buffer_size - offset, "\"conds\":[");
  for (int ci = 0; ci < NUMCOND; ci++) {
    char esc_cond[128];
    json_escape_str(esc_cond, settings->conds[ci], sizeof(esc_cond));
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "%s\"%s\"", ci ? "," : "", esc_cond);
  }
  offset += snprintf(buffer + offset, buffer_size - offset, "],\n");

  // MQTT настройки
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"check_mqtt\": %d,\n", settings->check_mqtt);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"mqtt_prt\": %d,\n", settings->mqtt_prt);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"mqtt_clt\": \"%s\",\n", settings->mqtt_clt);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"mqtt_usr\": \"%s\",\n", settings->mqtt_usr);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"mqtt_pswd\": \"%s\",\n", settings->mqtt_pswd);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"txmqttop\": \"%s\",\n", settings->txmqttop);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"rxmqttop\": \"%s\",\n", settings->rxmqttop);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"rxzbtop\": \"%s\",\n", settings->rxzbtop);
  offset +=
      snprintf(buffer + offset, buffer_size - offset,
               "\"mqtt_hst\": \"%s\",\n", settings->mqtt_hst);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"check_ha_disc\": %d,\n", settings->check_ha_disc);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"ha_prefix\": \"%s\",\n", settings->ha_prefix);

  // IP настройки
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"check_ip\": %d,\n", settings->check_ip);
  offset +=
      snprintf(buffer + offset, buffer_size - offset,
               "\"ip_addr\": \"%d.%d.%d.%d\",\n", settings->ip_addr0,
               settings->ip_addr1, settings->ip_addr2, settings->ip_addr3);
  offset +=
      snprintf(buffer + offset, buffer_size - offset,
               "\"sb_mask\": \"%d.%d.%d.%d\",\n", settings->sb_mask0,
               settings->sb_mask1, settings->sb_mask2, settings->sb_mask3);
  offset +=
      snprintf(buffer + offset, buffer_size - offset,
               "\"gateway\": \"%d.%d.%d.%d\",\n", settings->gateway0,
               settings->gateway1, settings->gateway2, settings->gateway3);

  // Остальные настройки
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"macaddr\": \"00-00-00-00-00-00\",\n");
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"adm_name\": \"%s\",\n", settings->adm_name);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"adm_pswd\": \"%s\",\n", settings->adm_pswd);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"token\": \"%s\",\n", settings->token);
  { char s[16]; fmt_float(s, sizeof(s), settings->timezone, 0);
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"timezone\": %s,\n", s); }
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"fullmoon\": \"%s\",\n", settings->fullmoon);

  // Offline date & time
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"offldt\": \"d:%d.%d.%d t:%02d:%02d:%02d\",\n",
                     settings->mday, settings->mon, settings->year,
                     settings->hour, settings->min, settings->sec);

  // HTTPS настройки
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"usehttps\": %d,\n", settings->usehttps);

  // Маска логов
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "\"log_filter_mask\": %lu,\n", (unsigned long)settings->log_filter_mask);

  // Telegram token - показываем заглушку или пустую строку
  https_get_telegram_token(buffer_temp, sizeof(buffer_temp));
  if (buffer_temp[0] != '\0') {
    offset +=
        snprintf(buffer + offset, buffer_size - offset,
                 "\"telegram_token\": \"[TELEGRAM TOKEN CONFIGURED]\",\n");
  } else {
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "\"telegram_token\": \"\",\n");
  }

  // TLS CA - показываем заглушку или пустую строку
  https_get_tls_ca(buffer_temp, sizeof(buffer_temp));
  if (buffer_temp[0] != '\0') {
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "\"tls_ca\": \"[CA CERTIFICATE CONFIGURED]\",\n");
  } else {
    offset +=
        snprintf(buffer + offset, buffer_size - offset, "\"tls_ca\": \"\",\n");
  }

  // TLS Key - показываем заглушку или пустую строку
  https_get_tls_key(buffer_temp, sizeof(buffer_temp));
  if (buffer_temp[0] != '\0') {
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "\"tls_key\": \"[PRIVATE KEY CONFIGURED]\",\n");
  } else {
    offset +=
        snprintf(buffer + offset, buffer_size - offset, "\"tls_key\": \"\",\n");
  }

  // Если TLS Cert не пустой, экранирует переносы строк (\n), кавычки (") и
  // обратные слеши (\) прямо в исходном буфере buffer_temp TLS Cert -
  // передаем в одну строку с экранированием
  https_get_tls_cert(buffer_temp, sizeof(buffer_temp));
  //    printf("+++buffer_temp:%s\r\n", buffer_temp); // Для отладки
  if (buffer_temp[0] != '\0') {
    offset +=
        snprintf(buffer + offset, buffer_size - offset, "\"tls_cert\": \"");

    char *src = buffer_temp;
    while (
        *src &&
        offset <
            buffer_size -
                2) { // -2 для запаса на закрывающую кавычку и нуль-терминатор
      if (*src == '\n') {
        offset += snprintf(buffer + offset, buffer_size - offset, "\\n");
      } else if (*src == '\r') {
        // Пропускаем символы возврата каретки
      } else if (*src == '"') {
        offset += snprintf(buffer + offset, buffer_size - offset, "\\\"");
      } else if (*src == '\\') {
        offset += snprintf(buffer + offset, buffer_size - offset, "\\\\");
      } else {
        buffer[offset++] = *src;
      }
      src++;
    }

    offset += snprintf(buffer + offset, buffer_size - offset, "\",\n");
  } else {
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "\"tls_cert\": \"\",\n");
  }

  // Domain - оставляем как есть или пустую строку
  https_get_domain(buffer_temp, sizeof(buffer_temp));
  if (buffer_temp[0] != '\0') {
    offset += snprintf(buffer + offset, buffer_size - offset,
                       "\"domain\": \"%s\"\n", buffer_temp);
  } else {
    offset +=
        snprintf(buffer + offset, buffer_size - offset, "\"domain\": \"\"\n");
  }

  // Закрываем JSON-объект
  offset += snprintf(buffer + offset, buffer_size - offset, "}");

  // Убедимся, что строка завершена нулем
  if (offset >= buffer_size) {
    buffer[buffer_size - 1] = '\0'; // Обрезаем, если буфер переполнен
  } else {
    buffer[offset] = '\0';
  }
  //    printf("Generated settings JSON:\n%s\n", buffer);
}

/******************** Zerg section ****************************/
#define SETTINGS_VERSION_COUNT 46 // Максимальное количество копий в области настроек (128 КБ)
#define SETTINGS_SIZE sizeof(HTTPSsettings)
#define SETTINGS_ALIGNED_SIZE                                                  \
  ((SETTINGS_SIZE + 3) / 4 * 4) // Размер с выравниванием до 4 байт
#define GET_SETTINGS_ADDR(index)                                               \
  (SETTINGS_AREA_ADDR + (index) * SETTINGS_ALIGNED_SIZE)

#define SETTINGS_MAGIC_VALUE                                                   \
  0xA5B6C7D8 // Магическое значение для проверки валидности
/* Область настроек: 0x081E0000..0x081FFFFF (128 КБ) = сектор 23 Bank 2.
 * Single Bank не поддерживается: загрузчик останавливается при nDBANK=1. */
#define SETTINGS_AREA_ADDR 0x081E0000
#define SETTINGS_AREA_SIZE (128 * 1024)       // Размер области 128 КБ

// Статический указатель на область флеш-памяти с настройками
static const HTTPSsettings *const flash_settings
    __attribute__((section(".zagotovka_section"))) =
        (HTTPSsettings *)SETTINGS_AREA_ADDR;
static const HTTPSsettings *const flash_settings_backup
    __attribute__((section(".zagotovka_section"))) =
        (HTTPSsettings *)(SETTINGS_AREA_ADDR + BACKUP_OFFSET);

// Проверка, что размер структуры не превышает половину сектора (для двух
// копий)
STATIC_ASSERT(sizeof(HTTPSsettings) * 2 <= SETTINGS_AREA_SIZE,
              structure_size_exceeds_flash_sector);

/*
 * Область настроек 0x081E0000 .. 0x081FFFFF (128 КБ) = сектор 23 Bank 2.
 * Сектор 22 (0x081C0000..0x081DFFFF) — это хвост образа Bank B,
 * стирать его нельзя.
 * Все SETTINGS_VERSION_COUNT слотов обязаны помещаться в 128 КБ.
 */
STATIC_ASSERT((SETTINGS_VERSION_COUNT * ((sizeof(HTTPSsettings) + 3) / 4 * 4)) <=
                  SETTINGS_AREA_SIZE,
              settings_slots_exceed_area);

/* Режим банков Flash: бит nDBANK регистра OPTCR (0 = Dual Bank). */
static bool settings_flash_is_dual_bank(void) {
  return (FLASH->OPTCR & FLASH_OPTCR_nDBANK) == 0;
}

/* Проверка, что вся область слотов настроек стёрта (все слова 0xFFFFFFFF). */
static bool settings_area_is_erased(void) {
  const volatile uint32_t *p = (const volatile uint32_t *)SETTINGS_AREA_ADDR;
  const size_t words = (SETTINGS_VERSION_COUNT * SETTINGS_ALIGNED_SIZE) / 4;
  for (size_t i = 0; i < words; i++) {
    if (p[i] != 0xFFFFFFFFu) {
      return false;
    }
  }
  return true;
}
extern CRC_HandleTypeDef hcrc;
/* Защита настроек: мьютекс записи, флаг стирания и маленькая RAM-копия
 * только OTA-полей (около 56 байт вместо копии всей структуры). */
typedef struct {
  uint8_t  ota_state;
  uint8_t  ota_active_bank;
  uint8_t  ota_pending;
  uint8_t  ota_boot_retries;
  uint8_t  ota_prev_active_bank;
  char     ota_bank_a_version[16];
  char     ota_bank_b_version[16];
  uint32_t ota_bank_a_size;
  uint32_t ota_bank_a_crc;
  uint32_t ota_bank_b_size;
  uint32_t ota_bank_b_crc;
} OtaFieldsCache;

static SemaphoreHandle_t s_settings_mutex = NULL;
static OtaFieldsCache s_ota_cache;
static volatile bool s_ota_cache_ok = false;
static volatile bool s_settings_erasing = false;

static void ota_cache_store(const HTTPSsettings *s)
{
  s_ota_cache.ota_state            = s->ota_state;
  s_ota_cache.ota_active_bank      = s->ota_active_bank;
  s_ota_cache.ota_pending          = s->ota_pending;
  s_ota_cache.ota_boot_retries     = s->ota_boot_retries;
  s_ota_cache.ota_prev_active_bank = s->ota_prev_active_bank;
  memcpy(s_ota_cache.ota_bank_a_version, s->ota_bank_a_version,
         sizeof(s_ota_cache.ota_bank_a_version));
  memcpy(s_ota_cache.ota_bank_b_version, s->ota_bank_b_version,
         sizeof(s_ota_cache.ota_bank_b_version));
  s_ota_cache.ota_bank_a_size = s->ota_bank_a_size;
  s_ota_cache.ota_bank_a_crc  = s->ota_bank_a_crc;
  s_ota_cache.ota_bank_b_size = s->ota_bank_b_size;
  s_ota_cache.ota_bank_b_crc  = s->ota_bank_b_crc;
  s_ota_cache_ok = true;
}

static void ota_cache_restore(HTTPSsettings *s)
{
  s->ota_state            = s_ota_cache.ota_state;
  s->ota_active_bank      = s_ota_cache.ota_active_bank;
  s->ota_pending          = s_ota_cache.ota_pending;
  s->ota_boot_retries     = s_ota_cache.ota_boot_retries;
  s->ota_prev_active_bank = s_ota_cache.ota_prev_active_bank;
  memcpy(s->ota_bank_a_version, s_ota_cache.ota_bank_a_version,
         sizeof(s->ota_bank_a_version));
  memcpy(s->ota_bank_b_version, s_ota_cache.ota_bank_b_version,
         sizeof(s->ota_bank_b_version));
  s->ota_bank_a_size = s_ota_cache.ota_bank_a_size;
  s->ota_bank_a_crc  = s_ota_cache.ota_bank_a_crc;
  s->ota_bank_b_size = s_ota_cache.ota_bank_b_size;
  s->ota_bank_b_crc  = s_ota_cache.ota_bank_b_crc;
}

static void settings_lock(void)
{
  if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
  if (s_settings_mutex == NULL) {
    vTaskSuspendAll();
    if (s_settings_mutex == NULL) s_settings_mutex = xSemaphoreCreateMutex();
    (void)xTaskResumeAll();
  }
  if (s_settings_mutex != NULL) xSemaphoreTake(s_settings_mutex, portMAX_DELAY);
}

static void settings_unlock(void)
{
  if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
  if (s_settings_mutex != NULL) xSemaphoreGive(s_settings_mutex);
}
/* writebuf перенесён наверх файла (DTCM-указатель, zagotovka_dtcm_init) */

// Функция для вычисления CRC всей структуры, кроме поля crc
uint32_t calculate_crc(const HTTPSsettings *settings) {
  uint32_t temp_word_buffer __attribute__((
      aligned(4))); // Выровненный буфер для одного слова на стеке
  uint32_t result;
  const uint8_t *data_ptr; // Указатель для перебора байт

  // --- CRC для поля magic ---
  memcpy(&temp_word_buffer, &settings->magic, sizeof(uint32_t));
  result = HAL_CRC_Calculate(&hcrc, &temp_word_buffer, 1); // Начинаем расчет
  // --- CRC для остальной части структуры ---
  const size_t remaining_size =
      sizeof(HTTPSsettings) - offsetof(HTTPSsettings, domain);
  const size_t words = remaining_size / 4; // Количество *полных* 32-битных слов
  // Проверяем, кратен ли размер 4 байтам (в вашем случае кратен, т.к. 2728 -
  // 8 = 2720)
  if (remaining_size % 4 != 0) {
    // Ошибка: Размер оставшейся части не кратен 4.
    // Это не должно произойти с вашей структурой благодаря padding.
    // Если бы было возможно, здесь потребовалась бы специальная обработка
    // последних 1-3 байт.
    return 0; // Или другое значение ошибки
  }
  // Указатель на начало данных для CRC (поле domain)
  data_ptr = (const uint8_t *)&settings->domain;
  for (size_t i = 0; i < words; ++i) {
    // Копируем следующие 4 байта из структуры в выровненный буфер
    // memcpy безопасно копирует из возможно невыровненного источника
    // (data_ptr)
    memcpy(&temp_word_buffer, data_ptr, sizeof(uint32_t));
    // Добавляем CRC этого слова
    result = HAL_CRC_Accumulate(&hcrc, &temp_word_buffer, 1);
    // Сдвигаем указатель на следующие 4 байта
    data_ptr += sizeof(uint32_t);
  }
  return result;
}

// Функция записи данных во Flash, добавлено проверка выравнивания адреса.
static bool write_flash_data(uint32_t address, const uint8_t *data,
                             size_t size) {
  HAL_StatusTypeDef status;

  if ((address % 4) != 0) {
    printf("Error: Address 0x%08lx is not aligned to 4 bytes\n", address);
    return false;
  }

  size_t full_words = size / 4;
  size_t tail_bytes = size % 4;

  uint32_t *source = (uint32_t *)data;
  uint32_t *destination = (uint32_t *)address;
  for (size_t i = 0; i < full_words; i++) {
    status = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, (uint32_t)destination,
                               *source);
    if (status != HAL_OK) {
      printf("Error: HAL_FLASH_Program failed at address 0x%08lx, status %d\n",
             (uint32_t)destination, status);
      printf("Flash error flags: 0x%08lx\n", HAL_FLASH_GetError());
      return false;
    }
    source++;
    destination++;
  }

  if (tail_bytes != 0) {
    // Размер не кратен 4 (не должно случаться для HTTPSsettings — за этим
    // следит STATIC_ASSERT в zagotovka.h, — но это подстраховка на будущее
    // для других вызовов write_flash_data()). Раньше в этом случае функция
    // просто отказывала (return false), что для write_settings_to_flash()
    // означало, что initialize_https_settings() возвращала false, а это
    // роняло всё устройство через Error_Handler() в StartWebServerTask.
    // Вместо этого дописываем последний неполный "хвост", дополняя его
    // нулевыми байтами до целого 32-битного слова.
    printf("Warning: size %u not aligned to 4 bytes, zero-padding last word\n",
           (unsigned) size);
    uint32_t tail_word = 0;
    memcpy(&tail_word, (const uint8_t *)source, tail_bytes);

    status = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, (uint32_t)destination,
                               tail_word);
    if (status != HAL_OK) {
      printf("Error: HAL_FLASH_Program failed at address 0x%08lx, status %d\n",
             (uint32_t)destination, status);
      printf("Flash error flags: 0x%08lx\n", HAL_FLASH_GetError());
      return false;
    }
  }

  return true;
}
/* Все строковые поля записи должны быть завершены нулём: геттеры копируют
 * их strncpy'ем и полагаются на '\0'. Незавершённое поле означает мусор
 * (стерто/чужая версия структуры/битая запись) — такая запись невалидна. */
static bool settings_strings_terminated(const HTTPSsettings *s) {
  return memchr(s->domain, '\0', sizeof(s->domain)) != NULL &&
         memchr(s->tls_key, '\0', sizeof(s->tls_key)) != NULL &&
         memchr(s->tls_cert, '\0', sizeof(s->tls_cert)) != NULL &&
         memchr(s->tls_ca, '\0', sizeof(s->tls_ca)) != NULL &&
         memchr(s->telegram_token, '\0', sizeof(s->telegram_token)) != NULL &&
         memchr(s->ota_bank_a_version, '\0',
                sizeof(s->ota_bank_a_version)) != NULL &&
         memchr(s->ota_bank_b_version, '\0',
                sizeof(s->ota_bank_b_version)) != NULL;
}

// Функция получения указателя на действительные настройки
const HTTPSsettings* get_valid_settings(void) {
	/* Область настроек стирается другой задачей: подождать (до 4 с), а не
	 * читать стёртую flash и получать NULL. Из ISR и при остановленном
	 * планировщике не ждём. */
	if (s_settings_erasing && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING
			&& __get_IPSR() == 0U) {
		for (int w = 0; w < 400 && s_settings_erasing; w++) {
			vTaskDelay(pdMS_TO_TICKS(10));
		}
	}
	const HTTPSsettings *valid_settings = NULL;
	uint8_t max_version = 0;
	bool found_valid = false;

	// Сканируем все возможные позиции структуры в секторе
	for (int i = 0; i < SETTINGS_VERSION_COUNT; i++) {
		const HTTPSsettings *current = (HTTPSsettings*) GET_SETTINGS_ADDR(i);

		// Проверяем валидность текущих настроек
		if (current->magic == SETTINGS_MAGIC_VALUE) {
			uint32_t calculated_crc = calculate_crc(current);
			if (calculated_crc == current->crc
					&& settings_strings_terminated(current)) {
				// Проверяем версию (с учетом цикличности)
				if (!found_valid
						|| ((uint8_t) (current->version - max_version)) < 128) {
					valid_settings = current;
					max_version = current->version;
					found_valid = true;
					// printf("Found valid settings version: %u at
					//index: %d\r\n", current->version, i);
				}
			}
		}
	}
	if (valid_settings) {
		//printf("Using settings version: %u\r\n", valid_settings->version);
	} else {
		printf("No valid settings found\r\n");
	}
	return valid_settings;
}

// Функция записи настроек во флеш
static bool write_settings_to_flash_locked(const HTTPSsettings *settings) {
  // Находим текущие валидные настройки для определения версии
  const HTTPSsettings *current = get_valid_settings();
  uint8_t new_version = current ? ((current->version + 1) & 0xFF) : 0;

  // Находим позицию текущих настроек и следующую позицию
  int current_index = -1;
  if (current) {
    current_index = ((uint32_t)current - SETTINGS_AREA_ADDR) /
                    SETTINGS_ALIGNED_SIZE;
  }

  int next_index = (current_index + 1) % SETTINGS_VERSION_COUNT;
  uint32_t next_addr = GET_SETTINGS_ADDR(next_index);

  // Проверяем, нужно ли стирать сектор (начало нового цикла)
  bool need_erase = (next_index == 0) || (next_index < current_index);

  // Копируем настройки во временный буфер и обновляем версию
  HTTPSsettings temp_settings;
  memcpy(&temp_settings, settings, sizeof(HTTPSsettings));
  temp_settings.version = new_version;
  temp_settings.magic = SETTINGS_MAGIC_VALUE;
  temp_settings.crc = calculate_crc(&temp_settings);

  // Разблокируем Flash
  HAL_StatusTypeDef status = HAL_FLASH_Unlock();
  if (status != HAL_OK) {
    return false;
  }

  // Если нужно, стираем область настроек (начало нового цикла)
  if (need_erase) {
	    s_settings_erasing = true;
    FLASH_EraseInitTypeDef EraseInitStruct = {0};
    EraseInitStruct.TypeErase = FLASH_TYPEERASE_SECTORS;
    EraseInitStruct.VoltageRange = FLASH_VOLTAGE_RANGE_3;
    if (settings_flash_is_dual_bank()) {
      // Dual Bank: сектор 23 Bank 2 (0x081E0000, 128 КБ)
      EraseInitStruct.Sector = FLASH_SECTOR_23;
      EraseInitStruct.NbSectors = 1;
    } else {
      // Single Bank: сектор 11 (0x081C0000, 256 КБ) — область настроек
      // лежит внутри него. Загрузчик в этом режиме не запускает приложение.
      EraseInitStruct.Sector = FLASH_SECTOR_11;
      EraseInitStruct.NbSectors = 1;
    }

    uint32_t SectorError = 0;
    status = HAL_FLASHEx_Erase(&EraseInitStruct, &SectorError);
    if (status != HAL_OK) {
      HAL_FLASH_Lock();
      printf("Settings: flash erase FAILED (status %d)\r\n", (int)status);
      return false;
    }

    // Проверяем, что область действительно стёрта: запись поверх нестёртых
    // данных даёт слот с верным magic и битым CRC.
    if (!settings_area_is_erased()) {
      HAL_FLASH_Lock();
      printf("Settings: area NOT erased after erase, abort\r\n");
      return false;
    }

    // После стирания следующий адрес всегда в начале области
    next_addr = SETTINGS_AREA_ADDR;
  }

  // Записываем новую копию настроек
  bool write_result = write_flash_data(
      next_addr, (const uint8_t *)&temp_settings, sizeof(HTTPSsettings));

  // Блокируем Flash
  HAL_FLASH_Lock();

  // Проверяем запись: содержимое слота должно совпасть с записанным
  if (write_result &&
      memcmp((const void *)next_addr, &temp_settings, sizeof(HTTPSsettings)) != 0) {
    printf("Settings: verify after write FAILED\r\n");
    write_result = false;
  }

  if (write_result) {
    ota_cache_store(&temp_settings);
  }
  return write_result;
}
static bool write_settings_to_flash(const HTTPSsettings *settings) {
  settings_lock();
  bool ok = write_settings_to_flash_locked(settings);
  s_settings_erasing = false;
  settings_unlock();
  return ok;
}
// Функция обновления настроек с записью во флеш
bool update_and_write_settings(HTTPSsettings *settings) {
  // Обновляем магическое значение
  settings->magic = SETTINGS_MAGIC_VALUE;

  // Вычисляем и устанавливаем CRC
  settings->crc = calculate_crc(settings);

  // printf("Updating settings, magic: 0x%08lu, crc: 0x%08lu\n",
  // settings->magic, settings->crc);

  // Записываем настройки во флеш
  return write_settings_to_flash(settings);
}

// Функция для проверки, является ли значение шаблонным
bool is_template_value(const char *value) {
  return (strcmp(value, "[CA CERTIFICATE CONFIGURED]") == 0 ||
          strcmp(value, "[PRIVATE KEY CONFIGURED]") == 0 ||
          strcmp(value, "[TELEGRAM TOKEN CONFIGURED]") == 0);
}
// Функция для проверки Public Key TLS_CERT, является ли значение форматом
// C/C++ константы.
bool is_c_like_format(const char *value) {
  // Проверяем, содержит ли значение переносы строк и экранированные символы
  return (strstr(value, "\\n") != NULL && strstr(value, "\"") != NULL);
}

/* Допустимые символы: латиница, цифры, '.', '-', '_' (и '/', ':' для пути). Пусто допустимо. */
static bool settings_valid_token(const char *s, size_t maxlen, bool path) {
  size_t n = 0;
  if (s == NULL) return false;
  for (; s[n] != '\0'; n++) {
    char ch = s[n];
    bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
              (ch >= 'A' && ch <= 'Z') || ch == '.' || ch == '-' || ch == '_' ||
              (path && (ch == '/' || ch == ':'));
    if (!ok) return false;
    if (n + 1 >= maxlen) return false;
  }
  return true;
}

void parse_mysett_json(char *json_string, struct dbSettings *settings) {
  struct mg_str body = mg_str_n(json_string, strlen(json_string));

  { char *_v = mg_json_get_str(body, "$.sunrise");
    if (_v) { strncpy(settings->sunrise, _v, sizeof(settings->sunrise) - 1);
    settings->sunrise[sizeof(settings->sunrise) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.sunset");
    if (_v) { strncpy(settings->sunset, _v, sizeof(settings->sunset) - 1);
    settings->sunset[sizeof(settings->sunset) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.dlength");
    if (_v) { strncpy(settings->dlength, _v, sizeof(settings->dlength) - 1);
    settings->dlength[sizeof(settings->dlength) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.adm_name");
    if (_v) { strncpy(settings->adm_name, _v, sizeof(settings->adm_name) - 1);
    settings->adm_name[sizeof(settings->adm_name) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.adm_pswd");
    if (_v) { strncpy(settings->adm_pswd, _v, sizeof(settings->adm_pswd) - 1);
    settings->adm_pswd[sizeof(settings->adm_pswd) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.lang");
    if (_v) { strncpy(settings->lang, _v, sizeof(settings->lang) - 1);
    settings->lang[sizeof(settings->lang) - 1] = '\0'; mg_free(_v);
    mark_slice_dirty(&g_ver_timers); } }

  settings->timezone = mg_json_get_long(body, "$.timezone", (long)settings->timezone);
  { double d; if (mg_json_get_num(body, "$.lon_de", &d)) settings->lon_de = d; }
  { double d; if (mg_json_get_num(body, "$.lat_de", &d)) settings->lat_de = d; }
  settings->onsunrise = (short)mg_json_get_long(body, "$.onsunrise", settings->onsunrise);
  settings->onsunset = (short)mg_json_get_long(body, "$.onsunset", settings->onsunset);

  { char *_v = mg_json_get_str(body, "$.sunrise_pins");
    if (_v) { strncpy(settings->srise_pins, _v, sizeof(settings->srise_pins) - 1);
    settings->srise_pins[sizeof(settings->srise_pins) - 1] = '\0'; mg_free(_v); } }

  { char *_v = mg_json_get_str(body, "$.sunset_pins");
    if (_v) { strncpy(settings->sset_pins, _v, sizeof(settings->sset_pins) - 1);
    settings->sset_pins[sizeof(settings->sset_pins) - 1] = '\0'; mg_free(_v); } }

  /* Библиотека условий: conds[0..NUMCOND-1]; пустые строки допустимы */
  for (int ci = 0; ci < NUMCOND; ci++) {
    char path[24];
    snprintf(path, sizeof(path), "$.conds[%d]", ci);
    char *_v = json_get_str_allow_empty(body, path);
    if (_v) {
      strncpy(settings->conds[ci], _v, sizeof(settings->conds[ci]) - 1);
      settings->conds[ci][sizeof(settings->conds[ci]) - 1] = '\0';
      mg_free(_v);
    }
  }

  settings->check_ip = (short)mg_json_get_long(body, "$.check_ip", settings->check_ip);
  settings->check_mqtt = (short)mg_json_get_long(body, "$.check_mqtt", settings->check_mqtt);

  { char *_v = mg_json_get_str(body, "$.token");
    if (_v) { strncpy(settings->token, _v, sizeof(settings->token) - 1);
    settings->token[sizeof(settings->token) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.mqtt_hst");
    if (_v) { strncpy(settings->mqtt_hst, _v, sizeof(settings->mqtt_hst) - 1);
    settings->mqtt_hst[sizeof(settings->mqtt_hst) - 1] = '\0'; mg_free(_v); } }

  settings->mqtt_prt = mg_json_get_long(body, "$.mqtt_prt", settings->mqtt_prt);

  /* --- Настройки MQTT Server --- */
  settings->check_mqtt_srv = (short)mg_json_get_long(body, "$.check_mqtt_srv", settings->check_mqtt_srv);
  {
    long v = mg_json_get_long(body, "$.mqtt_srv_prt", settings->mqtt_srv_prt);
    /* Порт не должен конфликтовать с веб-интерфейсом и должен быть валидным */
    if (v < 1 || v > 65535 || v == (long)atoi(HTTP_PORT) || v == (long)atoi(HTTPS_PORT)) {
      v = MQTT_SRV_PRT;
    }
    settings->mqtt_srv_prt = (int)v;
  }
  {
    long v = mg_json_get_long(body, "$.mqtt_srv_maxcli", settings->mqtt_srv_maxcli);
    if (v < 1) v = 1;
    if (v > MQTT_SRV_MAX_CLIENTS_HARDCAP) v = MQTT_SRV_MAX_CLIENTS_HARDCAP; // защита от дурака
    settings->mqtt_srv_maxcli = (uint8_t)v;
  }
  /* User/Password брокера могут быть пустыми (работа без авторизации) —
   * парсим через json_get_str_allow_empty, иначе "" молча игнорируется
   * и после Save возвращается старое значение */
  { char *_v = json_get_str_allow_empty(body, "$.mqtt_srv_usr");
    if (_v) { strncpy(settings->mqtt_srv_usr, _v, sizeof(settings->mqtt_srv_usr) - 1);
    settings->mqtt_srv_usr[sizeof(settings->mqtt_srv_usr) - 1] = '\0'; mg_free(_v); } }
  { char *_v = json_get_str_allow_empty(body, "$.mqtt_srv_pswd");
    if (_v) { strncpy(settings->mqtt_srv_pswd, _v, sizeof(settings->mqtt_srv_pswd) - 1);
    settings->mqtt_srv_pswd[sizeof(settings->mqtt_srv_pswd) - 1] = '\0'; mg_free(_v); } }
  settings->check_ha_disc = (short)mg_json_get_long(body, "$.check_ha_disc", settings->check_ha_disc);
  { char *_v = json_get_str_allow_empty(body, "$.ha_prefix");
    if (_v) { strncpy(settings->ha_prefix, _v, sizeof(settings->ha_prefix) - 1);
    settings->ha_prefix[sizeof(settings->ha_prefix) - 1] = '\0'; mg_free(_v); } }
  /* Zigbee: режим, координатор, Home Assistant. Невалидные значения молча
   * игнорируются (остаётся старое), мусор не попадает в settings.ini. */
  settings->zb_mode  = (short)mg_json_get_long(body, "$.zb_mode",  settings->zb_mode);
  settings->crd_en   = (short)mg_json_get_long(body, "$.crd_en",   settings->crd_en);
  settings->crd_type = (short)mg_json_get_long(body, "$.crd_type", settings->crd_type);
  settings->wd_en    = (short)mg_json_get_long(body, "$.wd_en",    settings->wd_en);
  if (settings->zb_mode < 0 || settings->zb_mode > 1) settings->zb_mode = 0;
  if (settings->crd_type < 0 || settings->crd_type > 3) settings->crd_type = 0;
  if (settings->crd_en != 0) settings->crd_en = 1;
  if (settings->wd_en != 0) settings->wd_en = 1;
  {
    long v = mg_json_get_long(body, "$.crd_port", settings->crd_port);
    settings->crd_port = (v >= 0 && v <= 65535) ? (int) v : 0;
  }
  {
    long v = mg_json_get_long(body, "$.ha_port", settings->ha_port);
    settings->ha_port = (v >= 0 && v <= 65535) ? (int) v : 0;
  }
  { char *_v = json_get_str_allow_empty(body, "$.crd_host");
    if (_v != NULL) {
      if (settings_valid_token(_v, sizeof(settings->crd_host), false)) {
        strncpy(settings->crd_host, _v, sizeof(settings->crd_host) - 1);
        settings->crd_host[sizeof(settings->crd_host) - 1] = '\0';
      } else {
        printf("[settings] WARN: crd_host rejected: '%s'\r\n", _v);
      }
      mg_free(_v);
    } }
  { char *_v = json_get_str_allow_empty(body, "$.ha_host");
    if (_v != NULL) {
      if (settings_valid_token(_v, sizeof(settings->ha_host), false)) {
        strncpy(settings->ha_host, _v, sizeof(settings->ha_host) - 1);
        settings->ha_host[sizeof(settings->ha_host) - 1] = '\0';
      } else {
        printf("[settings] WARN: ha_host rejected: '%s'\r\n", _v);
      }
      mg_free(_v);
    } }
  { char *_v = json_get_str_allow_empty(body, "$.crd_adapter");
    if (_v != NULL) {
      if (settings_valid_token(_v, sizeof(settings->crd_adapter), false)) {
        strncpy(settings->crd_adapter, _v, sizeof(settings->crd_adapter) - 1);
        settings->crd_adapter[sizeof(settings->crd_adapter) - 1] = '\0';
      }
      mg_free(_v);
    } }
  { char *_v = json_get_str_allow_empty(body, "$.crd_serial");
    if (_v != NULL) {
      if (settings_valid_token(_v, sizeof(settings->crd_serial), true)) {
        strncpy(settings->crd_serial, _v, sizeof(settings->crd_serial) - 1);
        settings->crd_serial[sizeof(settings->crd_serial) - 1] = '\0';
      }
      mg_free(_v);
    } }

  { char *_v = mg_json_get_str(body, "$.mqtt_clt");
    if (_v) { strncpy(settings->mqtt_clt, _v, sizeof(settings->mqtt_clt) - 1);
    settings->mqtt_clt[sizeof(settings->mqtt_clt) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.mqtt_usr");
    if (_v) { strncpy(settings->mqtt_usr, _v, sizeof(settings->mqtt_usr) - 1);
    settings->mqtt_usr[sizeof(settings->mqtt_usr) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.mqtt_pswd");
    if (_v) { strncpy(settings->mqtt_pswd, _v, sizeof(settings->mqtt_pswd) - 1);
    settings->mqtt_pswd[sizeof(settings->mqtt_pswd) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.txmqttop");
    if (_v) { strncpy(settings->txmqttop, _v, sizeof(settings->txmqttop) - 1);
    settings->txmqttop[sizeof(settings->txmqttop) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.rxmqttop");
    if (_v) { strncpy(settings->rxmqttop, _v, sizeof(settings->rxmqttop) - 1);
    settings->rxmqttop[sizeof(settings->rxmqttop) - 1] = '\0'; mg_free(_v); } }
  { char *_v = mg_json_get_str(body, "$.rxzbtop");
    if (_v) { strncpy(settings->rxzbtop, _v, sizeof(settings->rxzbtop) - 1);
    settings->rxzbtop[sizeof(settings->rxzbtop) - 1] = '\0'; mg_free(_v); } }

  { char *_v = mg_json_get_str(body, "$.offdate");
    if (_v) { int day=0,month=0,year=0; sscanf(_v, "%d.%d.%d", &day, &month, &year);
    if (day>=1&&day<=31) settings->mday=(uint8_t)day;
    if (month>=1&&month<=12) settings->mon=(uint8_t)month;
    if (year>=24&&year<=99) settings->year=(uint8_t)year;
    mg_free(_v); } }

  { char *_v = mg_json_get_str(body, "$.offtime");
    if (_v) { int hour=0,min=0,sec=0; sscanf(_v, "%d:%d:%d", &hour, &min, &sec);
    if (hour>=0&&hour<=23) settings->hour=(uint8_t)hour;
    if (min>=0&&min<=59) settings->min=(uint8_t)min;
    if (sec>=0&&sec<=59) settings->sec=(uint8_t)sec;
    mg_free(_v); } }

  settings->usehttps = (short)mg_json_get_long(body, "$.usehttps", settings->usehttps);

  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    reset_to_defaults();
    current = get_valid_settings();
    if (current == NULL) {
      fprintf(stderr, "Error: Failed to create default settings\n");
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return;
    }
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  char *decoded_buffer = (char *)dtcm_decoded;
  bool settings_changed = false;

  char *tls_ca_val = mg_json_get_str(body, "$.tls_ca");
  if (tls_ca_val) {
    if (!is_template_value(tls_ca_val)) {
      memset(decoded_buffer, 0, DTCM_BUF_DECODED);
      if (!json_decode_string(tls_ca_val, decoded_buffer, DTCM_BUF_DECODED)) {
        fprintf(stderr, "Error: Failed to decode tls_ca\n");
      } else {
        if (strcmp(new_settings->tls_ca, decoded_buffer) != 0) {
          strncpy(new_settings->tls_ca, decoded_buffer, sizeof(new_settings->tls_ca) - 1);
          new_settings->tls_ca[sizeof(new_settings->tls_ca) - 1] = '\0';
          settings_changed = true;
          printf("tls_ca updated with new data.\n");
        } else { printf("tls_ca not changed (same as current).\n"); }
      }
    } else { printf("tls_ca not changed (template value).\n"); }
    mg_free(tls_ca_val);
  }

  char *tls_key_val = mg_json_get_str(body, "$.tls_key");
  if (tls_key_val) {
    if (!is_template_value(tls_key_val)) {
      memset(decoded_buffer, 0, DTCM_BUF_DECODED);
      if (!json_decode_string(tls_key_val, decoded_buffer, DTCM_BUF_DECODED)) {
        fprintf(stderr, "Error: Failed to decode tls_key\n");
      } else {
        if (strcmp(new_settings->tls_key, decoded_buffer) != 0) {
          strncpy(new_settings->tls_key, decoded_buffer, sizeof(new_settings->tls_key) - 1);
          new_settings->tls_key[sizeof(new_settings->tls_key) - 1] = '\0';
          settings_changed = true;
          printf("tls_key updated with new data.\n");
        } else { printf("tls_key not changed (same as current).\n"); }
      }
    } else { printf("tls_key not changed (template value).\n"); }
    mg_free(tls_key_val);
  }

  char *tls_cert_val = mg_json_get_str(body, "$.tls_cert");
  if (tls_cert_val) {
    if (strlen(tls_cert_val) == 0) {
      if (strlen(new_settings->tls_cert) != 0) {
        new_settings->tls_cert[0] = '\0';
        settings_changed = true;
        printf("tls_cert updated to empty string.\n");
      } else { printf("tls_cert not changed (already empty).\n"); }
    }
    if (!is_template_value(tls_cert_val) && is_c_like_format(tls_cert_val)) {
      memset(decoded_buffer, 0, DTCM_BUF_DECODED);
      if (!json_decode_string(tls_cert_val, decoded_buffer, DTCM_BUF_DECODED)) {
        fprintf(stderr, "Error: Failed to decode tls_cert\n");
      } else {
        if (strcmp(new_settings->tls_cert, decoded_buffer) != 0) {
          strncpy(new_settings->tls_cert, decoded_buffer, sizeof(new_settings->tls_cert) - 1);
          new_settings->tls_cert[sizeof(new_settings->tls_cert) - 1] = '\0';
          settings_changed = true;
          printf("tls_cert updated with new data.\n");
        } else { printf("tls_cert not changed (same as current).\n"); }
      }
    } else { printf("tls_cert not changed (template value or not in C format).\n"); }
    mg_free(tls_cert_val);
  }

  char *tg_token_val = mg_json_get_str(body, "$.telegram_token");
  if (tg_token_val) {
    if (!is_template_value(tg_token_val)) {
      memset(decoded_buffer, 0, DTCM_BUF_DECODED);
      if (!json_decode_string(tg_token_val, decoded_buffer, DTCM_BUF_DECODED)) {
        fprintf(stderr, "Error: Failed to decode telegram_token\n");
      } else {
        if (strcmp(new_settings->telegram_token, decoded_buffer) != 0) {
          strncpy(new_settings->telegram_token, decoded_buffer, sizeof(new_settings->telegram_token) - 1);
          new_settings->telegram_token[sizeof(new_settings->telegram_token) - 1] = '\0';
          settings_changed = true;
          printf("telegram_token updated with new data.\n");
        } else { printf("telegram_token not changed (same as current).\n"); }
      }
    } else { printf("telegram_token not changed (template value).\n"); }
    mg_free(tg_token_val);
  }

  char *domain_val = mg_json_get_str(body, "$.domain");
  if (domain_val) {
    if (strcmp(new_settings->domain, domain_val) != 0) {
      strncpy(new_settings->domain, domain_val, sizeof(new_settings->domain) - 1);
      new_settings->domain[sizeof(new_settings->domain) - 1] = '\0';
      settings_changed = true;
      printf("domain updated with new data.\n");
    } else { printf("domain not changed (same as current).\n"); }
    mg_free(domain_val);
  }

  new_settings->port = (uint16_t)mg_json_get_long(body, "$.port", new_settings->port);
  new_settings->timeout = (uint32_t)mg_json_get_long(body, "$.timeout", new_settings->timeout);
  new_settings->retry_cnt = (uint8_t)mg_json_get_long(body, "$.retry_cnt", new_settings->retry_cnt);
  new_settings->connection_mode = (uint8_t)mg_json_get_long(body, "$.connection_mode", new_settings->connection_mode);

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);

  if (settings_changed) {
    if (update_and_write_settings(new_settings)) {
      printf("HTTPS settings successfully updated\n");
    } else {
      fprintf(stderr, "Error: Failed to write settings to flash\n");
    }
  } else {
    printf("No changes in HTTPS settings\n");
  }

  usbnum = 2;
  xQueueSend(usbQueueHandle, &usbnum, 0);
}
/****************** End Zerg section **************************/

void handle_connection_del(struct mg_connection *c, struct mg_http_message *hm,
                           struct dbPinToPin PinsLinks[NUMPINLINKS]) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";

  if (hm->body.len == 0) {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
    return;
  }

  struct mg_str body = mg_str_n(hm->body.buf, hm->body.len);
  long id_val = mg_json_get_long(body, "$.id", -1);
  char *pin_str = mg_json_get_str(body, "$.pin");
  long idout_val = mg_json_get_long(body, "$.idout", -1);

  if (id_val < 0 || !pin_str) {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Invalid JSON format\"}");
    if (pin_str) mg_free(pin_str);
    if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  int id = (int)id_val;
  char *bracket_pos = strchr(pin_str, '(');
  if (bracket_pos != NULL) {
    *bracket_pos = '\0';
  }

  if (id < 0 || id > ZBEE_ID_MAX) {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Invalid ID\"}");
    mg_free(pin_str);
    if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  int found = 0;
  /* pinact removed —节约 BSS */

  for (int i = 0; i < NUMPINLINKS; i++) {
    bool match = (PinsLinks[i].idin == id);
    if (match && idout_val >= 0) {
      match = (PinsLinks[i].idout == (short)idout_val);
    }
    if (match && PinsLinks[i].idin != 0) {
      PinsLinks[i].idin = 0;
      PinsLinks[i].idout = 0;
      strcpy(PinsLinks[i].pins, "");
      found = 2;
      uint8_t usbnum = 4;
      xQueueSend(usbQueueHandle, &usbnum, 0);
      break;
    }
  }

  if (found == 2) {
    printf("We deleted a pin with ID = %s from pinact[%d] and updated PinsLinks!\r\n", pin_str, id);
    uint8_t usbnum = 1;
    xQueueSend(usbQueueHandle, &usbnum, 0);
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers,
                  "{\"status\":true,\"message\":\"Pin and connection deleted successfully\"}");
  } else if (found == 1) {
    uint8_t usbnum = 1;
    xQueueSend(usbQueueHandle, &usbnum, 0);
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers,
                  "{\"status\":true,\"message\":\"Pin deleted successfully, but not found in PinsLinks\"}");
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 404, extra_headers,
                  "{\"status\":false,\"message\":\"Pin not found\"}");
  }

  mg_free(pin_str);
  if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
}

/* Статусные версии отправки команд Zigbee определены ниже (около
 * SendZigbeeCommand); здесь — ранние объявления для cmd_zigbee_exec(). */
static int zbee_send_cmd_status(const char *zbee_ieee, uint8_t endpoint,
                                uint16_t cluster, uint8_t attribute,
                                const char *json_cmd);
static int zbee_send_ep_status(const char *zbee_ieee, uint8_t endpoint,
                               uint16_t dp, const char *val);

/* ── Единая точка выбора способа управления слотом ─────────────────────────
 * Возвращает номер свойства (DP, кластер 0xEF00) для функции flag слота
 * (ZBEE_CL_ONOFF / ZBEE_CL_DIMMER / ZBEE_CL_COLOR) либо 0 = стандартная
 * ZCL-команда (кластеры 6 / 8 / 768).
 * 1) явно заданное ep_onoff / ep_brightness / ep_color (старый формат);
 * 2) слот-свойство (multi-EP): при обучении слот создаётся с ep = DP и ролью
 *    MFR, а ep_* остаются нулями. Такой слот управляется ИМЕННО своим DP.
 *    Раньше это условие нигде не проверялось, и команда уходила как
 *    {"brightness":N}, которого у вентиляторного/нестандартного диммера нет.
 * Работает одинаково для Zigbee2MQTT и для шлюза SLZB: от производителя
 * устройства не зависит. */
static uint16_t zbee_slot_dp(const ZigbeeVirtualPin *z, uint8_t flag) {
  uint16_t dp = 0;
  if (flag == ZBEE_CL_ONOFF)       dp = z->ep_onoff;
  else if (flag == ZBEE_CL_DIMMER) dp = z->ep_brightness;
  else if (flag == ZBEE_CL_COLOR)  dp = z->ep_color;
  if (dp > 0) return dp;
  if (z->zbee_role == ZBEE_ROLE_MFR && z->ep > 0 && (z->cluster_flags & flag)) {
    return z->ep;
  }
  return 0;
}


/* ── Единая шкала яркости слота ─────────────────────────────────────────
 * Диапазон - данные слота (Learning Mode или ручная калибровка), а не
 * константа под конкретное устройство. Не задан - стандарт ZCL Level
 * Control 1..254. Остальной код НЕ считает проценты сам, а вызывает
 * только эти функции: запись, пульт и обработчики отчётов не расходятся.
 * Округление до ближайшего в обе стороны даёт точный круговой путь
 * % -> raw -> % для любого диапазона шире 100 шагов. */
int zbee_dimmer_range(const ZigbeeVirtualPin *z, int *lo, int *hi) {
  int l = z->dimmer_min, h = z->dimmer_max;
  if (h > l) { *lo = l; *hi = h; return 1; }
  *lo = 1; *hi = 254;
  return 0;
}

int zbee_dimmer_pct_to_raw(const ZigbeeVirtualPin *z, int pct) {
  int lo, hi;
  zbee_dimmer_range(z, &lo, &hi);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return lo + (int)((((int64_t)(hi - lo) * pct) + 50) / 100);
}

int zbee_dimmer_raw_to_pct(const ZigbeeVirtualPin *z, int raw) {
  int lo, hi;
  zbee_dimmer_range(z, &lo, &hi);
  if (raw <= lo) return 0;
  if (raw >= hi) return 100;
  int span = hi - lo;
  return (int)((((int64_t)(raw - lo) * 100) + span / 2) / span);
}

/* ═══════════════════ Пульт управления (/api/remote/cmd) ═══════════════════
 * Общие функции команд пульта. Используются и здесь (api_handler), и
 * обработчиком /api/remote/cmd в net.c — логика не дублируется. Возвращают
 * HTTP-статус: 200 — выполнено, 400 — неверный id/значение, 403 — пин или
 * устройство выключено, 409 — конфликт (идёт автотюн PID), 429 — throttle
 * Zigbee, 503 — очередь команд Zigbee заполнена. */

/* Отложенное сохранение на USB (единственный static пульта, 4 байта RAM):
 * серия нажатий не должна забивать очередь usbQueue (16 элементов) и дёргать
 * флешку на каждую команду. */
#define REMOTE_SAVE_INTERVAL_MS 10000U
static uint32_t s_remote_save_tick;

static void remote_defer_save(uint8_t usbnum) {
  uint32_t now = HAL_GetTick();
  if (s_remote_save_tick != 0U &&
      (uint32_t)(now - s_remote_save_tick) < REMOTE_SAVE_INTERVAL_MS) {
    return;
  }
  s_remote_save_tick = now;
  if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);
}

/* Текущее состояние выхода для карточки пульта: 1/0, -1 — id не найден. */
int remote_out_state(int id) {
  if (IsZigbeePin(id)) {
    return ZigbeeConf[ZbeeIdx(id)].state ? 1 : 0;
  }
  if (IsPinId(id)) {
    int idx = PinIdxFromId(id);
    if (PinsConf[idx].topin == 5) return PinsConf[idx].dvalue > 0 ? 1 : 0;
    return PinsConf[idx].state ? 1 : 0;
  }
  return -1;
}

/* Переключатель (topin == 3). value: 0/1, 2 — toggle. */
int cmd_switch_exec(int id, int value) {
  if (IsZigbeePin(id)) {
    ZigbeeVirtualPin *zp = &ZigbeeConf[ZbeeIdx(id)];
    if (zp->zbee_role == ZBEE_ROLE_TRIGGER) return 400;
    if (value == 2) value = zp->state ? 0 : 1;
    if (value < 0 || value > 1) return 400;
    return cmd_zigbee_exec(id, value, -1, -1);
  }
  if (!IsPinId(id)) return 400;
  int idx = PinIdxFromId(id);
  if (PinsConf[idx].topin != 3) return 400;
  if (PinsConf[idx].onoff == 0) return 403; /* master off */
  if (value == 2) value = PinsConf[idx].state ? 0 : 1;
  if (value < 0 || value > 1) return 400;
  PinsConf[idx].state = (uint8_t)value;
  processPins((uint16_t)id, (uint8_t)value);
  mark_slice_dirty(&g_ver_switch);
  return 200;
}

/* Кнопка: физический пин (topin == 1) или Zigbee Trigger.
 * action: 0 — одиночное нажатие, 1 — двойное, 2 — долгое. */
int cmd_button_exec(int id, int action) {
  if (action < 0 || action > 2) return 400;
  static const char *const press_types[] = {"SC", "DC", "LP"};
  if (IsPinId(id)) {
    int idx = PinIdxFromId(id);
    if (PinsConf[idx].topin != 1) return 400;
    if (PinsConf[idx].onoff == 0) return 403;
    const char *str = (action == 0) ? PinsConf[idx].sclick
                    : (action == 1) ? PinsConf[idx].dclick
                                    : PinsConf[idx].lpress;
    if (str[0] == '\0' || strcmp(str, "None") == 0) return 400;
    action_handler((uint16_t)id, str, press_types[action]);
    return 200;
  }
  if (IsZigbeePin(id)) {
    int zbi = ZbeeIdx(id);
    ZigbeeVirtualPin *zp = &ZigbeeConf[zbi];
    if (zp->zbee_role != ZBEE_ROLE_TRIGGER) return 400;
    if (zp->onoff == 0) return 403;
    const char *str = (action == 0) ? zbee_action_sclick(zbi)
                    : (action == 1) ? zbee_action_dclick(zbi)
                                    : zbee_action_lpress(zbi);
    if (str == NULL || str[0] == '\0' || strcmp(str, "None") == 0) return 400;
    vbtn_execute(zbi, action);
    return 200;
  }
  return 400;
}

/* Яркость PWM-пина (topin == 5), value в процентах 0..100. */
int cmd_pwm_exec(int id, int value) {
  if (IsZigbeePin(id)) {
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    return cmd_zigbee_exec(id, -1, value, -1);
  }
  if (!IsPinId(id)) return 400;
  uint8_t idx = (uint8_t)PinIdxFromId(id);
  if (PinsConf[idx].topin != 5) return 400;
  if (is_pin_in_autotune(idx)) return 409; /* AutoTune lock */
  if (value < 0) value = 0;
  if (value > 100) value = 100;
  pwm_set_percent(idx, value); /* сам проверяет autotune и пишет dvalue/CCR */
  mark_slice_dirty(&g_ver_encoder); /* topin == 5 живёт в срезе encoder */
  return 200;
}

/* Команда Zigbee-устройству. on / v / color: -1 — не менять.
 * v — яркость 0..100 (на сервере переводится в dimmer_min..dimmer_max),
 * color — 0xRRGGBB. Возможные статусы: 200, 400, 403, 429, 503. */
int cmd_zigbee_exec(int id, int on, int v, long color) {
  if (!IsZigbeePin(id)) return 400;
  int zbi = ZbeeIdx(id);
  ZigbeeVirtualPin *zp = &ZigbeeConf[zbi];
  if (zp->zbee_ieee[0] == '\0') return 400;
  if (zp->onoff == 0 && (on >= 0 || v >= 0 || color >= 0)) return 403; /* master off */
  int st = 200;

  if (on >= 0) {
    int onoff_cmd = on ? 1 : 0;
    if (zp->zbee_role == ZBEE_ROLE_SWITCH) {
      LOG_Z2M("zbee: SET s=%d id=%d SWITCH cascade\r\n", zbi, id);
      zp->state = (uint8_t)onoff_cmd;
      mark_slice_dirty(&g_ver_zigbee);
      processPins((uint16_t)ZbeeIdFromIdx(zbi), (uint8_t)onoff_cmd);
    } else if (zbee_slot_dp(zp, ZBEE_CL_ONOFF) > 0) {
      char valbuf[8];
      snprintf(valbuf, sizeof(valbuf), "%d", onoff_cmd);
      st = zbee_send_ep_status(zp->zbee_ieee, zp->zbee_endpoint,
                               zbee_slot_dp(zp, ZBEE_CL_ONOFF), valbuf);
    } else {
      st = zbee_send_cmd_status(zp->zbee_ieee, zp->zbee_endpoint, 6,
                                ZBEE_ATTR_ONOFF,
                                onoff_cmd ? "ON" : "OFF");
    }
    if (st == 200) {
      zp->state = (uint8_t)onoff_cmd;
      mark_slice_dirty(&g_ver_zigbee);
    }
  }

  if (v >= 0 && st == 200) {
    bool has_dimmer = (zp->cluster_flags & ZBEE_CL_DIMMER) ||
                      zp->device_type_override == 2 ||
                      zp->device_type_override == 3 ||
                      zp->device_type_override == 4;
    if (!has_dimmer) return 400;
//    {
//      int lo_dbg, hi_dbg;
//      int pct_dbg = v;
//      zbee_dimmer_range(zp, &lo_dbg, &hi_dbg);
//      v = zbee_dimmer_pct_to_raw(zp, v);
//      LOG_Z2M("zbee: DIM id=%d pct=%d range=%d..%d raw_sent=%d\r\n",
//              id, pct_dbg, lo_dbg, hi_dbg, v);
//    }
    v = zbee_dimmer_pct_to_raw(zp, v);  /* проценты -> шкала устройства */
    char valbuf[12];
    snprintf(valbuf, sizeof(valbuf), "%d", v);
    if (zbee_slot_dp(zp, ZBEE_CL_DIMMER) > 0) {
      st = zbee_send_ep_status(zp->zbee_ieee, zp->zbee_endpoint,
                               zbee_slot_dp(zp, ZBEE_CL_DIMMER), valbuf);
    } else {
      st = zbee_send_cmd_status(zp->zbee_ieee, zp->zbee_endpoint, 8,
                                0x0004 /* Move to Level */, valbuf);
    }
    if (st == 200) {
      zp->dvalue = v;
      mark_slice_dirty(&g_ver_zigbee);
    }
  }

  if (color >= 0 && st == 200) {
    bool has_color = (zp->cluster_flags & ZBEE_CL_COLOR) ||
                     zp->device_type_override == 4;
    if (!has_color) return 400;
    char valbuf[16];
    if (zbee_slot_dp(zp, ZBEE_CL_COLOR) > 0) {
      snprintf(valbuf, sizeof(valbuf), "%ld", color);
      st = zbee_send_ep_status(zp->zbee_ieee, zp->zbee_endpoint,
                               zbee_slot_dp(zp, ZBEE_CL_COLOR), valbuf);
    } else {
      snprintf(valbuf, sizeof(valbuf), "#%06lX",
               (unsigned long)(color & 0xFFFFFF));
      st = zbee_send_cmd_status(zp->zbee_ieee, zp->zbee_endpoint, 768,
                                0x0007 /* Move to Color */, valbuf);
    }
    if (st == 200) {
      zp->color_hex = (uint32_t)color;
      mark_slice_dirty(&g_ver_zigbee);
    }
  }
  return st;
}

/* Уставка/включение PID-слота. id — 1..PID_MAX_SLOTS. */
int cmd_pid_exec(int id, bool has_sp, double sp, bool has_on, int on) {
  int slot = id - 1;
  if (slot < 0 || slot >= PID_MAX_SLOTS) return 400;
  if (PidConf[slot].pwm_pin_id == 0) return 400; /* слот не настроен */
  if (PidConf[slot].tune_state == PID_TUNE_STEP ||
      PidConf[slot].tune_state == PID_TUNE_BIAS) {
    return 409; /* идёт автотюн */
  }
  if (has_sp) {
    double lo = PidConf[slot].temp_min, hi = PidConf[slot].temp_max;
    if (hi > lo && (sp < lo || sp > hi)) return 400;
    PidConf[slot].tmpset = (float)sp;
  }
  if (has_on) PidConf[slot].onoff = on ? 1 : 0;
  mark_slice_dirty(&g_ver_pid);
  remote_defer_save(6); /* сохранение PID-слотов на USB */
  if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
  return 200;
}

/* Охрана: id == 0 — главная карточка (GPS/режим), иначе строка датчика
 * (физический пин topin == 10 или Zigbee PIR). */
int cmd_security_exec(int id, int on) {
  if (id == 0) {
    PinsConf[1].onoff = on ? 1 : 0; /* PA3 — главный выключатель охраны */
    mark_slice_dirty(&g_ver_security);
    remote_defer_save(1);
    return 200;
  }
  if (IsZigbeePin(id)) {
    int zbi = ZbeeIdx(id);
    if (!zbee_is_pir(&ZigbeeConf[zbi])) return 400;
    ZigbeeConf[zbi].onoff = on ? 1 : 0;
    mark_slice_dirty(&g_ver_security);
    remote_defer_save(7); /* сохранение ZigbeeConf на USB */
    return 200;
  }
  if (IsPinId(id)) {
    int idx = PinIdxFromId(id);
    if (PinsConf[idx].topin != 10) return 400;
    PinsConf[idx].onoff = on ? 1 : 0;
    mark_slice_dirty(&g_ver_security);
    remote_defer_save(1);
    return 200;
  }
  return 400;
}

/* ── ETag состояния пульта ── FNV-1a по всему, что видно на странице:
 * язык, физ. пины, связи, Zigbee, PID-слоты и датчики. Считается на лету,
 * новых буферов и выделений памяти нет. */
static uint32_t remote_fnv(uint32_t h, const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  while (n--) {
    h ^= *b++;
    h *= 16777619u;
  }
  return h;
}

static uint32_t remote_fnv_u32(uint32_t h, uint32_t v) {
  return remote_fnv(h, &v, sizeof(v));
}

static uint32_t remote_fnv_str(uint32_t h, const char *s, size_t max) {
  if (s == NULL) s = "";
  size_t n = 0;
  while (n < max && s[n]) n++;
  h = remote_fnv(h, s, n);
  const uint8_t sep = 0;
  return remote_fnv(h, &sep, 1);
}

static uint32_t remote_fnv_f(uint32_t h, float f) {
  /* Нормализуем "-0.0" и NaN-подобные значения не нужны: биты enough */
  return remote_fnv(h, &f, sizeof(f));
}

uint32_t remote_state_hash(void) {
  uint32_t h = 2166136261u;
  h = remote_fnv_str(h, SetSettings.lang, sizeof(SetSettings.lang));
  for (int i = 0; i < NUMPIN; i++) {
    const struct dbPinsConf *p = &PinsConf[i];
    h = remote_fnv_u32(h, p->topin);
    h = remote_fnv_u32(h, p->onoff);
    h = remote_fnv_u32(h, p->state);
    h = remote_fnv_u32(h, (uint32_t)p->dvalue);
    h = remote_fnv_str(h, p->info, sizeof(p->info));
    if (p->topin == 1 || p->topin == 10) {
      h = remote_fnv_str(h, p->sclick, sizeof(p->sclick));
      h = remote_fnv_str(h, p->dclick, sizeof(p->dclick));
      h = remote_fnv_str(h, p->lpress, sizeof(p->lpress));
    }
  }
  for (int a = 0; a < NUMPINLINKS; a++) {
    h = remote_fnv_u32(h, (uint32_t)PinsLinks[a].idin);
    h = remote_fnv_u32(h, (uint32_t)PinsLinks[a].idout);
  }
  for (int i = 0; i < NUMZBEE; i++) {
    const ZigbeeVirtualPin *z = &ZigbeeConf[i];
    if (z->zbee_ieee[0] == '\0') continue;
    h = remote_fnv_u32(h, z->zbee_role);
    h = remote_fnv_u32(h, z->state);
    h = remote_fnv_u32(h, (uint32_t)z->dvalue);
    h = remote_fnv_u32(h, z->color_hex);
    h = remote_fnv_u32(h, z->onoff);
    h = remote_fnv_u32(h, z->device_type_override);
    h = remote_fnv_u32(h, z->cluster_flags);
    h = remote_fnv_u32(h, z->dimmer_min);
    h = remote_fnv_u32(h, z->dimmer_max);
    h = remote_fnv_str(h, z->zbee_label, sizeof(z->zbee_label));
    h = remote_fnv_str(h, zbee_action_sclick(i), 125);
    h = remote_fnv_str(h, zbee_action_dclick(i), 125);
    h = remote_fnv_str(h, zbee_action_lpress(i), 125);
  }
  for (int i = 0; i < PID_MAX_SLOTS; i++) {
    const dbPidConf *pp = &PidConf[i];
    if (pp->pwm_pin_id == 0) continue;
    h = remote_fnv_u32(h, pp->pwm_pin_id);
    h = remote_fnv_u32(h, (uint32_t)pp->selsens);
    h = remote_fnv_u32(h, pp->onoff);
    h = remote_fnv_u32(h, (uint32_t)pp->tune_state);
    h = remote_fnv_f(h, pp->tmpset);
    h = remote_fnv_f(h, pp->tmpcur);
    h = remote_fnv_str(h, pp->info, sizeof(pp->info));
  }
  for (int i = 0; i < MAX_DS18B20_P; i++) {
    if (ds18b20[i].typsensr != 1 || !IsPinId(ds18b20[i].id) ||
        PinsConf[PinIdxFromId(ds18b20[i].id)].topin != 4) continue;
    int n = ds18b20[i].numsens;
    if (n > MAX_DS18B20_PER_PIN) n = MAX_DS18B20_PER_PIN;
    for (int k = 0; k < n; k++) {
      h = remote_fnv_u32(h, ds18b20[i].sensors[k].valid ? 1u : 0u);
      h = remote_fnv_f(h, ds18b20[i].sensors[k].temp);
      h = remote_fnv_str(h, ds18b20[i].sensors[k].info,
                         sizeof(ds18b20[i].sensors[k].info));
    }
  }
  for (int i = 0; i < MAX_DHT22_P; i++) {
    if (dht22 == NULL || dht22[i].typsensr != 2 || !IsPinId(dht22[i].id) ||
        PinsConf[PinIdxFromId(dht22[i].id)].topin != 4) continue;
    h = remote_fnv_u32(h, dht22[i].valid ? 1u : 0u);
    h = remote_fnv_f(h, dht22[i].temp);
    h = remote_fnv_f(h, dht22[i].humid);
    h = remote_fnv_str(h, dht22[i].info, sizeof(dht22[i].info));
  }
  return h ? h : 1u; /* 0 зарезервирован "нет данных" */
}

/* Ответ API для Zigbee-слота по коду cmd_*_exec. value < 0 - без значения. */
static void api_zb_reply(struct mg_connection *c, int st, const char *what,
                         int id, int value) {
  if (st == 200) {
    if (value >= 0)
      mg_http_reply(c, 200, "Content-Type: text/plain\r\n",
                    "%s %d set to %d\n", what, id, value);
    else
      mg_http_reply(c, 200, "Content-Type: text/plain\r\n",
                    "%s %d: action performed\n", what, id);
  } else if (st == 403) {
    mg_http_reply(c, 403, "Content-Type: text/plain\r\n",
                  "%s %d DISABLED (master off)\n", what, id);
  } else if (st == 429 || st == 503) {
    mg_http_reply(c, st, "Content-Type: text/plain\r\n",
                  "%s %d: Zigbee busy, try again\n", what, id);
  } else {
    mg_http_reply(c, 400, NULL,
                  "Error, %s with id = %d doesn't exist!\n", what, id);
  }
}

void api_handler(struct mg_connection *c, struct mg_http_message *hm) {
  char id_str[10], value_str[10], token[11];
  int id = -1, value = -1;
  //    printf("Full URI in handle_api: %.*s\r\n", (int)hm->uri.len,
  //    hm->uri.buf);

  // Копируем URI в локальный буфер для разбора
  char full_uri[256];
  char urlcopy[256];
  snprintf(full_uri, sizeof(full_uri), "%.*s", (int)hm->uri.len, hm->uri.buf);
  strncpy(urlcopy, full_uri, sizeof(urlcopy) - 1);
  //    printf("full_uri: %s\n", full_uri);

  // Извлекаем токен (первая часть пути)
  char *tokenptr = full_uri;
  char *nxtslash = strchr(tokenptr, '/');
  if (nxtslash) {
    size_t token_len = nxtslash - tokenptr;
    if (token_len < sizeof(token)) {
      strncpy(token, tokenptr, token_len);
      token[token_len] = '\0';
      //            printf("Extracted token: '%s'\n", token);
    }
  }

  // Проверяем токен
  if (strcmp(token, SetSettings.token) != 0) {
    //        printf("Token mismatch: got '%s', expected '%s'\n", token,
    //        SetSettings.token);
    mg_http_reply(c, 401, NULL, "Invalid token\n");
    return;
  }

  // Получаем команду (часть после токена, до знака вопроса)
  const char *command = strchr(urlcopy, '/');
  if (command) {
    command++; // Пропускаем первый слэш
    size_t cmdlen = strcspn(command, "?");
    //        printf("Command part: %.*s\n", (int)cmdlen, command);

    if (mg_http_get_var(&hm->query, "id", id_str, sizeof(id_str)) > 0) {
      id = atoi(id_str);
      if (IsZigbeePin(id)) {
        /* Zigbee-слоты 90..289: PinsConf[] не используется */
        if (strncmp(command, "switch", cmdlen) == 0) {
          if (mg_http_get_var(&hm->query, "state", value_str,
                              sizeof(value_str)) > 0) {
            value = atoi(value_str);
            api_zb_reply(c, cmd_switch_exec(id, value), "Switch", id, value);
          } else {
            mg_http_reply(c, 400, NULL, "Missing state parameter\n");
          }
        } else if (strncmp(command, "button", cmdlen) == 0) {
          int which = strstr(full_uri, "single_click") ? 0
                    : strstr(full_uri, "double_click") ? 1
                    : strstr(full_uri, "long_press")  ? 2 : -1;
          if (which < 0) {
            mg_http_reply(c, 400, NULL,
                          "Missing click type parameter "
                          "(single_click/double_click/long_press)\n");
          } else {
            api_zb_reply(c, cmd_button_exec(id, which), "Button", id, -1);
          }
        } else if (strncmp(command, "pwm", cmdlen) == 0) {
          if (mg_http_get_var(&hm->query, "dvalue", value_str,
                              sizeof(value_str)) > 0) {
            value = atoi(value_str);
            if (value < 0) value = 0;
            if (value > 100) value = 100;
            api_zb_reply(c, cmd_pwm_exec(id, value), "PWM", id, value);
          } else {
            mg_http_reply(c, 400, NULL, "Missing dvalue parameter for pwm\n");
          }
        } else {
          mg_http_reply(c, 400, NULL, "Invalid command\n");
        }
      } else if (id >= 1 && id <= NUMPIN) {
        int pin_idx = id - 1;
        if (strncmp(command, "switch", cmdlen) == 0) {
          if (PinsConf[pin_idx].topin == 3) { // SWITCH
            if (mg_http_get_var(&hm->query, "state", value_str,
                                sizeof(value_str)) > 0) {
              value = atoi(value_str);
              /* Общая функция команд: используется и пультом /api/remote/cmd */
              int st = cmd_switch_exec(id, value);
              if (st == 403) {
                mg_http_reply(c, 403, "Content-Type: text/plain\r\n",
                              "Switch %d DISABLED (master off)\n", id);
              } else if (st != 200) {
                mg_http_reply(c, 400, NULL,
                              "Error, switch with id = %d doesn't exist!\n", id);
              } else {
                mg_http_reply(c, 200, "Content-Type: text/plain\r\n",
                              "Switch %d set to %d\n", id, value);
              }
            } else {
              mg_http_reply(c, 400, NULL, "Missing state parameter\n");
            }
          } else {
            mg_http_reply(c, 400, NULL,
                          "Error, switch with id = %d doesn't exist!\n", id);
          }
        } else if (strncmp(command, "button", cmdlen) == 0) {
          if (PinsConf[pin_idx].topin == 1) { // BUTTON
            int which = strstr(full_uri, "single_click") ? 0
                      : strstr(full_uri, "double_click") ? 1
                      : strstr(full_uri, "long_press")  ? 2 : -1;
            const char *which_name = (which == 0) ? "SINGLE CLICK"
                                   : (which == 1) ? "DOUBLE CLICK"
                                   : (which == 2) ? "LONG PRESS" : NULL;
            if (which_name == NULL) {
              mg_http_reply(c, 400, NULL,
                            "Missing click type parameter "
                            "(single_click/double_click/long_press)\n");
            } else {
              int st = cmd_button_exec(id, which);
              if (st == 200) {
                mg_http_reply(c, 200, "Content-Type: text/plain\r\n",
                              "Button %d: The '%s' action was performed!\r\n",
                              id, which_name);
              } else {
                mg_http_reply(c, 400, NULL, "No %s actions configured\n",
                              (which == 0) ? "single click"
                              : (which == 1) ? "double click" : "long press");
              }
            }
          } else {
            mg_http_reply(c, 400, NULL,
                          "Error, button with id = %d doesn't exist!\n", id);
          }
        } else if (strncmp(command, "pwm", cmdlen) == 0) {
          if (PinsConf[pin_idx].topin == 5) { // PWM
            if (mg_http_get_var(&hm->query, "dvalue", value_str,
                                sizeof(value_str)) > 0) {
              value = atoi(value_str);
              if (value < 0)
                value = 0;
              if (value > 100)
                value = 100;
              /* Общая функция команд: clamp + AutoTune lock + запись CCR */
              int st = cmd_pwm_exec(id, value);
              if (st == 409) {
                mg_http_reply(c, 409, "Content-Type: text/plain\r\n",
                              "PWM %d locked by AutoTune\n", id);
              } else if (st != 200) {
                mg_http_reply(c, 400, NULL,
                              "Error, pwm with id = %d doesn't exist!\n", id);
              } else {
                uint32_t pulse_web = pwm_gate_open((uint8_t)pin_idx)
                    ? (uint32_t)((uint64_t)value * PinsConf[pin_idx].pwmmax / 100ULL)
                    : 0;
                printf("PWM WEB [%d] %s: %d%% = %lu steps\r\n", id,
                       PinsInfo[pin_idx].pins, value, (unsigned long)pulse_web);
                mg_http_reply(c, 200, "Content-Type: text/plain\r\n",
                              "PWM %d set to %d%% (%lu steps)\n", id, value,
                              (unsigned long)pulse_web);
              }
            } else {
              mg_http_reply(c, 400, NULL, "Missing dvalue parameter for pwm\n");
            }
          } else {
            mg_http_reply(c, 400, NULL,
                          "Error, pwm with id = %d doesn't exist!\n", id);
          }
        } else {
          mg_http_reply(c, 400, NULL, "Invalid command\n");
        }
      } else {
        mg_http_reply(c, 400, NULL, "Invalid ID\n");
      }
    } else {
      mg_http_reply(c, 400, NULL, "Missing ID parameter\n");
    }
  } else {
    mg_http_reply(c, 400, NULL, "Invalid URI format\n");
  }
}
// TODO
/*********************************** ONEWIRE
 * ****************************************/

/* Страница /api/onewire/get собирается в общем буфере g_body и целиком уходит в
 * c->send одной порцией. Пик кучи равен сумме старого и нового буфера mongoose,
 * кратных MG_IO_SIZE, поэтому размер одной страницы ограничен: заголовок ответа
 * (около 170 байт) и страница укладываются в 2 блока по MG_IO_SIZE (4096 при
 * MG_IO_SIZE = 2048, см. mongoose_config.h). */
#define ONEWIRE_PAGE_BYTES    3800 /* макс. размер JSON страницы, байт */
#define ONEWIRE_GET_MAX_LIMIT 40   /* макс. строк (пинов) на страницу */

/* FNV-1a: подпись конфигурации OneWire (без температур и флагов valid). */
static uint32_t ow_fnv(uint32_t h, const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  while (n--) {
    h ^= *b++;
    h *= 16777619u;
  }
  return h;
}

static uint32_t ow_fnv_str(uint32_t h, const char *s, size_t max) {
  size_t n = 0;
  while (n < max && s[n]) n++;
  h = ow_fnv(h, s, n);
  const uint8_t sep = 0;
  return ow_fnv(h, &sep, 1);
}

/* Версия конфигурации страницы OneWire. Считается на лету при каждом запросе
 * (около 5 КБ данных), поэтому не зависит от мест, где конфигурация меняется. */
uint32_t onewire_cfg_ver(void) {
  uint32_t h = 2166136261u;
  h = ow_fnv_str(h, SetSettings.lang, sizeof(SetSettings.lang));
  for (int i = 0; i < NUMPIN; i++) {
    if (PinsConf[i].topin != 4) continue;
    h = ow_fnv(h, &i, sizeof(i));
    for (int j = 0; j < MAX_DS18B20_P; j++) {
      const ds18b20_pin_t *d = &ds18b20[j];
      if (d->id != (uint8_t)(i + 1) || d->typsensr != 1) continue;
      int n = d->numsens;
      h = ow_fnv(h, &d->numsens, sizeof(d->numsens));
      h = ow_fnv(h, &d->onoff, sizeof(d->onoff));
      h = ow_fnv_str(h, d->pin, sizeof(d->pin));
      if (n > MAX_DS18B20_PER_PIN) n = MAX_DS18B20_PER_PIN;
      for (int k = 0; k < n; k++) {
        h = ow_fnv(h, d->sensors[k].addr, sizeof(d->sensors[k].addr));
        h = ow_fnv(h, &d->sensors[k].upt, sizeof(d->sensors[k].upt));
        h = ow_fnv(h, &d->sensors[k].lowt, sizeof(d->sensors[k].lowt));
        h = ow_fnv_str(h, d->sensors[k].actup, sizeof(d->sensors[k].actup));
        h = ow_fnv_str(h, d->sensors[k].actlow, sizeof(d->sensors[k].actlow));
        h = ow_fnv_str(h, d->sensors[k].info, sizeof(d->sensors[k].info));
      }
      break;
    }
    for (int j = 0; j < MAX_DHT22_P; j++) {
      const dht22_pin_t *d = &dht22[j];
      if (d->id != (uint8_t)(i + 1) || d->typsensr != 2) continue;
      h = ow_fnv(h, &d->numsens, sizeof(d->numsens));
      h = ow_fnv(h, &d->onoff, sizeof(d->onoff));
      h = ow_fnv_str(h, d->pin, sizeof(d->pin));
      h = ow_fnv(h, &d->upt, sizeof(d->upt));
      h = ow_fnv(h, &d->lowt, sizeof(d->lowt));
      h = ow_fnv(h, &d->uph, sizeof(d->uph));
      h = ow_fnv(h, &d->lowh, sizeof(d->lowh));
      h = ow_fnv_str(h, d->actup, sizeof(d->actup));
      h = ow_fnv_str(h, d->actlow, sizeof(d->actlow));
      h = ow_fnv_str(h, d->actuh, sizeof(d->actuh));
      h = ow_fnv_str(h, d->actlh, sizeof(d->actlh));
      h = ow_fnv_str(h, d->info, sizeof(d->info));
      break;
    }
  }
  return h;
}

/* Запись в buf со смещения off, не дальше cap. При нехватке места возвращает -1. */
#define OW_PUT(...)                                                         \
  do {                                                                      \
    int _n = snprintf(buf + off, (size_t)(cap - off), __VA_ARGS__);         \
    if (_n < 0 || _n >= cap - off) return -1;                               \
    off += _n;                                                              \
  } while (0)

/* Одна строка (пин) страницы. Возвращает новое смещение или -1 (не хватило места).
 * Все строки экранируются json_escape_str: кавычка в info или action_* больше не
 * ломает JSON. Пустой пин отдаётся компактно (без текстовой заглушки). */
static int ow_emit_row(char *buf, int cap, int off, int pin_id) {
  if (off >= cap) return -1;

  for (int j = 0; j < MAX_DS18B20_P; j++) {
    const ds18b20_pin_t *d = &ds18b20[j];
    if (d->id != pin_id || d->typsensr != 1) continue;
    char e_pin[16];
    json_escape_str(e_pin, d->pin, sizeof(e_pin));
    OW_PUT("{\"id\":%d,\"pin\":\"%s\",\"typsensr\":1,\"numsens\":%d,"
           "\"onoff\":%d,\"sensors\":[",
           pin_id, e_pin, d->numsens, d->onoff);
    int n = d->numsens;
    if (n > MAX_DS18B20_PER_PIN) n = MAX_DS18B20_PER_PIN;
    for (int k = 0; k < n; k++) {
      const uint8_t *a = d->sensors[k].addr;
      char s_t[16];  fmt_float(s_t,  sizeof(s_t),  d->sensors[k].temp, 4);
      char s_ut[16]; fmt_float(s_ut, sizeof(s_ut), d->sensors[k].upt,  2);
      char s_lt[16]; fmt_float(s_lt, sizeof(s_lt), d->sensors[k].lowt, 2);
      char e_aut[64]; json_escape_str(e_aut, d->sensors[k].actup,  sizeof(e_aut));
      char e_alt[64]; json_escape_str(e_alt, d->sensors[k].actlow, sizeof(e_alt));
      char e_inf[64]; json_escape_str(e_inf, d->sensors[k].info,   sizeof(e_inf));
      OW_PUT("%s{\"s_number\":\"%02X%02X%02X%02X%02X%02X%02X%02X\","
             "\"t\":%s,\"valid\":%s,\"ut\":%s,\"lt\":%s,"
             "\"action_ut\":\"%s\",\"action_lt\":\"%s\",\"info\":\"%s\"}",
             k ? "," : "", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
             s_t, d->sensors[k].valid ? "true" : "false", s_ut, s_lt,
             e_aut, e_alt, e_inf);
    }
    OW_PUT("]}");
    return off;
  }

  for (int j = 0; j < MAX_DHT22_P; j++) {
    const dht22_pin_t *d = &dht22[j];
    if (d->id != pin_id || d->typsensr != 2) continue;
    char e_pin[16];
    json_escape_str(e_pin, d->pin, sizeof(e_pin));
    char s_t[16];  fmt_float(s_t,  sizeof(s_t),  d->temp,  2);
    char s_h[16];  fmt_float(s_h,  sizeof(s_h),  d->humid, 2);
    char s_ut[16]; fmt_float(s_ut, sizeof(s_ut), d->upt,   2);
    char s_lt[16]; fmt_float(s_lt, sizeof(s_lt), d->lowt,  2);
    char s_uh[16]; fmt_float(s_uh, sizeof(s_uh), d->uph,   2);
    char s_lh[16]; fmt_float(s_lh, sizeof(s_lh), d->lowh,  2);
    char e_aut[64]; json_escape_str(e_aut, d->actup,  sizeof(e_aut));
    char e_alt[64]; json_escape_str(e_alt, d->actlow, sizeof(e_alt));
    char e_auh[64]; json_escape_str(e_auh, d->actuh,  sizeof(e_auh));
    char e_alh[64]; json_escape_str(e_alh, d->actlh,  sizeof(e_alh));
    char e_inf[64]; json_escape_str(e_inf, d->info,   sizeof(e_inf));
    OW_PUT("{\"id\":%d,\"pin\":\"%s\",\"typsensr\":2,\"numsens\":%d,"
           "\"onoff\":%d,\"sensors\":[{\"s_number\":\"DHT22\",\"t\":%s,"
           "\"humidity\":%s,\"valid\":%s,\"ut\":%s,\"lt\":%s,"
           "\"action_ut\":\"%s\",\"action_lt\":\"%s\","
           "\"upphumid\":%s,\"humlolim\":%s,"
           "\"actuphum\":\"%s\",\"actlowhum\":\"%s\",\"info\":\"%s\"}]}",
           pin_id, e_pin, d->numsens, d->onoff, s_t, s_h,
           d->valid ? "true" : "false", s_ut, s_lt, e_aut, e_alt, s_uh, s_lh,
           e_auh, e_alh, e_inf);
    return off;
  }

  char e_pin[16];
  json_escape_str(e_pin, PinsInfo[PinIdxFromId(pin_id)].pins, sizeof(e_pin));
  OW_PUT("{\"id\":%d,\"pin\":\"%s\",\"typsensr\":0,\"numsens\":0,\"onoff\":0}",
         pin_id, e_pin);
  return off;
}

/* Собирает страницу JSON в buf.
 *  paged == false: все строки подряд (формат старой прошивки, плюс поля ver,
 *                  total, next); при нехватке места добавляется "warning".
 *  paged == true : строки начиная с пина from, не больше limit штук и не больше
 *                  ONEWIRE_PAGE_BYTES байт; "next" - id пина для продолжения
 *                  или -1, если всё отдано. limit == 0 отдаёт только ver и total.
 * Возвращает длину JSON. */
static int ow_build_page(char *buf, int size, uint32_t ver, long from,
                         long limit, bool paged) {
  const int cap = size - 160; /* резерв под хвост */
  int total = 0;
  for (int i = 0; i < NUMPIN; i++)
    if (PinsConf[i].topin == 4) total++;

  char e_lang[8];
  json_escape_str(e_lang, SetSettings.lang, sizeof(e_lang));
  int off = snprintf(buf, (size_t)size,
                     "{\"lang\":\"%s\",\"ver\":%lu,\"total\":%d,\"pins\":[",
                     e_lang, (unsigned long)ver, total);

  long next = -1;
  int emitted = 0;
  bool trunc = false;
  if (from < 0) from = 0;

  for (long id = (from < 1 ? 1 : from); id <= NUMPIN; id++) {
    int i = (int)id - 1;
    if (PinsConf[i].topin != 4) continue;
    if (paged && emitted >= limit) {
      next = id;
      break;
    }
    int start = off;
    if (emitted > 0) buf[off++] = ',';
    int r = ow_emit_row(buf, cap, off, (int)id);
    if (r < 0) { /* строка не поместилась в буфер */
      off = start;
      if (paged && emitted > 0) next = id;
      else trunc = true;
      break;
    }
    if (paged && emitted > 0 && r > ONEWIRE_PAGE_BYTES) { /* бюджет страницы */
      off = start;
      next = id;
      break;
    }
    off = r;
    emitted++;
  }

  /* Старый формат: при отсутствии OneWire-пинов отдавалась строка-заглушка. */
  if (!paged && total == 0) {
    off += snprintf(buf + off, (size_t)(size - off),
                    "{\"id\":0,\"pin\":\"N/A\",\"typsensr\":0,\"numsens\":0,"
                    "\"info\":\"No OneWire pins found\",\"onoff\":0}");
  }

  off += snprintf(buf + off, (size_t)(size - off), "],\"next\":%ld%s}", next,
                  trunc ? ",\"warning\":\"Data truncated due to buffer size limitation\""
                        : "");
  return off;
}

void gen_onewire_json(char *buffer, int buffer_size) {
  ow_build_page(buffer, buffer_size, onewire_cfg_ver(), 0, 0, false);
}

/* /api/onewire/get?from=<id пина>&limit=<строк>
 * ver считает net.c (onewire_cfg_ver) и использует для ETag/304. */
void handle_onewire_get(struct mg_connection *c, struct mg_http_message *hm,
                        uint32_t ver) {
  char q[16];
  long from = 0, limit = 0;
  bool paged = false;
  if (mg_http_get_var(&hm->query, "from", q, sizeof(q)) > 0)
    from = mg_json_get_long(mg_str(q), "$", 0);
  if (mg_http_get_var(&hm->query, "limit", q, sizeof(q)) > 0) {
    limit = mg_json_get_long(mg_str(q), "$", 0);
    paged = true;
  }
  if (from < 0) from = 0;
  if (limit < 0) limit = 0;
  if (limit > ONEWIRE_GET_MAX_LIMIT) limit = ONEWIRE_GET_MAX_LIMIT;

  int len = ow_build_page(g_body, G_BODY_SIZE, ver, from, limit, paged);
  mg_printf(c,
            "HTTP/1.1 200 OK\r\n%sETag: \"%lu\"\r\nConnection: keep-alive\r\n"
            "Content-Length: %d\r\n\r\n",
            s_json_header, (unsigned long)ver, len);
  mg_send(c, g_body, (size_t)len);
  c->is_resp = 0;
}

bool parse_onewire_json(const char *jstr, struct dbPinsConf *pincfg) {
  if (jstr == NULL)
    return false;

  struct mg_str body = mg_str_n(jstr, strlen(jstr));

  if (mg_json_get(body, "$.id", NULL) < 0 ||
      mg_json_get(body, "$.pin", NULL) < 0 ||
      mg_json_get(body, "$.typsensor", NULL) < 0 ||
      mg_json_get(body, "$.onoff", NULL) < 0) {
    fprintf(stderr, "Error: missing or invalid required fields\n");
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return false;
  }
  uint8_t sensrtpe = (uint8_t)mg_json_get_long(body, "$.typsensor", 0);
  long sensr_id_long = mg_json_get_long(body, "$.id", 0);
  if (sensr_id_long < 1 || sensr_id_long > NUMPIN) {
    fprintf(stderr, "Error: sensor id out of range: %ld\n", sensr_id_long);
    if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
    return false;
  }
  uint8_t sensr_id = (uint8_t)sensr_id_long;
  char *pin_str = mg_json_get_str(body, "$.pin");
  if (!pin_str) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return false;
  }
  long onoff_val = mg_json_get_long(body, "$.onoff", 0);
  long numdev_val = mg_json_get_long(body, "$.numdevices", 0);
  /* Количество датчиков ограничено размером массивов: DS18B20 до
   * MAX_DS18B20_PER_PIN, DHT22 один на пин. Иначе циклы по numsens выходят
   * за пределы sensors[]. */
  if (numdev_val < 0) numdev_val = 0;
  if (sensrtpe == 1 && numdev_val > MAX_DS18B20_PER_PIN)
    numdev_val = MAX_DS18B20_PER_PIN;
  if (sensrtpe == 2 && numdev_val > 1) numdev_val = 1;

  if (sensrtpe == 1) { // DS18B20
    int free_slot = -1;
    int existing_id_slot = -1;
    for (uint8_t i = 0; i < MAX_DS18B20_P; i++) {
      if (ds18b20[i].typsensr == 0 && free_slot == -1) {
        free_slot = i;
      }
      if (ds18b20[i].typsensr == sensrtpe) {
        if (ds18b20[i].id == sensr_id) {
          existing_id_slot = i;
          break;
        }
      }
    }
    int target_slot;
    if (existing_id_slot != -1) {
      target_slot = existing_id_slot;
    } else if (free_slot != -1) {
      target_slot = free_slot;
    } else {
      fprintf(stderr, "Error: no free slots for DS18B20\n");
      mg_free(pin_str);
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return false;
    }
    ds18b20[target_slot].id = sensr_id;
    strncpy(ds18b20[target_slot].pin, PinsInfo[sensr_id - 1].pins,
            sizeof(ds18b20[target_slot].pin) - 1);
    ds18b20[target_slot].pin[sizeof(ds18b20[target_slot].pin) - 1] = '\0';
    ds18b20[target_slot].typsensr = sensrtpe;
    ds18b20[target_slot].onoff = (uint8_t)onoff_val;
    ds18b20[target_slot].numsens = (uint8_t)numdev_val;

    uint8_t usbnum = 5;
    xQueueSend(usbQueueHandle, &usbnum, 0);

    mg_free(pin_str);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return true;
  } else if (sensrtpe == 2) { // DHT22
    int free_slot = -1;
    int existing_id_slot = -1;
    for (uint8_t i = 0; i < MAX_DHT22_P; i++) {
      if (dht22[i].typsensr == 0 && free_slot == -1) {
        free_slot = i;
      }
      if (dht22[i].typsensr == sensrtpe) {
        if (dht22[i].id == sensr_id) {
          existing_id_slot = i;
          break;
        }
      }
    }
    int target_slot;
    if (existing_id_slot != -1) {
      target_slot = existing_id_slot;
    } else if (free_slot != -1) {
      target_slot = free_slot;
    } else {
      fprintf(stderr, "Error: no free slots for DHT22\n");
      mg_free(pin_str);
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return false;
    }
    dht22[target_slot].id = sensr_id;
    strncpy(dht22[target_slot].pin, PinsInfo[sensr_id - 1].pins,
            sizeof(dht22[target_slot].pin) - 1);
    dht22[target_slot].pin[sizeof(dht22[target_slot].pin) - 1] = '\0';
    dht22[target_slot].typsensr = sensrtpe;
    dht22[target_slot].numsens = (uint8_t)numdev_val;
    dht22[target_slot].onoff = (uint8_t)onoff_val;

    uint8_t usbnum = 5;
    xQueueSend(usbQueueHandle, &usbnum, 0);

    mg_free(pin_str);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return true;
  }
  fprintf(stderr, "Error: unknown sensor type\n");
  mg_free(pin_str);
  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
  return false;
}

bool parse_sensor_json(const char *json_string) {
  struct mg_str body = mg_str_n(json_string, strlen(json_string));

  char *sensorNumber = mg_json_get_str(body, "$.sensorNumber");
  if (!sensorNumber) {
    sensorNumber = mg_json_get_str(body, "$.s_number");
  }
  if (!sensorNumber) {
    fprintf(stderr, "Error: Invalid or missing sensorNumber/s_number\n");
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return false;
  }

  if (strcmp(sensorNumber, "DHT22") == 0) {
    long pin_id_val = mg_json_get_long(body, "$.id", -1);
    if (pin_id_val < 1 || pin_id_val > NUMPIN) {
      fprintf(stderr, "Error: Invalid or missing id for DHT22\n");
      mg_free(sensorNumber);
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return false;
    }
    char *pinName = mg_json_get_str(body, "$.pins");
    if (!pinName) {
      fprintf(stderr, "Error: Invalid or missing pin for DHT22\n");
      mg_free(sensorNumber);
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return false;
    }

    dht22_pin_t *t_dht22 = NULL;
    for (int i = 0; i < MAX_DHT22_P; i++) {
      if (dht22[i].id == pin_id_val &&
          strcmp(dht22[i].pin, pinName) == 0) {
        t_dht22 = &dht22[i];
        printf("Found DHT22 on Pin %s with ID:%d\n", pinName, dht22[i].id);
        break;
      }
    }
    mg_free(pinName);

    if (!t_dht22) {
      fprintf(stderr, "Error: DHT22 with id %ld not found\n", pin_id_val);
      mg_free(sensorNumber);
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return false;
    }

    double dval;
    if (mg_json_get_num(body, "$.ut", &dval)) t_dht22->upt = (float)dval;
    if (mg_json_get_num(body, "$.lt", &dval)) t_dht22->lowt = (float)dval;
    if (mg_json_get_num(body, "$.upphumid", &dval)) t_dht22->uph = (float)dval;
    if (mg_json_get_num(body, "$.humlolim", &dval)) t_dht22->lowh = (float)dval;

    char *acut = mg_json_get_str(body, "$.action_ut");
    if (!acut) acut = mg_json_get_str(body, "$.actup");
    if (acut) { strncpy(t_dht22->actup, acut, sizeof(t_dht22->actup) - 1); mg_free(acut); }

    char *aclt = mg_json_get_str(body, "$.action_lt");
    if (!aclt) aclt = mg_json_get_str(body, "$.actlow");
    if (aclt) { strncpy(t_dht22->actlow, aclt, sizeof(t_dht22->actlow) - 1); mg_free(aclt); }

    char *acuh = mg_json_get_str(body, "$.actuphum");
    if (acuh) { strncpy(t_dht22->actuh, acuh, sizeof(t_dht22->actuh) - 1); mg_free(acuh); }

    char *aclh = mg_json_get_str(body, "$.actlowhum");
    if (aclh) { strncpy(t_dht22->actlh, aclh, sizeof(t_dht22->actlh) - 1); mg_free(aclh); }

    char *info = json_get_str_allow_empty(body, "$.info");
    if (info) { strncpy(t_dht22->info, info, sizeof(t_dht22->info) - 1); mg_free(info); }

    mg_free(sensorNumber);
  } else {
    ds18b20_pin_t *t_ds18b20 = NULL;
    int sensor_index = -1;

    for (int i = 0; i < MAX_DS18B20_P; i++) {
for (int j = 0; j < ds18b20[i].numsens && j < MAX_DS18B20_PER_PIN; j++) {
        char sensor_addr_str[17] = {0};
        for (int k = 0; k < 8; k++) {
          sprintf(sensor_addr_str + (k * 2), "%02X",
                  ds18b20[i].sensors[j].addr[k]);
        }
        if (strcasecmp(sensor_addr_str, sensorNumber) == 0) {
          t_ds18b20 = &ds18b20[i];
          sensor_index = j;
          printf("Match found! Pin: %s, Sensor index: %d\n", t_ds18b20->pin,
                 sensor_index);
          break;
        }
      }
      if (t_ds18b20) break;
    }

    if (!t_ds18b20 || sensor_index == -1) {
      fprintf(stderr, "Error: DS18B20 with address %s not found\n", sensorNumber);
      mg_free(sensorNumber);
      if (my_DgnTaskHandle)
        xTaskNotifyGive(my_DgnTaskHandle);
      return false;
    }

    double dval;
    if (mg_json_get_num(body, "$.ut", &dval))
      t_ds18b20->sensors[sensor_index].upt = (float)dval;
    if (mg_json_get_num(body, "$.lt", &dval))
      t_ds18b20->sensors[sensor_index].lowt = (float)dval;

    char *acut = mg_json_get_str(body, "$.action_ut");
    if (!acut) acut = mg_json_get_str(body, "$.actup");
    if (acut) {
      strncpy(t_ds18b20->sensors[sensor_index].actup, acut,
              sizeof(t_ds18b20->sensors[sensor_index].actup) - 1);
      mg_free(acut);
    }

    char *aclt = mg_json_get_str(body, "$.action_lt");
    if (!aclt) aclt = mg_json_get_str(body, "$.actlow");
    if (aclt) {
      strncpy(t_ds18b20->sensors[sensor_index].actlow, aclt,
              sizeof(t_ds18b20->sensors[sensor_index].actlow) - 1);
      mg_free(aclt);
    }

    char *info = json_get_str_allow_empty(body, "$.info");
    if (info) {
      strncpy(t_ds18b20->sensors[sensor_index].info, info,
              sizeof(t_ds18b20->sensors[sensor_index].info) - 1);
      mg_free(info);
    }

    mg_free(sensorNumber);
  }

  uint8_t usbnum = 5;
  xQueueSend(usbQueueHandle, &usbnum, 0);

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
  return true;
}

void handle_onewire_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";
  if (hm->body.len > 0) {
    if (!parse_onewire_json(hm->body.buf, &PinsConf[NUMPIN])) {
      /* Раньше отказ разбора скрывался за ответом 200 со status:true. */
      mg_http_reply(c, 400, extra_headers,
                    "{\"status\":false,\"message\":\"OneWire settings rejected\"}");
      return;
    }
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}
void handle_sensor_set(struct mg_connection *c, struct mg_http_message *hm) {
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";
  if (hm->body.len > 0) {
    /* Действия датчиков (act* поля, 29 симв. + '\0') не должны обрезаться */
    struct mg_str tbody = mg_str_n(hm->body.buf, hm->body.len);
    const char *const act_paths[] = {"$.action_ut", "$.actup", "$.action_lt",
                                     "$.actlow", "$.actuphum", "$.actlowhum"};
    const int act_limits[] = {30, 30, 30, 30, 30, 30};
    if (reply_if_str_too_long(c, tbody, act_paths, act_limits, 6)) return;
    if (!parse_sensor_json(hm->body.buf)) {
      mg_http_reply(c, 400, extra_headers,
                    "{\"status\":false,\"message\":\"Sensor settings rejected\"}");
      return;
    }
    char response[256];
    snprintf(
        response, sizeof(response),
        "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
        (unsigned long)hm->body.len);
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
  } else {
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 400, extra_headers,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
  }
}
/*********************************** End ONEWIRE ****************************************/

void parse_stm32time(char *response, size_t response_size,
                     const struct dbSettings *settings) {
  if (timez_copy.tm_year == 0 && timez_copy.tm_mon == 0 && timez_copy.tm_mday == 0) {
    snprintf(response, response_size,
             "{\"status\":false,\"message\":\"STM32 time not available\"}");
    return;
  }
  // Отправляем сырые данные из структуры tm, включая часовой пояс из settings
  char s_tz[16]; fmt_float(s_tz, sizeof(s_tz), settings->timezone, 1);
  snprintf(response, response_size,
           "{\"status\":true,\"time\":{\"sec\":%d,\"min\":%d,\"hour\":%d,"
           "\"mday\":%d,\"mon\":%d,\"year\":%d,\"wday\":%d,\"yday\":%d,"
           "\"isdst\":%d},"
           "\"timezone\":%s}",
           timez_copy.tm_sec, timez_copy.tm_min, timez_copy.tm_hour, timez_copy.tm_mday,
           timez_copy.tm_mon, timez_copy.tm_year, timez_copy.tm_wday, timez_copy.tm_yday,
           timez_copy.tm_isdst, s_tz);
}

void handle_stm32time_get(struct mg_connection *c, struct mg_http_message *hm) {
  char response[256];
  parse_stm32time(response, sizeof(response), &SetSettings);
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";
    MG_INFO(("Response headers for connection %ld:", c->id));
    log_headers(extra_headers);
    mg_http_reply(c, 200, extra_headers, "%s", response);
}
/* ─── /api/temp/get ─── */
void handle_temp_get(struct mg_connection *c) {
  pars_temp_sensors(g_body, G_BODY_SIZE);
  size_t len = strlen(g_body);
  mg_printf(c, "HTTP/1.1 200 OK\r\n%sContent-Length: %d\r\n\r\n", s_json_header, (int)len);
  mg_send(c, g_body, len);
  c->is_resp = 0;
}
int gen_security_json(const struct dbPinsInfo *pins_info, struct dbPinsConf *pins_conf, uint8_t num_pins, char *buffer, int buffer_size) {
  if (buffer == NULL || buffer_size <= 0) {
    return -1;
  }

  uint8_t gps_state = SetSettings.sim800l;
  char *phone = SetSettings.tel;
  char *info = PinsConf[1].info;           // PA3
  uint8_t onoff_state = PinsConf[1].onoff; // PA3

  int offset = 0;
  offset += snprintf(buffer + offset, buffer_size - offset,
                     "{\n"
                     "  \"lang\": \"%s\",\n"
                     "  \"sim800l\": %d,\n"
                     "  \"tel\": \"%s\",\n"
                     "  \"info\": \"%s\",\n"
                     "  \"onoff\": %d,\n"
                     "  \"pins\": [",
                     SetSettings.lang, gps_state, phone, info, onoff_state);

  int first_pin = 1;
  for (int i = 0; i < num_pins && offset < buffer_size; i++) {
    if (pins_conf[i].topin == 10) { // Проверка на SECURITY
      if (!first_pin) {
        offset += snprintf(buffer + offset, buffer_size - offset, ",");
      } else {
        first_pin = 0;
      }
      const char *action = (pins_conf[i].sclick[0] == '\0')
                               ? "None"
                               : pins_conf[i].sclick;
      const char *send_sms = (pins_conf[i].send_sms[0] == '\0')
                                 ? "NO"
                                 : pins_conf[i].send_sms;
      offset += snprintf(buffer + offset, buffer_size - offset,
                         "{\"topin\":%d,\"id\":%d,\"pins\":\"%s\",\"ptype\":%d,"
                         "\"action\":\"%s\",\"send_sms\":\"%s\","
                         "\"info\":\"%s\",\"onoff\":%d}",
                         pins_conf[i].topin, i, pins_info[i].pins, pins_conf[i].ptype,
                         action, send_sms, pins_conf[i].info, pins_conf[i].onoff);
    }
  }

  if (offset < buffer_size) {
    offset += snprintf(buffer + offset, buffer_size - offset, "\n  ]\n}");
  }

  return offset;
}

void handle_security_get(struct mg_connection *c) {
  char buf[512];
  const char *extra_headers =
      "Connection: close\r\nContent-Type: application/json\r\n";
  MG_INFO(("Response headers for connection %ld:", c->id));
  log_headers(extra_headers);

  mg_printf(c, "HTTP/1.1 200 OK\r\n%s\r\n", extra_headers);

  int len = snprintf(buf, sizeof(buf),
                     "{\"lang\":\"%s\",\"sim800l\":%d,"
                     "\"tel\":\"%s\",\"info\":\"%s\",\"onoff\":%d,\"pins\":[",
                     SetSettings.lang, SetSettings.sim800l,
                     SetSettings.tel, PinsConf[1].info, PinsConf[1].onoff);
  mg_http_write_chunk(c, buf, (size_t)len);

  int first_pin = 1;
  for (int i = 0; i < NUMPIN; i++) {
    struct dbPinsConf conf;
    taskENTER_CRITICAL();
    conf = PinsConf[i];
    taskEXIT_CRITICAL();

    if (conf.topin != 10)
      continue;

    if (!first_pin)
      mg_send(c, ",", 1);
    else
      first_pin = 0;

    const char *action = (conf.sclick[0] == '\0') ? "None" : conf.sclick;
    const char *send_sms = (conf.send_sms[0] == '\0') ? "NO" : conf.send_sms;

    len = snprintf(buf, sizeof(buf),
                   "{\"topin\":%d,\"id\":%d,\"pins\":\"%s\",\"ptype\":%d,"
                   "\"action\":\"%s\",\"send_sms\":\"%s\","
                   "\"info\":\"%s\",\"onoff\":%d}",
                   conf.topin, i + 1, PinsInfo[i].pins, conf.ptype,
                   action, send_sms, conf.info, conf.onoff);
    mg_http_write_chunk(c, buf, (size_t)len);
  }

  /* Zigbee-устройства (ID 90..ZBEE_ID_MAX): раньше сюда не попадали
   * вовсе. Отдаём только реально сконфигурированные слоты (с непустым IEEE).
   * role нужен фронтенду (web_root/zigbeeRoles.js) для фильтрации
   * не-актуаторов (SENSOR/TRIGGER/SWITCH). */
  for (int i = 0; i < NUMZBEE; i++) {
    ZigbeeVirtualPin zb;
    taskENTER_CRITICAL();
    zb = ZigbeeConf[i];
    taskEXIT_CRITICAL();

    if (zb.zbee_ieee[0] == '\0')
      continue;

    if (!first_pin)
      mg_send(c, ",", 1);
    else
      first_pin = 0;

    len = snprintf(buf, sizeof(buf),
                   "{\"topin\":%d,\"id\":%d,\"pins\":\"%s\",\"role\":%d,"
                   "\"onoff\":%d}",
                   zb.topin, ZbeeIdFromIdx(i), zb.zbee_label, zb.zbee_role,
                   zb.onoff);
    mg_http_write_chunk(c, buf, (size_t)len);
  }

  mg_send(c, "]}", 2);
}

void parse_sim800l_json(const char *buffer) {
  struct mg_str body = mg_str_n(buffer, strlen(buffer));

  /* tel и info разбираем штатным JSON-парсером: прежний поиск по strstr
   * обрывал значение на первой запятой или кавычке ("Дом, гараж" -> "Дом"). */
  char *tel = json_get_str_allow_empty(body, "$.tel");
  if (tel) {
    strncpy(SetSettings.tel, tel, sizeof(SetSettings.tel) - 1);
    SetSettings.tel[sizeof(SetSettings.tel) - 1] = '\0';
    mg_free(tel);
  }

  char *info = json_get_str_allow_empty(body, "$.info");
  if (info) {
    strncpy(PinsConf[1].info, info, sizeof(PinsConf[1].info) - 1);
    PinsConf[1].info[sizeof(PinsConf[1].info) - 1] = '\0';
    mg_free(info);
  }

  long onoff = mg_json_get_long(body, "$.onoff", -1);
  if (onoff == 0 || onoff == 1) {
    PinsConf[1].onoff = (uint8_t)onoff;
  }
}

// === ZIGBEE PLAN B ===
#define ZBEE_CMD_MIN_INTERVAL_MS 250
/* s_zbee_last_cmd_tick выделяется в DTCM через dtcm_zbee_last_cmd_tick */
#define s_zbee_last_cmd_tick dtcm_zbee_last_cmd_tick

static bool zbee_cmd_throttle_ok(int zbee_idx) {
    if (zbee_idx < 0 || zbee_idx >= NUMZBEE) return false;
    uint32_t now = HAL_GetTick();
    bool ok = false;
    taskENTER_CRITICAL();
    if (now - s_zbee_last_cmd_tick[zbee_idx] >= ZBEE_CMD_MIN_INTERVAL_MS) {
        s_zbee_last_cmd_tick[zbee_idx] = now;
        ok = true;
    }
    taskEXIT_CRITICAL();
    if (!ok) {
        LOG_Z2M("zbee: THROTTLED zbee_idx=%d\r\n", zbee_idx);
    }
    return ok;
}

const char* get_rxzbtop(void) {
    return (SetSettings.rxzbtop[0] != '\0') ? SetSettings.rxzbtop : RXZBTOP;
}

/* ═══════════════════════════════════════════════════════════════
 *  ZIGBEE PROBE — активное зондирование возможностей устройства
 * ═══════════════════════════════════════════════════════════════ */

#define ZBEE_PROBE_TIMEOUT_MS     3000
#define ZBEE_PROBE_RETRY_DELAY_MS  100
#define ZBEE_PROBE_MAX_RETRIES       1
#define ZBEE_PROBE_POOL_SIZE        16
#define ZBEE_PROBE_NUM_STAGES        5

typedef struct {
    char     ieee[17];
    uint8_t  ep;
    uint32_t probe_started_at;
    uint8_t  seen[ZBEE_PROBE_NUM_STAGES];
    uint8_t  sent[ZBEE_PROBE_NUM_STAGES];
    uint8_t  probe_stage;
    uint32_t stage_started_at;
    uint8_t  sent_this_stage;
    uint8_t  retry_count;
    uint8_t  pending;
} ZigbeeProbe;

static ZigbeeProbe *s_zbee_probe_pool = NULL;  /* выделяется в DTCM в zagotovka_dtcm_init() */

static void zbee_probe_dtcm_init(void) {
    s_zbee_probe_pool = dtcm_malloc(sizeof(ZigbeeProbe) * ZBEE_PROBE_POOL_SIZE);
    if (!s_zbee_probe_pool) {
        printf("[DTCM] FATAL: zagotovka BSS→DTCM allocation failed! used=%u free=%u\r\n",
               (unsigned)dtcm_alloc_get_used(), (unsigned)dtcm_alloc_get_free());
        while (1) { __asm volatile("bkpt #0"); }  /* Останавливаем систему! */
    }
    memset(s_zbee_probe_pool, 0, sizeof(ZigbeeProbe) * ZBEE_PROBE_POOL_SIZE);
}

static const struct {
    uint16_t cluster;
    uint16_t attr;
} zbee_probe_stages[ZBEE_PROBE_NUM_STAGES] = {
    { 0x0008, ZBEE_ATTR_DIMMER },
    { 0x0300, ZBEE_ATTR_COLOR  },
    { 0x0102, ZBEE_ATTR_COVER  },
    { 0x0201, ZBEE_ATTR_THERMO },
    { 0x0101, ZBEE_ATTR_LOCK   },
};

static const uint8_t zbee_probe_cl_bit[ZBEE_PROBE_NUM_STAGES] = {
    ZBEE_CL_DIMMER, ZBEE_CL_COLOR, ZBEE_CL_COVER, ZBEE_CL_THERMO, ZBEE_CL_LOCK
};

/* Поиск свободного слота в пуле зондов */
static int zbee_probe_alloc(const char *ieee, uint8_t ep) {
    for (int i = 0; i < ZBEE_PROBE_POOL_SIZE; i++) {
        if (!s_zbee_probe_pool[i].pending) {
            memset(&s_zbee_probe_pool[i], 0, sizeof(ZigbeeProbe));
            strncpy(s_zbee_probe_pool[i].ieee, ieee,
                    sizeof(s_zbee_probe_pool[i].ieee) - 1);
            s_zbee_probe_pool[i].ep = ep;
            s_zbee_probe_pool[i].probe_started_at = HAL_GetTick();
            s_zbee_probe_pool[i].stage_started_at = HAL_GetTick();
            s_zbee_probe_pool[i].pending = 1;
            return i;
        }
    }
    return -1; /* пул полон */
}

/* Проверка: есть ли активный зонд для данного IEEE */
static bool zbee_probe_active_for(const char *ieee, uint8_t ep) {
    for (int i = 0; i < ZBEE_PROBE_POOL_SIZE; i++) {
        if (s_zbee_probe_pool[i].pending &&
            strcmp(s_zbee_probe_pool[i].ieee, ieee) == 0 &&
            s_zbee_probe_pool[i].ep == ep)
            return true;
    }
    return false;
}

/* ── LEARNING_MODE: объявления (полные тела — после mqtt_zigbee_handler) ── */
#define ZBEE_LEARN_TIMEOUT_MS      900000u  /* 15 мин БЕЗ нажатий/данных — окно скользящее:
                                               каждое нажатие кнопки/новые данные
                                               обновляют отсчёт (см. zbee_learn_observe) */
#define ZBEE_LEARN_TOTAL_MAX_MS   7200000u  /* жёсткий потолок всей сессии: 2 часа */
#define ZBEE_LEARN_HEARTBEAT_MS    90000u  /* нет опросов learn/status -> браузер ушёл.
                                              90 сек, а не 60: фоновые вкладки Chrome
                                              тормозят таймеры до 1 опроса/мин, 60 сек
                                              — ровно впритык, будут ложные завершения */
#define ZBEE_LEARN_MAX_OBS      24

/* Причина завершения сессии (end_reason в /api/zigbee/learn/status) */
#define ZBEE_END_NONE       0
#define ZBEE_END_TIMEOUT    1
#define ZBEE_END_STOPPED    2
#define ZBEE_END_HEARTBEAT  3
#define ZBEE_END_SAVED      4

static const char *const k_learn_end_reason[] = {
    "none", "timeout", "stopped", "heartbeat", "saved"
};

typedef struct {
    uint8_t  used;
    uint8_t  source;     // OBS_SOURCE_DATA=0 или OBS_SOURCE_TRIGGER=1
    uint16_t ep;
    uint16_t cluster;
    uint16_t attr;
    int      first_val;
    int      last_val;
    int      obs_min;    // реальный min за всю сессию
    int      obs_max;    // реальный max за всю сессию
    uint8_t  changed;
    char     payload[32]; // для trigger-сообщений ("btn_double")
    uint32_t last_seen_tick; // HAL_GetTick() последнего срабатывания триггера
} ZigbeeLearnObs;

#define OBS_SOURCE_DATA      0
#define OBS_SOURCE_TRIGGER   1

typedef struct {
    char     ieee[17];
    uint32_t started_at;        /* последнее нажатие/данные — скользящее окно 15 мин */
    uint32_t total_started_at;  /* старт сессии — жёсткий потолок 2 часа */
    uint32_t last_poll_tick;    /* последний опрос learn/status|get — пульс браузера */
    uint8_t  active;
    uint8_t  end_reason;
    ZigbeeLearnObs obs[ZBEE_LEARN_MAX_OBS];
} ZigbeeLearnSession;

static ZigbeeLearnSession s_zbee_learn = {0};

/* Обучение активно именно для этого IEEE (без учёта регистра).
 * Нужно Z2M-адаптеру: у только что добавленного слота роль ещё по умолчанию,
 * и без этой проверки действия пульта не доходят до zbee_learn_observe_trigger(). */
bool zbee_learn_is_active_for(const char *ieee) {
    return s_zbee_learn.active &&
           ieee != NULL &&
           strncasecmp(s_zbee_learn.ieee, ieee, 16) == 0;
}

static ZigbeeLearnObs *obs_copy = NULL;  /* DTCM, выделяется в zbee_learn_dtcm_init();
                                            всегда полностью memcpy перед чтением */
static void zbee_learn_start(const char *ieee);
static void zbee_learn_finish(uint8_t reason);
static void zbee_learn_unsub(void);
static void zbee_learn_observe(uint16_t ep, uint16_t cluster, uint16_t attr, int val);
static void zbee_learn_observe_trigger(const char *payload);

static void zbee_learn_dtcm_init(void) {
    obs_copy = dtcm_malloc(sizeof(ZigbeeLearnObs) * ZBEE_LEARN_MAX_OBS);
    if (!obs_copy) {
        printf("[DTCM] FATAL: zagotovka BSS→DTCM allocation failed! used=%u free=%u\r\n",
               (unsigned)dtcm_alloc_get_used(), (unsigned)dtcm_alloc_get_free());
        while (1) { __asm volatile("bkpt #0"); }  /* Останавливаем систему! */
    }
}

/* Финализация одного зонда из пула */
static void zbee_probe_finalize_slot(int slot) {
    ZigbeeProbe *p = &s_zbee_probe_pool[slot];
    if (!p->pending) return;

    int zbi = -1;
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] != '\0' &&
            strcmp(ZigbeeConf[i].zbee_ieee, p->ieee) == 0 &&
            ZigbeeConf[i].zbee_endpoint == p->ep) {
            zbi = i;
            break;
        }
    }
    if (zbi < 0) {
        LOG_Z2M("zbee: PROBE ABORT (device removed) ieee=%s\r\n", p->ieee);
        p->pending = 0;
        return;
    }

    uint8_t flags = ZBEE_CL_ONOFF;
    for (int s = 0; s < ZBEE_PROBE_NUM_STAGES; s++) {
        if (p->sent[s] && p->seen[s]) {
            flags |= zbee_probe_cl_bit[s];
        }
    }

    /* Режим обучения НИКОГДА не запускается автоматически из зонда: сессия
     * должна начинаться только по явному действию пользователя — открытому
     * окну обучения (handle_zigbee_learn_start). Иначе сессия стартует без
     * открытого окна, никто не опрашивает learn/status и heartbeat её гасит. */

    taskENTER_CRITICAL();
    ZigbeeConf[zbi].cluster_flags = flags;
    taskEXIT_CRITICAL();

    extern struct mg_connection * volatile s_conn;
    extern int s_qos;
    if (s_conn && !s_conn->is_closing) {
        for (int s = 0; s < ZBEE_PROBE_NUM_STAGES; s++) {
            if (p->sent[s] && p->seen[s]) {
                struct mg_mqtt_opts sub_opts;
                char sub_topic[80];
                memset(&sub_opts, 0, sizeof(sub_opts));
                snprintf(sub_topic, sizeof(sub_topic), "%s/data/%s/%d/%04X/%04X",
                         get_rxzbtop(), p->ieee, p->ep,
                         zbee_probe_stages[s].cluster,
                         zbee_probe_stages[s].attr);
                sub_opts.topic = mg_str(sub_topic);
                sub_opts.qos = s_qos;
                mg_mqtt_sub(s_conn, &sub_opts);
            }
        }
    }

    LOG_Z2M("zbee: PROBE DONE ieee=%s ep=%d flags=0x%02X\r\n",
            p->ieee, p->ep, flags);

    extern osMessageQueueId_t usbQueueHandle;
    if (usbQueueHandle) {
        uint32_t usbnum = 7;
        xQueueSend(usbQueueHandle, &usbnum, 0);
    }

    p->pending = 0;
}

static void zbee_probe_send_one(const char *ieee, uint8_t ep,
                                 uint16_t cluster, uint16_t attr,
                                 uint8_t *sent_flag) {
    extern osMessageQueueId_t zbeeCmdQueueHandle;
    extern struct mg_connection * volatile s_conn;
    extern int s_qos;

    if (s_conn && !s_conn->is_closing) {
        struct mg_mqtt_opts sub_opts;
        char sub_topic[80];
        memset(&sub_opts, 0, sizeof(sub_opts));
        snprintf(sub_topic, sizeof(sub_topic), "%s/data/%s/%d/%04X/%04X",
                 get_rxzbtop(), ieee, ep, cluster, attr);
        sub_opts.topic = mg_str(sub_topic);
        sub_opts.qos = s_qos;
        mg_mqtt_sub(s_conn, &sub_opts);
    }

    ZbeeCmdMsg_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.topic, sizeof(cmd.topic), "%s/read/%s/%d/%04X/%04X",
             get_rxzbtop(), ieee, ep, cluster, attr);
    strncpy(cmd.payload, "1", sizeof(cmd.payload) - 1);

    if (xQueueSend(zbeeCmdQueueHandle, &cmd, 0) != pdPASS) {
        LOG_Z2M("zbee: PROBE QUEUE FULL topic='%s'\r\n", cmd.topic);
    } else {
        *sent_flag = 1;
    }
}

static void zbee_probe_send_current_stage(ZigbeeProbe *p) {
    if (p->probe_stage >= ZBEE_PROBE_NUM_STAGES) return;
    zbee_probe_send_one(p->ieee, p->ep,
                        zbee_probe_stages[p->probe_stage].cluster,
                        zbee_probe_stages[p->probe_stage].attr,
                        &p->sent[p->probe_stage]);
    p->sent_this_stage = p->sent[p->probe_stage];
}

static void zbee_probe_advance_stage(ZigbeeProbe *p) {
    uint8_t stage = p->probe_stage;
    if (p->sent[stage] && p->seen[stage]) {
        /* OK */
    } else if (p->sent[stage] && !p->seen[stage]) {
        LOG_Z2M("zbee: NO REPLY ieee=%s cl=%04X\r\n",
                p->ieee, zbee_probe_stages[stage].cluster);
    } else {
        LOG_Z2M("zbee: QUEUE FULL ieee=%s cl=%04X\r\n",
                p->ieee, zbee_probe_stages[stage].cluster);
    }

    p->probe_stage++;
    p->retry_count = 0;
    p->sent_this_stage = 0;
    p->stage_started_at = HAL_GetTick();

    if (p->probe_stage >= ZBEE_PROBE_NUM_STAGES) {
        zbee_probe_finalize_slot((int)(p - s_zbee_probe_pool));
        return;
    }
    zbee_probe_send_current_stage(p);
}

static void zbee_probe_subscribe_passive(const char *ieee, uint8_t ep) {
    extern struct mg_connection * volatile s_conn;
    extern int s_qos;
    if (!s_conn || s_conn->is_closing) return;

    struct mg_mqtt_opts sub_opts;
    char subt[80];

    const uint16_t sensor_clusters[] = {
        ZBEE_CLUSTER_TEMP, ZBEE_CLUSTER_HUMIDITY, ZBEE_CLUSTER_OCCUPANCY
    };
    for (size_t k = 0; k < sizeof(sensor_clusters) / sizeof(sensor_clusters[0]); k++) {
        memset(&sub_opts, 0, sizeof(sub_opts));
        snprintf(subt, sizeof(subt), "%s/data/%s/%d/%04X/#",
                 get_rxzbtop(), ieee, ep, sensor_clusters[k]);
        sub_opts.topic = mg_str(subt);
        sub_opts.qos = s_qos;
        mg_mqtt_sub(s_conn, &sub_opts);
    }

    memset(&sub_opts, 0, sizeof(sub_opts));
    snprintf(subt, sizeof(subt), "%s/data/%s/%d/%04X/#",
             get_rxzbtop(), ieee, ep, ZBEE_CLUSTER_MFR);
    sub_opts.topic = mg_str(subt);
    sub_opts.qos = s_qos;
    mg_mqtt_sub(s_conn, &sub_opts);

    memset(&sub_opts, 0, sizeof(sub_opts));
    snprintf(subt, sizeof(subt), "%s/trigger/%s", get_rxzbtop(), ieee);
    sub_opts.topic = mg_str(subt);
    sub_opts.qos = s_qos;
    mg_mqtt_sub(s_conn, &sub_opts);
}

void zbee_probe_check_timeout(void) {
    uint32_t now = HAL_GetTick();
    for (int i = 0; i < ZBEE_PROBE_POOL_SIZE; i++) {
        ZigbeeProbe *p = &s_zbee_probe_pool[i];
        if (!p->pending) continue;
        if (!p->sent_this_stage && p->retry_count < ZBEE_PROBE_MAX_RETRIES) {
            if (now - p->stage_started_at > ZBEE_PROBE_RETRY_DELAY_MS) {
                p->retry_count++;
                zbee_probe_send_current_stage(p);
                p->stage_started_at = now;
            }
            continue;
        }
        if (now - p->stage_started_at > ZBEE_PROBE_TIMEOUT_MS) {
            zbee_probe_advance_stage(p);
        }
    }
}

void SendZigbeeReadProbe(const char *ieee, uint8_t ep) {
    if (zbee_probe_active_for(ieee, ep)) {
        LOG_Z2M("zbee: PROBE SKIP (already active) ieee=%s ep=%d\r\n", ieee, ep);
        return;
    }

    int slot = zbee_probe_alloc(ieee, ep);
    if (slot < 0) {
        LOG_Z2M("zbee: PROBE POOL FULL, dropping ieee=%s ep=%d\r\n", ieee, ep);
        return;
    }

    zbee_probe_subscribe_passive(ieee, ep);

    s_zbee_probe_pool[slot].probe_stage = 0;
    zbee_probe_send_current_stage(&s_zbee_probe_pool[slot]);

    LOG_Z2M("zbee: PROBE START ieee=%s ep=%d stages=%d\r\n",
            ieee, ep, ZBEE_PROBE_NUM_STAGES);
}

void SendZigbeeReadProbeAllEndpoints(const char *ieee) {
    for (uint8_t ep = 1; ep <= 4; ep++) {
        SendZigbeeReadProbe(ieee, ep);
    }
}


/* Forward declarations for multi-EP helpers */
static int find_zbee_slot_by_attr(const char *ieee, uint8_t ep, uint16_t attr_num);
static void clear_ep_subslots(const char *ieee, int parent_slot);
static int alloc_zbee_slot(void);

static int zbee_find_parent_onoff(const char *ieee, int child_slot) {
    int best = -1;
    int best_ep = 256;
    for (int pi = 0; pi < NUMZBEE; pi++) {
        ZigbeeVirtualPin *p = &ZigbeeConf[pi];
        if (pi == child_slot) continue;
        if (p->zbee_ieee[0] == '\0') continue;
        if (strcmp(p->zbee_ieee, ieee) != 0) continue;
        if (p->zbee_endpoint == 0) continue;
        if (!(p->cluster_flags & ZBEE_CL_ONOFF)) continue;
        if (p->zbee_role == ZBEE_ROLE_TRIGGER ||
            p->zbee_role == ZBEE_ROLE_SWITCH  ||
            p->zbee_role == ZBEE_ROLE_SENSOR) continue;
        if ((int)p->zbee_endpoint < best_ep) {
            best_ep = (int)p->zbee_endpoint;
            best = pi;
        }
    }
    return best;
}

static void mqtt_zigbee_handler(const char *topic, const char *payload) {
    struct mg_str body = mg_str_n(payload, strlen(payload));

    /* Parse topic: {rxzbtop}/data/{ieee}/{endpoint}/{cluster}/{attribute} */
    const char prefix[] = "/data/";
    const char *pfx = strstr(topic, prefix);
    if (!pfx) return;
    pfx += strlen(prefix);

    char ieee[18] = {0};
    int ep = 0, cluster = 0, attr = 0;
    if (sscanf(pfx, "%17[^/]/%d/%x/%x", ieee, &ep, &cluster, &attr) != 4) {
        /* {rxzbtop}/data/{ieee}/lqi — штатный периодический топик координатора,
         * не содержит endpoint/кластер; в лог не сыпем */
        size_t tl = strlen(topic);
        if (tl < 4 || strcmp(topic + tl - 4, "/lqi") != 0) {
            LOG_Z2M("zbee: RX topic parse FAIL topic='%s'\r\n", topic);
        }
        return;
    }
    /* Нормализуем IEEE из MQTT к lowercase */
    for (int k = 0; k < 16; k++) {
        if (ieee[k] >= 'A' && ieee[k] <= 'F') ieee[k] += 32;
        if (ieee[k] == '\0') ieee[k] = '0';
    }

    /* Диагностика PIR: сообщения о движении редкие — логируем каждое, чтобы
     * сразу было видно, дошло ли оно и нашёлся ли слот по IEEE. Если строка
     * "RX PIR" есть, а "SENSOR" нет — IEEE в слотах не совпадает (см.
     * slot_found=0) либо EP не совпал (см. "EP MISMATCH"). */
    if (cluster == ZBEE_CLUSTER_OCCUPANCY) {
        int ieee_found = 0;
        for (int k = 0; k < NUMZBEE; k++) {
            if (ZigbeeConf[k].zbee_ieee[0] != '\0' &&
                strcmp(ZigbeeConf[k].zbee_ieee, ieee) == 0) {
                ieee_found = 1;
                break;
            }
        }
        LOG_Z2M("zbee: RX PIR ieee=%s ep=%d cl=%04X attr=%04X slot_found=%d\r\n",
                ieee, ep, cluster, attr, ieee_found);
    }

    /* Наблюдения во время LEARNING_MODE */
    if (s_zbee_learn.active && strcmp(ieee, s_zbee_learn.ieee) == 0) {
        int toklen = 0;
        int offset = mg_json_get(body, "$.data.val", &toklen);
        if (offset >= 0) {
            const char *raw = payload + offset;
            int raw_len = toklen;
            if (raw_len >= 2 && raw[0] == '"' && raw[raw_len - 1] == '"') {
                raw++;
                raw_len -= 2;
            }
            char numbuf[16];
            int copylen = raw_len < (int)sizeof(numbuf) - 1
                        ? raw_len : (int)sizeof(numbuf) - 1;
            memcpy(numbuf, raw, copylen);
            numbuf[copylen] = '\0';
            int lval = atoi(numbuf);
            if (strcasecmp(numbuf, "on") == 0 || strcasecmp(numbuf, "true") == 0) lval = 1;
            zbee_learn_observe((uint16_t)ep, (uint16_t)cluster,
                               (uint16_t)attr, lval);
        }
    }

    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (strcmp(ZigbeeConf[i].zbee_ieee, ieee) != 0) continue;
        /* Для кластера 0xEF00: EP в топике = 1 (физический), EP = attr.
           Сверяем по ep (EP-номер). Для стандартных кластеров: сверяем по zbee_endpoint. */
        if (cluster == ZBEE_CLUSTER_MFR) {
            if (ZigbeeConf[i].ep != (uint16_t)attr) continue;
        } else {
            if (ZigbeeConf[i].zbee_endpoint != (uint8_t)ep) {
                if (ZigbeeConf[i].zbee_endpoint == 0 && ep >= 1) {
                    /* Слот с неинициализированным endpoint (0 — наследие
                     * старой прошивки/обучения): реальный EP берём из любого
                     * data-репорта устройства и сохраняем в zigbee.ini.
                     * Ранее фиксировали только PIR; обобщено на любые
                     * устройства (напр. розетка с ep=0 не управлялась) */
                    ZigbeeConf[i].zbee_endpoint = (uint8_t)ep;
                    LOG_Z2M("zbee: EPFIX slot=%d ep 0 -> %d\r\n", i, ep);
                    extern osMessageQueueId_t usbQueueHandle;
                    uint32_t usbnum = 7; /* zigbee.ini */
                    if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);
                } else {
                    if (cluster == ZBEE_CLUSTER_OCCUPANCY) {
                        LOG_Z2M("zbee: PIR slot=%d ieee match, EP MISMATCH slot_ep=%d msg_ep=%d\r\n",
                                i, ZigbeeConf[i].zbee_endpoint, ep);
                    }
                    continue;
                }
            }
        }

        /* Пассивные кластеры: SENSOR */
        if (cluster == ZBEE_CLUSTER_TEMP ||
            cluster == ZBEE_CLUSTER_HUMIDITY ||
            cluster == ZBEE_CLUSTER_OCCUPANCY) {
            int toklen = 0;
            int offset = mg_json_get(body, "$.data.val", &toklen);
            if (offset < 0) continue;
            const char *raw = payload + offset;
            int raw_len = toklen;
            if (raw_len >= 2 && raw[0] == '"' && raw[raw_len - 1] == '"') {
                raw++;
                raw_len -= 2;
            }
            char numbuf[16];
            int copylen = raw_len < (int)sizeof(numbuf) - 1
                        ? raw_len : (int)sizeof(numbuf) - 1;
            memcpy(numbuf, raw, copylen);
            numbuf[copylen] = '\0';
            int val = atoi(numbuf);
            ZigbeeConf[i].zbee_role       = ZBEE_ROLE_SENSOR;
            ZigbeeConf[i].sensor_cluster  = (uint16_t)cluster;
            ZigbeeConf[i].sensor_last_val = val;
            LOG_Z2M("zbee: SENSOR ieee=%s ep=%d cl=%04X val=%d onoff=%d act='%s'\r\n",
                    ieee, ep, cluster, val, ZigbeeConf[i].onoff, zbee_action_sclick(i));

            /* Security: PIR — срабатывание на движение (val != 0). Многие
             * датчики (напр. Xiaomi RTCGQ01LM) присылают только "движение есть"
             * и никогда val=0, поэтому проверка перехода 0->1 не сработала бы
             * повторно. Ограничение 1 раз/сек ниже (sec_last_trg), действие и
             * MQTT-событие только при onoff и заданном action. */
            if (cluster == ZBEE_CLUSTER_OCCUPANCY) {
                if (val == 0) {
                    LOG_Z2M("zbee: PIR slot=%d val=0 ignored\r\n", i);
                } else {
                    uint32_t now = HAL_GetTick();
                    const char *act = zbee_action_sclick(i);
                    if ((now - ZigbeeConf[i].sec_last_trg) < 1000) {
                        LOG_Z2M("zbee: PIR slot=%d throttled (1/sec)\r\n", i);
                    } else {
                        ZigbeeConf[i].sec_last_trg = now;
                        if (ZigbeeConf[i].onoff && ZigbeeConf[i].sec_send_sms) {
                            sms_alarm_request(ZbeeIdFromIdx(i));
                        }
                        if (!ZigbeeConf[i].onoff) {
                            LOG_Z2M("zbee: PIR slot=%d SKIP onoff=0\r\n", i);
                        } else if (act[0] == '\0' || strcmp(act, "None") == 0) {
                            LOG_Z2M("zbee: PIR slot=%d SKIP action empty pool_idx=%u\r\n",
                                    i, (unsigned)ZigbeeConf[i].action_pool_idx);
                        } else {
                            LOG_Z2M("zbee: PIR slot=%d FIRE act='%s'\r\n", i, act);
                            action_handler((uint16_t)ZbeeIdFromIdx(i), act, "Security action");
                            /* cmd 11 = ZBEE_SECURITY, deviceId = индекс слота */
                            mqtt_queue_send_safe(11, (uint8_t)i, 1, 0);
                        }
                    }
                }
            }
            continue;
        }

        /* Пассивные кластеры: производственный (0xEF00) — обработка EP данных */
        if (cluster == ZBEE_CLUSTER_MFR) {
            uint16_t attr_num = (uint16_t)attr;
            int dp_slot = find_zbee_slot_by_attr(ieee, (uint8_t)ep, attr_num);
            if (dp_slot < 0) {
                dp_slot = i;
            }
            if (dp_slot >= 0) {
                int toklen = 0;
                int offset = mg_json_get(body, "$.data.val", &toklen);
                if (offset >= 0) {
                    const char *raw = payload + offset;
                    int raw_len = toklen;
                    if (raw_len >= 2 && raw[0] == '"' && raw[raw_len - 1] == '"') {
                        raw++;
                        raw_len -= 2;
                    }
                    char numbuf[16];
                    int copylen = raw_len < (int)sizeof(numbuf) - 1
                                ? raw_len : (int)sizeof(numbuf) - 1;
                    memcpy(numbuf, raw, copylen);
                    numbuf[copylen] = '\0';
                    int val = atoi(numbuf);
                    /* Изменение пришло от самого устройства (поворот ручки,
                     * кнопка на корпусе): страницы Zigbee обновляются по
                     * версии среза, пульт - по хешу состояния. */
                    if ((ZigbeeConf[dp_slot].cluster_flags & ZBEE_CL_ONOFF) &&
                        ZigbeeConf[dp_slot].state != ((val != 0) ? 1 : 0)) {
                        mark_slice_dirty(&g_ver_zigbee);
                    }
                    if ((ZigbeeConf[dp_slot].cluster_flags & ZBEE_CL_DIMMER) &&
                        ZigbeeConf[dp_slot].dvalue != val) {
                        mark_slice_dirty(&g_ver_zigbee);
                    }

                    if (ZigbeeConf[dp_slot].cluster_flags & ZBEE_CL_ONOFF) {
                        ZigbeeConf[dp_slot].state = (val != 0) ? 1 : 0;
                    }
                    if (ZigbeeConf[dp_slot].cluster_flags & ZBEE_CL_DIMMER) {
                        ZigbeeConf[dp_slot].dvalue = val;

                        /* Проверяем On/Off: дочерний (dp_slot) и родительский */
                        bool child_on = (ZigbeeConf[dp_slot].cluster_flags & ZBEE_CL_ONOFF)
                                        ? ZigbeeConf[dp_slot].state : true;
                        bool parent_on = true;
                        int parent_pi = zbee_find_parent_onoff(ZigbeeConf[dp_slot].zbee_ieee,
                                                               dp_slot);
                        if (parent_pi >= 0) {
                            parent_on = ZigbeeConf[parent_pi].state;
                        }

                        if (child_on && parent_on) {
                            /* Маппинг dimmer → encoder PWM pin */
                            int mapped = zbee_dimmer_raw_to_pct(&ZigbeeConf[dp_slot], val);
                            int zbee_id = ZbeeIdFromIdx(dp_slot);
                            bool found_encoder = false;
                            bool found_pwm = false;
                            /* PWM без энкодера: привязка zbee_bind_id у самого PWM-пина */
                            bool found_direct = false;
                            for (int d = 0; d < NUMPIN; d++) {
                                if (PinsConf[d].topin == 5 &&
                                    PinsConf[d].zbee_bind_id == (uint16_t)zbee_id) {
                                    found_direct = true;
                                    pwm_set_percent((uint8_t)d, mapped);
                                    LOG_Z2M("dimmer id=%d direct PWM[%d]=%d%%\r\n",
                                           zbee_id, d+1, mapped);
                                }
                            }
                            for (int e = 0; e < NUMPIN; e++) {
                                if (PinsConf[e].topin == 8 &&
                                    PinsConf[e].zbee_bind_id == (uint16_t)zbee_id) {
                                    found_encoder = true;
                                    PinsConf[e].dvalue = mapped;
                                    /* Ищем PWM пин через PinsLinks (как Cron и Encoder task) */
                                    for (int k = 0; k < NUMPINLINKS; k++) {
                                        int link_out = PinsLinks[k].idout;
                                        if (PinsLinks[k].idin == (short)(e + 1) &&
                                            IsPinId(link_out) &&
                                            PinsConf[link_out - 1].topin == 5) {
                                            found_pwm = true;
                                            int pwm_id = link_out;
                                            pwm_set_percent((uint8_t)(pwm_id - 1), mapped);
                                            LOG_Z2M("dimmer id=%d PWM[%d]=%d%%\r\n",
                                                   zbee_id, pwm_id, mapped);
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!found_direct && (!found_encoder || !found_pwm)) {
                                LOG_Z2M("dimmer id=%d err enc=%d pwm=%d\r\n",
                                       zbee_id, found_encoder, found_pwm);
            }
        } else {
                            LOG_Z2M("dimmer id=%d skipped (child=%d parent=%d)\r\n",
                                   ZbeeIdFromIdx(dp_slot), child_on, parent_on);
                        }
                    }
                    if (ZigbeeConf[dp_slot].cluster_flags & ZBEE_CL_COLOR) {
                        ZigbeeConf[dp_slot].color_hex = (uint32_t)val;
                    }
                }
            }

            /* TRIGGER: передаём в vbtn ПРОВЕРЯЯ ТОЛЬКО РОЛЬ (не dp_slot) */
            if (ZigbeeConf[i].zbee_role == ZBEE_ROLE_TRIGGER) {
                zbee_vbtn_mqtt_event(i, payload);
            } else if (ZigbeeConf[i].zbee_role != ZBEE_ROLE_TRIGGER) {
                ZigbeeConf[i].zbee_role = ZBEE_ROLE_MFR;
            }
            continue;
        }

        /* Фиксируем ответ на зонд */
        for (int p = 0; p < ZBEE_PROBE_POOL_SIZE; p++) {
            if (!s_zbee_probe_pool[p].pending) continue;
            if (strcmp(s_zbee_probe_pool[p].ieee, ieee) != 0) continue;
            if (s_zbee_probe_pool[p].ep != (uint8_t)ep) continue;

            int st_off = mg_json_get(body, "$.data.status", NULL);
            bool ok = false;
            if (st_off >= 0) {
                const char *st = payload + st_off;
                if (st[0] == '"' && memcmp(st + 1, "SUCCESS", 7) == 0) ok = true;
            }
            if (!ok && mg_json_get(body, "$.data.val", NULL) >= 0) ok = true;

            if (ok) {
                for (int s = 0; s < ZBEE_PROBE_NUM_STAGES; s++) {
                    if (zbee_probe_stages[s].cluster == (uint16_t)cluster) {
                        s_zbee_probe_pool[p].seen[s] = 1;
                        break;
                    }
                }
            } else {
                LOG_Z2M("zbee: PROBE NACK ieee=%s cl=%d\r\n", ieee, cluster);
            }
            break;
        }

        uint8_t cl_flag = 0;
        if (cluster == 6)     cl_flag = ZBEE_CL_ONOFF;
        else if (cluster == 8)    cl_flag = ZBEE_CL_DIMMER;
        else if (cluster == 768)  cl_flag = ZBEE_CL_COLOR;
        if (!(ZigbeeConf[i].cluster_flags & cl_flag)) continue;

        int toklen = 0;
        int offset = mg_json_get(body, "$.data.val", &toklen);
        if (offset < 0) continue;

        const char *raw = payload + offset;
        int raw_len = toklen;

        if (raw_len >= 2 && raw[0] == '"' && raw[raw_len - 1] == '"') {
            raw++;
            raw_len -= 2;
        }

        LOG_Z2M("zbee[%d] ieee='%s' ep=%d cl=%d val='%.*s'\r\n",
               ZbeeIdFromIdx(i), ZigbeeConf[i].zbee_ieee, ZigbeeConf[i].zbee_endpoint,
               cluster, raw_len, raw);

        taskENTER_CRITICAL();

        if (cluster == 6) {
            if (raw_len == 3 && memcmp(raw, "OFF", 3) == 0) {
                ZigbeeConf[i].state = 0;
                ZigbeeConf[i].dvalue = 0;
            } else if (raw_len == 2 && memcmp(raw, "ON", 2) == 0) {
                ZigbeeConf[i].state = 1;
                ZigbeeConf[i].dvalue = 254;
            }
        } else if (cluster == 8 || cluster == 768) {
            char numbuf[16];
            int copylen = raw_len < (int)sizeof(numbuf) - 1
                        ? raw_len : (int)sizeof(numbuf) - 1;
            memcpy(numbuf, raw, copylen);
            numbuf[copylen] = '\0';
            ZigbeeConf[i].dvalue = atoi(numbuf);

            /* Обновляем привязку encoder при изменении dimmer значения */
            if (cluster == 8) {
                /* Проверяем On/Off: дочерний (i) и родительский */
                bool child_on = (ZigbeeConf[i].cluster_flags & ZBEE_CL_ONOFF)
                                ? ZigbeeConf[i].state : true;
                bool parent_on = true;
                int parent_pi = zbee_find_parent_onoff(ZigbeeConf[i].zbee_ieee, i);
                if (parent_pi >= 0) {
                    parent_on = ZigbeeConf[parent_pi].state;
                }

                if (child_on && parent_on) {
                    int mapped = zbee_dimmer_raw_to_pct(&ZigbeeConf[i], ZigbeeConf[i].dvalue);

                    /* PWM без энкодера: привязка zbee_bind_id у самого PWM-пина */
                    int zbee_id = ZbeeIdFromIdx(i);
                    for (int d = 0; d < NUMPIN; d++) {
                        if (PinsConf[d].topin == 5 &&
                            PinsConf[d].zbee_bind_id == (uint16_t)zbee_id) {
                            pwm_set_percent((uint8_t)d, mapped);
                            LOG_Z2M("dimmer cl8 id=%d direct PWM[%d] = %d%%\r\n",
                                   zbee_id, d+1, mapped);
                        }
                    }

                    /* Ищем привязанный encoder и обновляем его dvalue */
                    for (int e = 0; e < NUMPIN; e++) {
                        if (PinsConf[e].topin == 8 &&
                            PinsConf[e].zbee_bind_id == (uint16_t)zbee_id) {
                            PinsConf[e].dvalue = mapped;
                            uint8_t encb = PinsConf[e].encoderb;
                            if (IsPinId(encb) && PinsConf[encb - 1].topin == 5) {
                                pwm_set_percent((uint8_t)(encb - 1), mapped);
                                LOG_Z2M("dimmer cl8 id=%d -> PWM[%d] = %d%%\r\n",
                                       zbee_id, encb, mapped);
                            }
                        }
                    }
                } else {
                    LOG_Z2M("dimmer cl8 id=%d skipped (child=%d parent=%d)\r\n",
                           ZbeeIdFromIdx(i), child_on, parent_on);
                }
            }
        }

        taskEXIT_CRITICAL();
        return;
    }
}

/* Короткие имена для триггеров шлюза: pt_single/pt_double/pt_long вмещают 11 символов */
/*Короткие имена подобраны так, чтобы ни одно не было подстрокой другого,              */
/* иначе подстрочное сопоставление снова даст ложные срабатывания.                     */
/* Эту проверку нужно повторять, когда добавляете новые имена.                         */
/* Контракт: таблица применяется к КАЖДОМУ входу триггеров (см. ниже                   */
/* zbee_trigger_alias / zbee_payload_find_alias), хранимые в конфиге значения —        */
/* только короткие имена. Payload, не перечисленный здесь, проходит как есть.          */
static const struct { const char *full; const char *shrt; } k_zbee_trigger_alias[] = {
    /* Более длинные имена должны идти ПЕРЕД теми, чьи полные имена
     * являются их подстроками: zbee_payload_find_alias() ищет подстрокой,
     * и "color_temperature_move"/"move_to_hue_and_saturation" иначе
     * перехватят payload "_up"/"_down"/"_stop" и "enhanced_...". */
    { "enhanced_move_to_hue_and_saturation", "enh_hs"    },
    { "color_temperature_move_up",           "ct_mvup"   },
    { "color_temperature_move_down",         "ct_mvdn"   },
    { "color_temperature_move_stop",         "ct_mvstop" },
    { "brightness_move_up",                  "bri_mvup"  },
    { "brightness_move_down",                "bri_mvdn"  },
    { "brightness_stop",                     "bri_stop"  },
    { "brightness_step_up",           "bri_up"   },
    { "brightness_step_down",         "bri_down" },
    { "color_temperature_step_up",    "ct_up"    },
    { "color_temperature_step_down",  "ct_down"  },
    { "color_temperature_move",       "ct_move"  },
    { "brightness_move_to_level",     "bri_set"  },
    { "move_to_hue_and_saturation",   "rgb"      },
};

static const char *zbee_trigger_alias(const char *payload) {
    if (!payload) return payload;
    for (size_t i = 0; i < sizeof(k_zbee_trigger_alias) / sizeof(k_zbee_trigger_alias[0]); i++) {
        if (strcmp(payload, k_zbee_trigger_alias[i].full) == 0) {
            return k_zbee_trigger_alias[i].shrt;
        }
    }
    return payload;
}

/* Поиск полного имени алиаса ВНУТРИ произвольного payload (JSON-обёртка,
 * сырые /data/-топики, лишние символы). Возвращает короткое имя или NULL.
 * Нужно для матчеров, которые сравнивают сохранённое короткое имя с
 * не-нормализованным payload (см. match_payload_word в zbee_vbtn.c). */
const char *zbee_payload_find_alias(const char *payload) {
    if (!payload) return NULL;
    for (size_t i = 0; i < sizeof(k_zbee_trigger_alias) / sizeof(k_zbee_trigger_alias[0]); i++) {
        if (strstr(payload, k_zbee_trigger_alias[i].full) != NULL) {
            return k_zbee_trigger_alias[i].shrt;
        }
    }
    return NULL;
}

/* Максимальная длина фрагмента для payload с учётом вложенности.
 * Матчер ищет сохранённое слово подстрокой в payload. Если payload A целиком
 * входит в payload B (scene_recall_1 внутри scene_recall_10), то уникального
 * окна для A не существует: любая подстрока A есть и в B. На рантайме оба
 * слова совпадут с payload B, поэтому требуется строгий порядок длин:
 * len(A) < len(B). Иначе выбор сведётся к индексу слота, и короткое имя
 * может перехватить событие длинного (например, "btn_click_1" и
 * "btn_click_10": оба слова по 11 символов).
 * Начинаем с естественной длины min(cap-1, |payload|) и уменьшаем длину
 * вложенных payload, пока строгий порядок не выполнится. Короткие имена,
 * для которых контейнер и так длиннее, остаются целиком. */
static int zbee_pt_limit(const char *payload, char (*all)[32], int count,
                         size_t cap) {
    int lim[ZBEE_LEARN_MAX_OBS];
    if (count > ZBEE_LEARN_MAX_OBS) count = ZBEE_LEARN_MAX_OBS;
    size_t maxlen = cap - 1;

    for (int i = 0; i < count; i++) {
        size_t n = strlen(all[i]);
        lim[i] = (int)((n < maxlen) ? n : maxlen);
    }

    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < count; i++) {
            for (int j = 0; j < count; j++) {
                if (i == j) continue;
                if (strlen(all[j]) <= strlen(all[i])) continue;
                if (strstr(all[j], all[i]) == NULL) continue;
                if (lim[i] >= lim[j]) {
                    int nl = lim[j] - 1;
                    if (nl < 1) nl = 1;
                    if (nl < lim[i]) {
                        lim[i] = nl;
                        changed = 1;
                    }
                }
            }
        }
    }

    int idx = -1;
    for (int i = 0; i < count; i++) {
        if (strcmp(all[i], payload) == 0) {
            idx = i;
            break;
        }
    }
    if (idx >= 0) return lim[idx];

    /* payload отсутствует в наборе (на практике не встречается): считаем
     * ограничение от всех контейнеров. */
    size_t n = strlen(payload);
    int limit = (int)((n < maxlen) ? n : maxlen);
    for (int j = 0; j < count; j++) {
        if (strlen(all[j]) > n && strstr(all[j], payload) != NULL) {
            int nl = lim[j] - 1;
            if (nl < 1) nl = 1;
            if (nl < limit) limit = nl;
        }
    }
    return limit;
}

/* Выбор фрагмента payload для pt_single/pt_double/pt_long (вмещают 11 символов).
 * Фрагмент должен входить в ЭТОТ payload и не входить ни в один другой
 * payload, наблюдённый при обучении пульта. Короткие имена хранятся целиком.
 * Порядок попыток: начало, конец, остальные окна слева направо.
 * Если уникального окна нет (например, payload целиком входит в другой),
 * сохраняется конец: длину уже ограничил zbee_pt_limit(), а окончательный
 * выбор между слотами сделает арбитраж на рантайме. */
static void zbee_pt_store(char *dst, size_t cap, const char *payload,
                          char (*all)[32], int count) {
    if (cap == 0) return;
    size_t len = cap - 1;
    size_t n = strlen(payload);

    if (all != NULL && count > 0) {
        int limit = zbee_pt_limit(payload, all, count, cap);
        if (limit < 1) limit = 1;
        if ((size_t)limit < len) len = (size_t)limit;
    }

    if (n <= len) {
        memcpy(dst, payload, n + 1);
        return;
    }

    size_t tries = n - len + 1;
    for (size_t t = 0; t < tries; t++) {
        size_t off = (t == 0) ? 0 : (t == 1) ? n - len : t - 1;
        if (t >= 2 && (off == 0 || off == n - len)) continue;
        char w[32];
        memcpy(w, payload + off, len);
        w[len] = '\0';
        int clash = 0;
        for (int j = 0; j < count; j++) {
            if (strcmp(all[j], payload) == 0) continue;
            /* Контейнеры содержат payload целиком; их слова заведомо длиннее
             * (см. zbee_pt_limit), поэтому окно проверяем только по остальным
             * payload — так выбирается более читаемый и менее конфликтный
             * фрагмент. */
            if (strstr(all[j], payload) != NULL) continue;
            if (strstr(all[j], w) != NULL) {
                clash = 1;
                break;
            }
        }
        if (!clash) {
            memcpy(dst, w, len + 1);
            return;
        }
    }
    memcpy(dst, payload + (n - len), len + 1);
}

/* Миграция сохранённых payload-строк (zigbee.ini) под текущую таблицу алиасов.
 * Конфиги, обученные ДО введения алиасов, хранят полные имена шлюза
 * (напр. "brightness_step_up") и на рантайме не совпадают с нормализованным
 * payload. Точное совпадение заменяем на короткое имя и сохраняем конфиг.
 * Усечённые значения (первые 11 символов длинного имени) надёжно не
 * мигрируют — такие слоты нужно переобучить. */
void zbee_alias_migrate_stored(void) {
    bool any = false;
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        char *fields[5] = {
            ZigbeeConf[i].pt_single,
            ZigbeeConf[i].pt_double,
            ZigbeeConf[i].pt_long,
            ZigbeeConf[i].switch_payload_on,
            ZigbeeConf[i].switch_payload_off,
        };
        const size_t caps[5] = {
            sizeof(ZigbeeConf[i].pt_single),
            sizeof(ZigbeeConf[i].pt_double),
            sizeof(ZigbeeConf[i].pt_long),
            sizeof(ZigbeeConf[i].switch_payload_on),
            sizeof(ZigbeeConf[i].switch_payload_off),
        };
        for (int k = 0; k < 5; k++) {
            char *f = fields[k];
            if (f[0] == '\0') continue;
            const char *s = zbee_trigger_alias(f);
            if (strcmp(s, f) == 0) continue;
            printf("[ZIGBEE] alias migrate slot=%d '%s' -> '%s'\r\n", i, f, s);
            strncpy(f, s, caps[k] - 1);
            f[caps[k] - 1] = '\0';
            any = true;
        }
    }
    if (any) {
        extern osMessageQueueId_t usbQueueHandle;
        uint32_t usbnum = 7; /* zigbee.ini */
        if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);
    }
}

static void mqtt_zigbee_trigger_handler(const char *topic, const char *payload) {
    payload = zbee_trigger_alias(payload);
	const char prefix[] = "/trigger/";
    const char *pfx = strstr(topic, prefix);
    if (!pfx) return;
    pfx += strlen(prefix);

    char ieee[18] = {0};
    strncpy(ieee, pfx, sizeof(ieee) - 1);
    /* Remove trailing / or anything after IEEE */
    char *slash = strchr(ieee, '/');
    if (slash) *slash = '\0';

    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (strcmp(ZigbeeConf[i].zbee_ieee, ieee) != 0) continue;

        for (int q = 0; q < ZBEE_PROBE_POOL_SIZE; q++) {
            if (s_zbee_probe_pool[q].pending &&
                strcmp(s_zbee_probe_pool[q].ieee, ieee) == 0) {
                break;
            }
        }

        if (s_zbee_learn.active && strcmp(ieee, s_zbee_learn.ieee) == 0) {
            /* Learning mode: observe the trigger payload */
            zbee_learn_observe_trigger(payload);
            LOG_Z2M("zbee: LEARN TRIGGER observed ieee=%s payload=%s\r\n",
                    ieee, payload);
        } else if (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH) {
            /* Switch: payload → state → processPins */
            if (ZigbeeConf[i].onoff == 0) {
                LOG_Z2M("zbee: SWITCH id=%d DISABLED (master off)\r\n", ZbeeIdFromIdx(i));
            } else if (ZigbeeConf[i].vbtn_mode == VBTN_MODE_PASSTHROUGH) {
                /* Общий матчер кнопок и выключателей (zbee_vbtn.c): точное имя,
                 * алиас, подстрока только для усечённых старых слов и один
                 * слот-владелец на payload. */
                int is_off = 0;
                if (zbee_switch_match(i, payload, &is_off) &&
                    zbee_trigger_owns_payload(i, payload)) {
                    uint8_t new_state;
                    if (is_off) {
                        new_state = 0;
                    } else if (ZigbeeConf[i].switch_payload_off[0] != '\0') {
                        /* Выключатель с 2 элементами (ON / OFF) -> команда включения */
                        new_state = 1;
                    } else {
                        /* Один payload для переключателя -> тумблер (toggle) */
                        new_state = ZigbeeConf[i].state ? 0 : 1;
                    }
                    ZigbeeConf[i].state = new_state;
                    processPins(ZbeeIdFromIdx(i), new_state);
                    LOG_Z2M("zbee: SWITCH %s id=%d p=%s\r\n",
                            new_state ? "ON" : "OFF", ZbeeIdFromIdx(i), payload);
                }
            } else {
                /* RAW-режим (payload on/off от настенного выключателя):
                 * прямое управление состоянием вместо мёртвой зоны.
                 * click_state_from_payload трактует on/press/1 как 1,
                 * off/release/0 как 0 — та же семантика, что у vbtn RAW. */
                int lv;
                if (strcmp(payload, "on") == 0 || strcmp(payload, "press") == 0 ||
                    strcmp(payload, "1") == 0) {
                    lv = 1;
                } else if (strcmp(payload, "off") == 0 ||
                           strcmp(payload, "release") == 0 ||
                           strcmp(payload, "0") == 0) {
                    lv = 0;
                } else {
                    lv = -1;
                }
                if (lv >= 0) {
                    uint8_t ns = (uint8_t)lv;
                    ZigbeeConf[i].state = ns;
                    processPins(ZbeeIdFromIdx(i), ns);
                    LOG_Z2M("zbee: SWITCH %s RAW id=%d\r\n", ns ? "ON" : "OFF",
                            ZbeeIdFromIdx(i));
                }
                /* прочие RAW-payload (не on/off/press/release) — игнор */
            }
        } else {
            /* Normal mode: delegate to virtual button handler.
             * Логируем только слот, который реально совпал с payload:
             * на одном IEEE у пульта висит до 15 sub-слотов. */
            if (zbee_vbtn_mqtt_event(i, payload))
                LOG_Z2M("zbee: TRIGGER ieee=%s id=%d p=%s\r\n",
                        ieee, ZbeeIdFromIdx(i), payload);
        }
        /* НЕ break — проверяем все слоты с этим IEEE для PASSTHROUGH */
    }
}

static void zbee_learn_start(const char *ieee) {
    extern struct mg_connection * volatile s_conn;
    extern int s_qos;

    memset(&s_zbee_learn, 0, sizeof(s_zbee_learn));
    strncpy(s_zbee_learn.ieee, ieee, sizeof(s_zbee_learn.ieee) - 1);
    s_zbee_learn.started_at = HAL_GetTick();
    s_zbee_learn.total_started_at = s_zbee_learn.started_at;
    s_zbee_learn.last_poll_tick = s_zbee_learn.started_at;
    s_zbee_learn.active = 1;

    if (s_conn && !s_conn->is_closing) {
        struct mg_mqtt_opts sub_opts;
        char subt[80];
        memset(&sub_opts, 0, sizeof(sub_opts));
        snprintf(subt, sizeof(subt), "%s/data/%s/#", get_rxzbtop(), ieee);
        sub_opts.topic = mg_str(subt);
        sub_opts.qos = s_qos;
        mg_mqtt_sub(s_conn, &sub_opts);

        memset(&sub_opts, 0, sizeof(sub_opts));
        snprintf(subt, sizeof(subt), "%s/trigger/%s", get_rxzbtop(), ieee);
        sub_opts.topic = mg_str(subt);
        sub_opts.qos = s_qos;
        mg_mqtt_sub(s_conn, &sub_opts);
    }

    LOG_Z2M("zbee: LEARNING_MODE START ieee=%s\r\n", ieee);
}

static void zbee_learn_observe(uint16_t ep, uint16_t cluster, uint16_t attr, int val) {
    if (!s_zbee_learn.active) return;
    /* Скользящее окно: любая активность устройства продлевает сессию.
       Для пульта со 100 кнопками лимитом является пауза между нажатиями,
       а не общее время обучения (пожилой пользователь, темп нажатий). */
    s_zbee_learn.started_at = HAL_GetTick();

    for (int i = 0; i < ZBEE_LEARN_MAX_OBS; i++) {
        ZigbeeLearnObs *o = &s_zbee_learn.obs[i];
        if (o->used && o->source == OBS_SOURCE_DATA &&
            o->ep == ep && o->cluster == cluster && o->attr == attr) {
            if (val != o->last_val) o->changed = 1;
            o->last_val = val;
            /* Реальный running min/max по всей сессии */
            if (val < o->obs_min) o->obs_min = val;
            if (val > o->obs_max) o->obs_max = val;
            return;
        }
        if (!o->used) {
            o->used = 1;
            o->source = OBS_SOURCE_DATA;
            o->ep = ep; o->cluster = cluster; o->attr = attr;
            o->first_val = val; o->last_val = val; o->changed = 0;
            o->obs_min = val; o->obs_max = val;
            return;
        }
    }
}

static void zbee_learn_observe_trigger(const char *payload) {
    if (!s_zbee_learn.active) return;
    /* Скользящее окно: повторное нажатие тоже продлевает сессию
       (пользователь проверяет уже обученные кнопки) */
    s_zbee_learn.started_at = HAL_GetTick();

    for (int i = 0; i < ZBEE_LEARN_MAX_OBS; i++) {
        ZigbeeLearnObs *o = &s_zbee_learn.obs[i];
        if (o->used && o->source == OBS_SOURCE_TRIGGER &&
            strcmp(o->payload, payload) == 0) {
            /* Обновляем метку времени — фронтенд сам определит повтор,
             * сравнив это значение с предыдущим опросом */
            o->last_seen_tick = HAL_GetTick();
            return;
        }
        if (!o->used) {
            o->used = 1;
            o->source = OBS_SOURCE_TRIGGER;
            o->payload[0] = '\0';
            strncpy(o->payload, payload, sizeof(o->payload) - 1);
            o->payload[sizeof(o->payload) - 1] = '\0';
            o->last_seen_tick = HAL_GetTick();
            return;
        }
    }
}

/* Отписаться от учебных топиков. Нужны только на время сессии:
 * штатная работа устройства обеспечивается подписками по слотам, которые
 * net.c (zb_hub_subscribe_all) восстанавливает при каждом MG_EV_MQTT_OPEN и
 * при изменении конфигурации слотов (zb_hub_sub_poll). Глобального wildcard
 * {rxzbtop}/# больше нет, поэтому постоянный trigger/<ieee> кнопки/выключателя
 * здесь отписывать нельзя. */
static bool zbee_ieee_has_trigger_slot(const char *ieee) {
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (strncasecmp(ZigbeeConf[i].zbee_ieee, ieee, 16) != 0) continue;
        if (ZigbeeConf[i].zbee_role == ZBEE_ROLE_TRIGGER ||
            ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH  ||
            ZigbeeConf[i].zbee_role == ZBEE_ROLE_UNKNOWN) return true; /* UNKNOWN подписан на trigger в net.c */
    }
    return false;
}

static void zbee_learn_unsub(void) {
    extern struct mg_connection * volatile s_conn;
    extern int s_qos;
    if (!s_conn || s_conn->is_closing) return;

    struct mg_mqtt_opts opts;
    char subt[80];

    memset(&opts, 0, sizeof(opts));
    snprintf(subt, sizeof(subt), "%s/data/%s/#", get_rxzbtop(), s_zbee_learn.ieee);
    opts.topic = mg_str(subt);
    opts.qos = s_qos;
    mg_mqtt_unsub(s_conn, &opts);

    if (!zbee_ieee_has_trigger_slot(s_zbee_learn.ieee)) {
        memset(&opts, 0, sizeof(opts));
        snprintf(subt, sizeof(subt), "%s/trigger/%s", get_rxzbtop(), s_zbee_learn.ieee);
        opts.topic = mg_str(subt);
        opts.qos = s_qos;
        mg_mqtt_unsub(s_conn, &opts);
    }
}

static void zbee_learn_finish(uint8_t reason) {
    if (!s_zbee_learn.active) return;
    s_zbee_learn.active = 0;
    s_zbee_learn.end_reason = reason;
    LOG_Z2M("zbee: LEARNING_MODE END ieee=%s reason=%s\r\n",
            s_zbee_learn.ieee, k_learn_end_reason[reason]);
    zbee_learn_unsub();
}

void zbee_learn_check_timeout(void) {
    if (!s_zbee_learn.active) return;
    uint32_t now = HAL_GetTick();
    if (now - s_zbee_learn.total_started_at > ZBEE_LEARN_TOTAL_MAX_MS ||
        now - s_zbee_learn.started_at > ZBEE_LEARN_TIMEOUT_MS) {
        zbee_learn_finish(ZBEE_END_TIMEOUT);
    } else if (now - s_zbee_learn.last_poll_tick > ZBEE_LEARN_HEARTBEAT_MS) {
        zbee_learn_finish(ZBEE_END_HEARTBEAT);
    }
}

/* ── API: LEARNING_MODE эндпоинты ── */

void handle_zigbee_learn_status(struct mg_connection *c, struct mg_http_message *hm) {
    uint32_t remaining = 0;
    if (s_zbee_learn.active) {
        s_zbee_learn.last_poll_tick = HAL_GetTick();  /* пульс браузера */
        uint32_t elapsed = HAL_GetTick() - s_zbee_learn.started_at;
        remaining = (elapsed < ZBEE_LEARN_TIMEOUT_MS)
                  ? (ZBEE_LEARN_TIMEOUT_MS - elapsed) : 0;
    }
    /* ieee отдаётся и после завершения сессии: интерфейс сравнивает его со своим
       ieee и по end_reason атрибутирует причину завершения правильной сессии */
    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"active\":%s,\"ieee\":\"%s\",\"remaining_ms\":%lu,"
                  "\"timeout_ms\":%lu,\"end_reason\":\"%s\"}",
                  s_zbee_learn.active ? "true" : "false",
                  s_zbee_learn.ieee,
                  (unsigned long)remaining,
                  (unsigned long)ZBEE_LEARN_TIMEOUT_MS,
                  k_learn_end_reason[s_zbee_learn.end_reason]);
}

void handle_zigbee_learn_get(struct mg_connection *c, struct mg_http_message *hm) {
    char *body = (char *)dtcm_zbee_body;
    int off = 0;
    int safe_limit = (int)DTCM_BUF_ZBEE_BODY - 128;

    if (s_zbee_learn.active) s_zbee_learn.last_poll_tick = HAL_GetTick();

    char ieee_copy[18] = {0};
    uint8_t active_copy;
    uint32_t started_copy;

    taskENTER_CRITICAL();
    memcpy(obs_copy, s_zbee_learn.obs, sizeof(ZigbeeLearnObs) * ZBEE_LEARN_MAX_OBS);
    strncpy(ieee_copy, s_zbee_learn.ieee, sizeof(ieee_copy) - 1);
    active_copy = s_zbee_learn.active;
    started_copy = s_zbee_learn.started_at;
    taskEXIT_CRITICAL();

    off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off, "{\"active\":%s,",
                     active_copy ? "true" : "false");

    if (active_copy) {
        uint32_t elapsed = HAL_GetTick() - started_copy;
        uint32_t rem = (elapsed < ZBEE_LEARN_TIMEOUT_MS)
                     ? (ZBEE_LEARN_TIMEOUT_MS - elapsed) : 0;
        off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off,
                         "\"ieee\":\"%s\",\"remaining_ms\":%lu,",
                         ieee_copy, (unsigned long)rem);
    } else {
        off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off,
                         "\"ieee\":null,\"remaining_ms\":0,");
    }

    off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off, "\"observations\":[");

    uint8_t first = 1;
    for (int i = 0; i < ZBEE_LEARN_MAX_OBS; i++) {
        ZigbeeLearnObs *o = &obs_copy[i];
        if (!o->used) continue;
        if (off >= safe_limit) break;

        if (!first) body[off++] = ',';
        first = 0;

        if (o->source == OBS_SOURCE_TRIGGER) {
            /* payload приходит из MQTT как есть: экранируем, иначе кавычка в нём ломает JSON
               (32 байта * 6 + 1 = 193 байта) */
            char esc_payload[200];
            json_escape_str(esc_payload, o->payload, sizeof(esc_payload));
            off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off,
                             "{\"source\":\"trigger\",\"payload\":\"%s\",\"last_seen_tick\":%lu}",
                             esc_payload, (unsigned long)o->last_seen_tick);
        } else {
            const char *cl_name = "Unknown";
            switch (o->cluster) {
                case 0x0006: cl_name = "OnOff"; break;
                case 0x0008: cl_name = "Dimmer"; break;
                case 0x0300: cl_name = "Color"; break;
                case 0x0102: cl_name = "Cover"; break;
                case 0x0201: cl_name = "Thermostat"; break;
                case 0x0101: cl_name = "Lock"; break;
                case 0x0402: cl_name = "Temperature"; break;
                case 0x0405: cl_name = "Humidity"; break;
                case 0x0406: cl_name = "Occupancy"; break;
                case 0xEF00: cl_name = "EP"; break;
            }
            const char *pn = (o->cluster == 0xEF00 && z2m_enabled())
                           ? z2m_prop_name(o->attr) : NULL;
            /* tprop: имя поля для триггера (кнопка/выключатель по смене значения) */
            const char *trn = pn ? pn
                            : ((o->cluster == 0x0006 && z2m_enabled()) ? "state" : NULL);
            off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off,
                             "{\"source\":\"data\",\"ep\":%d,\"cluster\":\"0x%04X\","
                             "\"cluster_name\":\"%s\",\"attr\":\"0x%04X\",\"prop\":\"%s\","
                             "\"tprop\":\"%s\","
                             "\"first_val\":%d,\"last_val\":%d,\"obs_min\":%d,\"obs_max\":%d,\"changed\":%s}",
                             o->ep, o->cluster, cl_name, o->attr, pn ? pn : "",
                             trn ? trn : "",
                             o->first_val, o->last_val, o->obs_min, o->obs_max,
                             o->changed ? "true" : "false");
        }
    }

    if (off < 0 || off >= safe_limit) {
        mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                      "{\"status\":false,\"message\":\"Buffer overflow\"}");
        return;
    }
    off += snprintf(body + off, DTCM_BUF_ZBEE_BODY - off, "]}");

    mg_http_reply(c, 200, "Content-Type: application/json\r\n", "%s", body);
}

/* Найти слот по IEEE + endpoint + attribute */
static int find_zbee_slot_by_attr(const char *ieee, uint8_t ep, uint16_t attr_num) {
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (strcmp(ZigbeeConf[i].zbee_ieee, ieee) == 0 &&
            ZigbeeConf[i].zbee_endpoint == ep &&
            ZigbeeConf[i].ep == attr_num) {
            return i;
        }
    }
    return -1;
}

/* Очистить все multi-EP sub-slots для данного IEEE, кроме родителя */
static void clear_ep_subslots(const char *ieee, int parent_slot) {
    for (int i = 0; i < NUMZBEE; i++) {
        if (i == parent_slot) continue;
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (strcmp(ZigbeeConf[i].zbee_ieee, ieee) == 0) {
            /* См. комментарий в handle_button_set / Шаг 3 выше: memset обнуляет
             * action_pool_idx в 0, а не в ACTION_POOL_IDX_NONE — освобождаем
             * старую запись пула и явно сбрасываем индекс, иначе слот-сирота
             * молча "делит" ZigbeeActionPoolArr[0] со следующим устройством. */
            if (ZigbeeConf[i].action_pool_idx < NUMACTIONPOOL) {
                zbee_action_free(ZigbeeConf[i].action_pool_idx);
            }
            memset(&ZigbeeConf[i], 0, sizeof(ZigbeeConf[i]));
            ZigbeeConf[i].action_pool_idx = ACTION_POOL_IDX_NONE;
        }
    }
}

/* Аллоцировать свободный слот */
static int alloc_zbee_slot(void) {
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') return i;
    }
    return -1;
}

/* ── Сохранение старых имён (Info) при повторном обучении ──
 * Шаг 0.5 (удаление дублей) и memset слотов в Шагах 2/3 уничтожают
 * zbee_label вместе с остальными полями. Чтобы пустое поле "Название"
 * в окне обучения не стирало прежнее имя (видимое в Zigbee Devices
 * и Select pin), перед любой очисткой снимаем копию имён всех слотов
 * этого IEEE — по ключу ep (номер gang-канала или DP для multi-EP) —
 * плюс отдельно имя головного слота (у него ep может быть 0 до
 * первого обучения). */
#define ZBEE_LEARN_OLD_MAX 24
typedef struct {
    uint16_t ep;
    char     label[30];   /* = sizeof(zbee_label) */
} ZbeeLearnOldLabel;
static ZbeeLearnOldLabel s_learn_old_labels[ZBEE_LEARN_OLD_MAX];
static int               s_learn_old_count = 0;
static char              s_learn_head_label[30];

/* Case-insensitive сравнение 16-символьного padded IEEE слота с искомым */
static int learn_ieee_match(const char *slot_ieee, const char *want) {
    for (int k = 0; k < 16; k++) {
        char a = slot_ieee[k];
        char b = want[k];
        if (a >= 'A' && a <= 'F') a += 32;
        if (b >= 'A' && b <= 'F') b += 32;
        if (a == '\0') a = '0';
        if (b == '\0') b = '0';
        if (a != b) return 0;
    }
    return 1;
}

static void learn_snapshot_labels(const char *ieee_padded, int head_idx) {
    s_learn_old_count = 0;
    s_learn_head_label[0] = '\0';
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (!learn_ieee_match(ZigbeeConf[i].zbee_ieee, ieee_padded)) continue;
        if (i == head_idx) {
            strncpy(s_learn_head_label, ZigbeeConf[i].zbee_label,
                    sizeof(s_learn_head_label) - 1);
            s_learn_head_label[sizeof(s_learn_head_label) - 1] = '\0';
        }
        if (!ZigbeeConf[i].zbee_label[0]) continue;
        if (s_learn_old_count >= ZBEE_LEARN_OLD_MAX) continue;
        int dup = 0;
        for (int j = 0; j < s_learn_old_count; j++) {
            if (s_learn_old_labels[j].ep == ZigbeeConf[i].ep) { dup = 1; break; }
        }
        if (dup) continue;
        s_learn_old_labels[s_learn_old_count].ep = ZigbeeConf[i].ep;
        strncpy(s_learn_old_labels[s_learn_old_count].label,
                ZigbeeConf[i].zbee_label,
                sizeof(s_learn_old_labels[s_learn_old_count].label) - 1);
        s_learn_old_labels[s_learn_old_count].label[
                sizeof(s_learn_old_labels[s_learn_old_count].label) - 1] = '\0';
        s_learn_old_count++;
    }
}

/* Прежнее имя слота с данным ep (NULL — имени не было) */
static const char *learn_old_label(uint16_t ep) {
    for (int j = 0; j < s_learn_old_count; j++) {
        if (s_learn_old_labels[j].ep == ep) return s_learn_old_labels[j].label;
    }
    return NULL;
}

/* Инициализировать действия слота значениями по умолчанию ("None").
 * Пустая строка в vbtn_execute() тоже пропускается, но "None" единообразно
 * показывается в UI (ModalButton) и в RAW-ветке обучения. */
static void zbee_action_init_none(uint8_t idx) {
    if (idx >= NUMACTIONPOOL) return;
    if (!ZigbeeActionPoolArr[idx].sclick[0])
        strncpy(ZigbeeActionPoolArr[idx].sclick, "None",
                sizeof(ZigbeeActionPoolArr[idx].sclick) - 1);
    if (!ZigbeeActionPoolArr[idx].dclick[0])
        strncpy(ZigbeeActionPoolArr[idx].dclick, "None",
                sizeof(ZigbeeActionPoolArr[idx].dclick) - 1);
    if (!ZigbeeActionPoolArr[idx].lpress[0])
        strncpy(ZigbeeActionPoolArr[idx].lpress, "None",
                sizeof(ZigbeeActionPoolArr[idx].lpress) - 1);
}

/* Новый суб-слот того же устройства: очистка + наследование IEEE/endpoint.
 * onoff наследует вызывающий код: в SWITCH суб-слоты остаются выключенными
 * (memset), в BUTTON — включаются вместе с головным слотом. */
static void zbee_learn_init_subslot(int nz, int src) {
    memset(&ZigbeeConf[nz], 0, sizeof(ZigbeeConf[nz]));
    ZigbeeConf[nz].action_pool_idx = ACTION_POOL_IDX_NONE;
    strncpy(ZigbeeConf[nz].zbee_ieee, ZigbeeConf[src].zbee_ieee,
            sizeof(ZigbeeConf[nz].zbee_ieee) - 1);
    ZigbeeConf[nz].zbee_ieee[16] = '\0';
    ZigbeeConf[nz].zbee_endpoint = ZigbeeConf[src].zbee_endpoint;
    ZigbeeConf[nz].topin = 11;
}

void handle_zigbee_learn_label(struct mg_connection *c, struct mg_http_message *hm) {
    /* Тело разбирается прямо из буфера приёма. Копия в dtcm_zbee_raw (2048 байт) обрезала
       тело длиннее 2047 байт: 16 наблюдений с именами и ролями дают около 3 КБ, и роли
       последних строк молча терялись. Лимит тела (8192) проверяет net.c. */
    struct mg_str json = hm->body;

    if (s_zbee_learn.ieee[0] == '\0') {
        mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                      "{\"status\":false,\"message\":\"No learning session data\"}");
        return;
    }

    char *ieee = mg_json_get_str(json, "$.ieee");
    if (!ieee || strcmp(ieee, s_zbee_learn.ieee) != 0) {
        mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                      "{\"status\":false,\"message\":\"IEEE mismatch\"}");
        if (ieee) mg_free(ieee);
        return;
    }
    mg_free(ieee);

    /* ── Шаг 0: Найти ВСЕ существующие слоты с этим IEEE ── */
    /* Приводим искомый IEEE к нижнему регистру + padding нулями */
    char learn_ieee_lower[17];
    memset(learn_ieee_lower, '0', 16);
    learn_ieee_lower[16] = '\0';
    int len = strlen(s_zbee_learn.ieee);
    if (len > 16) len = 16;
    for (int k = 0; k < len; k++) {
        char c = s_zbee_learn.ieee[k];
        if (c >= 'A' && c <= 'F') c += 32;
        learn_ieee_lower[k] = c;
    }
    
    /* Case-insensitive поиск по всему массиву: предпочитаем слот с ep == 0
     * (головной), иначе первый попавшийся */
    int zbi = -1, zbi_any = -1;
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (!learn_ieee_match(ZigbeeConf[i].zbee_ieee, learn_ieee_lower)) continue;
        if (zbi_any < 0) zbi_any = i;
        if (ZigbeeConf[i].ep == 0) {
            zbi = i;
            break;
        }
    }
    if (zbi < 0) zbi = zbi_any;
    if (zbi < 0) {
        zbi = alloc_zbee_slot();
        if (zbi < 0) {
            mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                          "{\"status\":false,\"message\":\"No free slot\"}");
            return;
        }
        /* Страховка: alloc_zbee_slot() считает слот свободным только по
         * zbee_ieee[0]=='\0' и не трогает action_pool_idx. Если этот слот
         * ранее принадлежал другому (уже удалённому) устройству и его
         * action_pool_idx случайно остался не сброшенным в ACTION_POOL_IDX_NONE,
         * новое устройство молча унаследовало бы чужой ZigbeeActionPoolArr[idx]
         * и делило бы с ним SINGLE/DOUBLE/LONG CLICK. Явно освобождаем и
         * сбрасываем на всякий случай. */
        if (ZigbeeConf[zbi].action_pool_idx < NUMACTIONPOOL) {
            zbee_action_free(ZigbeeConf[zbi].action_pool_idx);
        }
        ZigbeeConf[zbi].action_pool_idx = ACTION_POOL_IDX_NONE;
        strncpy(ZigbeeConf[zbi].zbee_ieee, learn_ieee_lower, 16);
        ZigbeeConf[zbi].zbee_ieee[16] = '\0';
        ZigbeeConf[zbi].zbee_endpoint = 1;
    } else {
        /* Нормализуем существующий слот к lowercase + padding */
        for (int k = 0; k < 16; k++) {
            if (ZigbeeConf[zbi].zbee_ieee[k] >= 'A' && ZigbeeConf[zbi].zbee_ieee[k] <= 'F')
                ZigbeeConf[zbi].zbee_ieee[k] += 32;
            if (ZigbeeConf[zbi].zbee_ieee[k] == '\0')
                ZigbeeConf[zbi].zbee_ieee[k] = '0';
        }
    }
    /* Всегда устанавливаем topin=11 для Zigbee устройства */
    ZigbeeConf[zbi].topin = 11;

    /* Снимок старых имён ДО удаления дублей и memset слотов: пустое поле
     * "Название" не должно затирать прежние подписи (Info) */
    learn_snapshot_labels(learn_ieee_lower, zbi);

    /* ── Шаг 0.5: Удалить ВСЕ старые дубли с тем же IEEE, кроме головного ── */
    for (int i = 0; i < NUMZBEE; i++) {
        if (i == zbi) continue;
        if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
        if (!learn_ieee_match(ZigbeeConf[i].zbee_ieee, learn_ieee_lower)) continue;
        /* Тот же паттерн: освобождаем старую запись пула и явно сбрасываем
         * action_pool_idx в ACTION_POOL_IDX_NONE, чтобы этот "сиротский"
         * слот не унаследовал/не расшарил чужой ZigbeeActionPoolArr[0]
         * при следующем alloc_zbee_slot(). */
        if (ZigbeeConf[i].action_pool_idx < NUMACTIONPOOL) {
            zbee_action_free(ZigbeeConf[i].action_pool_idx);
        }
        memset(&ZigbeeConf[i], 0, sizeof(ZigbeeVirtualPin));
        ZigbeeConf[i].action_pool_idx = ACTION_POOL_IDX_NONE;
    }

    /* ── Шаг 1: Парсим все labels ── */
    uint8_t normal_flags = 0;
    int has_brightness = 0, has_color = 0;
    int has_sensor = 0, has_trigger = 0, has_ep = 0;
    int has_cover = 0, has_thermo = 0, has_lock = 0;
    int has_switch = 0;
    int has_pir = 0;
    int pir_changed = 0;

    char trigger_payloads[ZBEE_LEARN_MAX_OBS][32];
    char trigger_names[ZBEE_LEARN_MAX_OBS][30];
    char trigger_click_types[ZBEE_LEARN_MAX_OBS][8];
    int trigger_switch_value[ZBEE_LEARN_MAX_OBS];
    for (int tsv = 0; tsv < ZBEE_LEARN_MAX_OBS; tsv++) trigger_switch_value[tsv] = -1;
    uint8_t trigger_is_btn[ZBEE_LEARN_MAX_OBS] = {0};   /* 1 = payload относится к кнопке */
    int  trigger_count = 0;

    /* Для мульти-EP: собираем EP labels во временный массив */
    typedef struct {
        int  dp;
        int  role_flag;   /* ZBEE_CL_ONOFF / ZBEE_CL_DIMMER / ZBEE_CL_COLOR */
        int  is_button;   /* 1 если это кнопка (trigger), 0 иначе */
        char label[30];
        long raw_min;     /* ручная коррекция диапазона */
        long raw_max;
    } EPEntry;
    EPEntry ep_entries[8];
    int ep_count = 0;

    /* Ручная коррекция диапазона от фронта */
    long user_raw_min = -1, user_raw_max = -1;

    int label_count = 0;
    uint8_t is_dim_obs[ZBEE_LEARN_MAX_OBS] = {0};
    for (int li = 0; li < ZBEE_LEARN_MAX_OBS; li++) {
        char path_role[32], path_dp[32], path_tp[48], path_label[48];
        snprintf(path_role, sizeof(path_role), "$.labels[%d].role", li);
        snprintf(path_dp, sizeof(path_dp), "$.labels[%d].ep", li);
        snprintf(path_tp, sizeof(path_tp), "$.labels[%d].trigger_payload", li);
        snprintf(path_label, sizeof(path_label), "$.labels[%d].label", li);

        char *role_str = mg_json_get_str(json, path_role);
        if (!role_str) break;
        label_count++;

        char *label_str = mg_json_get_str(json, path_label);
        int ep = (int)mg_json_get_long(json, path_dp, 0);

        int role_flag = 0;
        if (strcmp(role_str, "onoff") == 0) {
            role_flag = ZBEE_CL_ONOFF;
            normal_flags |= ZBEE_CL_ONOFF;
            if (ep > 0) ZigbeeConf[zbi].ep_onoff = (uint16_t)ep;
        } else if (strcmp(role_str, "brightness") == 0 ||
                   strcmp(role_str, "dimmer") == 0) {
            role_flag = ZBEE_CL_DIMMER;
            normal_flags |= ZBEE_CL_DIMMER;
            has_brightness = 1;
            is_dim_obs[li] = 1;
            if (ep > 0) ZigbeeConf[zbi].ep_brightness = (uint16_t)ep;
            /* Ручная коррекция диапазона от фронта */
            char path_rmin[48], path_rmax[48];
            snprintf(path_rmin, sizeof(path_rmin), "$.labels[%d].raw_min", li);
            snprintf(path_rmax, sizeof(path_rmax), "$.labels[%d].raw_max", li);
            long rmin = mg_json_get_long(json, path_rmin, -1);
            long rmax = mg_json_get_long(json, path_rmax, -1);
            if (rmin >= 0 && rmax > rmin) {
                user_raw_min = rmin;
                user_raw_max = rmax;
            }
        } else if (strcmp(role_str, "color") == 0) {
            role_flag = ZBEE_CL_COLOR;
            normal_flags |= ZBEE_CL_COLOR;
            has_color = 1;
            if (ep > 0) ZigbeeConf[zbi].ep_color = (uint16_t)ep;
        } else if (strcmp(role_str, "cover") == 0) {
            normal_flags |= ZBEE_CL_COVER;
            has_cover = 1;
        } else if (strcmp(role_str, "thermostat") == 0) {
            normal_flags |= ZBEE_CL_THERMO;
            has_thermo = 1;
        } else if (strcmp(role_str, "lock") == 0) {
            normal_flags |= ZBEE_CL_LOCK;
            has_lock = 1;
        } else if (strcmp(role_str, "temperature") == 0 ||
                   strcmp(role_str, "humidity") == 0 ||
                   strcmp(role_str, "occupancy") == 0) {
            has_sensor = 1;
            if (strcmp(role_str, "occupancy") == 0) has_pir = 1;
        } else if (strcmp(role_str, "button") == 0) {
            has_trigger = 1;
            char *tp = mg_json_get_str(json, path_tp);
            if (tp && trigger_count < ZBEE_LEARN_MAX_OBS) {
                strncpy(trigger_payloads[trigger_count], tp, 31);
                trigger_payloads[trigger_count][31] = '\0';
                trigger_names[trigger_count][0] = '\0';
                if (label_str && label_str[0]) {
                    strncpy(trigger_names[trigger_count], label_str, 29);
                    trigger_names[trigger_count][29] = '\0';
                }
                trigger_is_btn[trigger_count] = 1;
                /* Parse click_type: "single", "double", "long" */
                char path_ct[48];
                snprintf(path_ct, sizeof(path_ct), "$.labels[%d].click_type", li);
                char *ct = mg_json_get_str(json, path_ct);
                if (ct) {
                    strncpy(trigger_click_types[trigger_count], ct, 7);
                    trigger_click_types[trigger_count][7] = '\0';
                    mg_free(ct);
                } else {
                    strncpy(trigger_click_types[trigger_count], "single", 7);
                }
                trigger_count++;
            }
            mg_free(tp);
        } else if (strcmp(role_str, "switch") == 0) {
            has_switch = 1;
            char *tp = mg_json_get_str(json, path_tp);
            if (tp && trigger_count < ZBEE_LEARN_MAX_OBS) {
                strncpy(trigger_payloads[trigger_count], tp, 31);
                trigger_payloads[trigger_count][31] = '\0';
                trigger_names[trigger_count][0] = '\0';
                if (label_str && label_str[0]) {
                    strncpy(trigger_names[trigger_count], label_str, 29);
                    trigger_names[trigger_count][29] = '\0';
                }

                /* Явное значение ON/OFF, заданное пользователем в UI */
                char path_sv[48];
                snprintf(path_sv, sizeof(path_sv), "$.labels[%d].switch_value", li);
                trigger_switch_value[trigger_count] = (int)mg_json_get_long(json, path_sv, -1);

                trigger_count++;
            }
            mg_free(tp);
        } else if (strcmp(role_str, "ep") == 0) {
            has_ep = 1;
        }

        /* Собираем EP entries для мульти-EP слотов.
         * Роли сенсоров (temperature/humidity/occupancy) в EP-слоты не собираем:
         * они настраивают головной слот (SENSOR + PIR override=7). Иначе датчик
         * с ep>0 уходил бы в multi-EP ветку и PIR-тип не применялся. */
        int is_sensor_role = (strcmp(role_str, "temperature") == 0 ||
                              strcmp(role_str, "humidity") == 0 ||
                              strcmp(role_str, "occupancy") == 0);
        if (ep > 0 && strcmp(role_str, "ignore") != 0 && !is_sensor_role &&
            ep_count < 8) {
            ep_entries[ep_count].dp = ep;
            /* Для "button" используем ZBEE_CL_ONOFF как базовый флаг */
            ep_entries[ep_count].role_flag = role_flag ? role_flag : ZBEE_CL_ONOFF;
            ep_entries[ep_count].is_button = (strcmp(role_str, "button") == 0);
            ep_entries[ep_count].label[0] = '\0';
            if (label_str && label_str[0]) {
                strncpy(ep_entries[ep_count].label, label_str, 29);
                ep_entries[ep_count].label[29] = '\0';
            }
            ep_count++;
        }

        /* Обычные (не multi-EP) labels: имя в головной слот */
        if (label_str && label_str[0] &&
        	(ep == 0 || is_sensor_role) &&
            strcmp(role_str, "button") != 0 &&
            strcmp(role_str, "switch") != 0 &&
            strcmp(role_str, "ignore") != 0) {
            strncpy(ZigbeeConf[zbi].zbee_label, label_str,
                    sizeof(ZigbeeConf[zbi].zbee_label) - 1);
            ZigbeeConf[zbi].zbee_label[sizeof(ZigbeeConf[zbi].zbee_label) - 1] = '\0';
        }

        mg_free(label_str);
        mg_free(role_str);
    }

    /* ── Шаг 1.5: Автоопределение диапазона dimmer из наблюдений ── */
    if (has_brightness) {
        uint16_t dmin = 0xFFFF, dmax = 0;
        uint16_t dim_cluster = 0x0008;  // Zigbee Level Control default
        uint8_t  dim_attr = 0x0000;     // CurrentLevel default

        for (int oi = 0; oi < ZBEE_LEARN_MAX_OBS; oi++) {
            if (s_zbee_learn.obs[oi].used == 0) continue;
            if (!is_dim_obs[oi]) continue;
            /* Ищем наблюдения с role=brightness или role=dimmer */
            char obs_path_role[48];
            snprintf(obs_path_role, sizeof(obs_path_role), "obs[%d].role", oi);

            /* Используем реальный running min/max, а не только first/last */
            if (s_zbee_learn.obs[oi].obs_min < s_zbee_learn.obs[oi].obs_max) {
                uint16_t vmin = (uint16_t)s_zbee_learn.obs[oi].obs_min;
                uint16_t vmax = (uint16_t)s_zbee_learn.obs[oi].obs_max;
                if (vmin < dmin) dmin = vmin;
                if (vmax > dmax) dmax = vmax;
            } else if (s_zbee_learn.obs[oi].first_val > 0 || s_zbee_learn.obs[oi].last_val > 0) {
                /* Fallback: если obs_min/max ещё не обновлены (одно значение) */
                uint16_t v1 = (uint16_t)s_zbee_learn.obs[oi].first_val;
                uint16_t v2 = (uint16_t)s_zbee_learn.obs[oi].last_val;
                if (v1 < dmin) dmin = v1;
                if (v2 > dmax) dmax = v2;
                if (v1 > dmax) dmax = v1;
                if (v2 < dmin) dmin = v2;
            }

            /* Определяем cluster и attr из наблюдения */
            if (s_zbee_learn.obs[oi].cluster == 0x0008) {
                dim_cluster = 0x0008;
                dim_attr = 0x0000;
            } else if (s_zbee_learn.obs[oi].cluster == 0xEF00) {
                /* Производственный EP — cluster 0xEF00, attr = EP number */
                dim_cluster = 0xEF00;
                dim_attr = (uint8_t)s_zbee_learn.obs[oi].attr;
            }
        }

        /* Если диапазон определён — сохраняем в ZigbeeConf */
        /* Приоритет: ручная коррекция от фронта > автоматическое определение */
        if (user_raw_min >= 0 && user_raw_max > user_raw_min) {
            ZigbeeConf[zbi].dimmer_min = (uint16_t)user_raw_min;
            ZigbeeConf[zbi].dimmer_max = (uint16_t)user_raw_max;
            ZigbeeConf[zbi].dimmer_cluster = dim_cluster;
            ZigbeeConf[zbi].dimmer_attr = dim_attr;
            LOG_Z2M("zbee: LEARN DIMMER user range %u-%u cluster=0x%04X attr=0x%02X\r\n",
                    (unsigned)user_raw_min, (unsigned)user_raw_max, dim_cluster, dim_attr);
        } else if (dmin < dmax && dmin != 0xFFFF) {
            ZigbeeConf[zbi].dimmer_min = dmin;
            ZigbeeConf[zbi].dimmer_max = dmax;
            ZigbeeConf[zbi].dimmer_cluster = dim_cluster;
            ZigbeeConf[zbi].dimmer_attr = dim_attr;
            LOG_Z2M("zbee: LEARN DIMMER range %u-%u cluster=0x%04X attr=0x%02X\r\n",
                    dmin, dmax, dim_cluster, dim_attr);
        } else {
            /* Fallback: Zigbee 3.0 Level Control default */
            ZigbeeConf[zbi].dimmer_min = 1;
            ZigbeeConf[zbi].dimmer_max = 254;
            ZigbeeConf[zbi].dimmer_cluster = 0x0008;
            ZigbeeConf[zbi].dimmer_attr = 0x0000;
            LOG_Z2M("zbee: LEARN DIMMER fallback 1-254 (no observations)\r\n");
        }
    }

    /* ── Шаг 2: Кнопки → сохраняем прямо в ZigbeeConf[zbi] ── */

    /* Очищаем старый action pool. Для PIR действие Security лежит в этом же
     * пуле (ZigbeeActionPoolArr[..].sclick), поэтому его не трогаем. */
    if (!has_pir) {
      if (ZigbeeConf[zbi].action_pool_idx < NUMACTIONPOOL) {
        zbee_action_free(ZigbeeConf[zbi].action_pool_idx);
      }
      ZigbeeConf[zbi].action_pool_idx = ACTION_POOL_IDX_NONE;
    }
    ZigbeeConf[zbi].pt_single[0] = '\0';
    ZigbeeConf[zbi].pt_double[0] = '\0';
    ZigbeeConf[zbi].pt_long[0] = '\0';
    ZigbeeConf[zbi].vbtn_mode = VBTN_MODE_RAW;

    if (trigger_count > 0 &&
        (trigger_count <= 3 || (has_switch && !is_raw_payload(trigger_payloads[0])))) {
        /* Определяем тип payloads: RAW или PASSTHROUGH */
        int is_passthrough = 0;
        if (trigger_payloads[0][0]) {
            is_passthrough = !is_raw_payload(trigger_payloads[0]);
        }

        /* Пульт с отдельными кнопками on/off: пользователь дал разным payload
         * разные имена. Это разные физические кнопки, а не нажатие/отпускание
         * одной, поэтому каждая получает свой слот в режиме PASSTHROUGH. */
        if (!is_passthrough && !has_switch) {
            int nbtn = 0, names_differ = 0, first_btn = -1;
            for (int k = 0; k < trigger_count; k++) {
                if (!trigger_is_btn[k]) continue;
                nbtn++;
                if (first_btn < 0) { first_btn = k; continue; }
                if (trigger_names[k][0] && trigger_names[first_btn][0] &&
                    strcmp(trigger_names[k], trigger_names[first_btn]) != 0 &&
                    strcmp(trigger_payloads[k], trigger_payloads[first_btn]) != 0) {
                    names_differ = 1;
                }
            }
            if (nbtn >= 2 && names_differ) is_passthrough = 1;
        }

        if (is_passthrough) {
            if (has_switch) {
                int used[ZBEE_LEARN_MAX_OBS] = {0};
                int gang_num = 0;
                int is_first = 1;

                for (int k = 0; k < trigger_count; k++) {
                    if (used[k] || trigger_switch_value[k] < 0) continue;

                    /* switch_value: 1 = ON, 0 = OFF, 2 = Toggle (одна кнопка, без пары) */
                    int is_toggle = (trigger_switch_value[k] == 2);
                    int pair_idx = -1;

                    if (!is_toggle) {
                        int want = (trigger_switch_value[k] == 1) ? 0 : 1;
                        for (int m = 0; m < trigger_count; m++) {
                            if (m == k || used[m]) continue;
                            if (trigger_switch_value[m] == want) {
                                pair_idx = m;
                                break;
                            }
                        }

                        if (pair_idx < 0) {
                            LOG_Z2M("zbee: LEARN SWITCH '%s' без пары (не выбрано противоположное значение)\r\n",
                                    trigger_payloads[k]);
                            used[k] = 1;
                            continue;
                        }
                    }

                    int on_idx  = is_toggle ? k : ((trigger_switch_value[k] == 1) ? k : pair_idx);
                    int off_idx = is_toggle ? -1 : ((trigger_switch_value[k] == 1) ? pair_idx : k);

                    int target_zbi = is_first ? zbi : alloc_zbee_slot();
                    is_first = 0;
                    if (target_zbi < 0) {
                        LOG_Z2M("zbee: LEARN SWITCH no free slot for '%s'/'%s'\r\n",
                                trigger_payloads[on_idx], off_idx >= 0 ? trigger_payloads[off_idx] : "-");
                        used[k] = 1;
                        if (pair_idx >= 0) used[pair_idx] = 1;
                        continue;
                    }
                    if (target_zbi != zbi) {
                        zbee_learn_init_subslot(target_zbi, zbi);
                    }

                    gang_num++;
                    ZigbeeConf[target_zbi].vbtn_mode = VBTN_MODE_PASSTHROUGH;
                    ZigbeeConf[target_zbi].zbee_role = ZBEE_ROLE_SWITCH;
                    ZigbeeConf[target_zbi].ep = gang_num;
                    strncpy(ZigbeeConf[target_zbi].pt_single, trigger_payloads[on_idx],
                            sizeof(ZigbeeConf[target_zbi].pt_single) - 1);
                    ZigbeeConf[target_zbi].pt_single[sizeof(ZigbeeConf[target_zbi].pt_single) - 1] = '\0';
                    strncpy(ZigbeeConf[target_zbi].switch_payload_on, trigger_payloads[on_idx],
                            sizeof(ZigbeeConf[target_zbi].switch_payload_on) - 1);
                    ZigbeeConf[target_zbi].switch_payload_on[sizeof(ZigbeeConf[target_zbi].switch_payload_on) - 1] = '\0';
                    if (off_idx >= 0) {
                        strncpy(ZigbeeConf[target_zbi].switch_payload_off, trigger_payloads[off_idx],
                                sizeof(ZigbeeConf[target_zbi].switch_payload_off) - 1);
                        ZigbeeConf[target_zbi].switch_payload_off[sizeof(ZigbeeConf[target_zbi].switch_payload_off) - 1] = '\0';
                    } else {
                        ZigbeeConf[target_zbi].switch_payload_off[0] = '\0';
                    }

                    /* Имя: введённое > прежнее имя слота > payload */
                    const char *nm = trigger_names[on_idx][0] ? trigger_names[on_idx] : NULL;
                    if (!nm && target_zbi == zbi && ZigbeeConf[zbi].zbee_label[0]) {
                        nm = ZigbeeConf[zbi].zbee_label;      /* головной слот */
                    } else if (!nm) {
                        nm = learn_old_label((uint16_t)gang_num);  /* sub-slot по ep */
                    }
                    if (!nm) nm = trigger_payloads[on_idx];
                    strncpy(ZigbeeConf[target_zbi].zbee_label, nm,
                            sizeof(ZigbeeConf[target_zbi].zbee_label) - 1);
                    ZigbeeConf[target_zbi].zbee_label[sizeof(ZigbeeConf[target_zbi].zbee_label) - 1] = '\0';

                    if (ZigbeeConf[target_zbi].action_pool_idx == ACTION_POOL_IDX_NONE) {
                        ZigbeeConf[target_zbi].action_pool_idx = zbee_action_alloc();
                    }

                    LOG_Z2M("zbee: LEARN SWITCH gang %d slot %d (id=%d) on='%s' off='%s'\r\n",
                            gang_num, target_zbi, ZbeeIdFromIdx(target_zbi),
                            trigger_payloads[on_idx], off_idx >= 0 ? trigger_payloads[off_idx] : "(toggle)");

                    used[k] = 1;
                    if (pair_idx >= 0) used[pair_idx] = 1;
                }
                /* Кнопки рядом с выключателями (роль «Кнопка» в этом же сохранении):
                 * отдельные слоты-кнопки, click_type группирует single/double/long */
                {
                    int used_bct[3] = {0, 0, 0};
                    int bcur = -1;
                    int bn = 0;
                    for (int k = 0; k < trigger_count; k++) {
                        if (!trigger_is_btn[k]) continue;
                        const char *bct = trigger_click_types[k];
                        int bci = (strcmp(bct, "double") == 0) ? 1 :
                                  (strcmp(bct, "long") == 0)   ? 2 : 0;
                        if (bcur < 0 || used_bct[bci]) {
                            bcur = alloc_zbee_slot();
                            if (bcur < 0) {
                                LOG_Z2M("zbee: LEARN SWITCH+BUTTON no free slot '%s'\r\n",
                                        trigger_payloads[k]);
                                break;
                            }
                            zbee_learn_init_subslot(bcur, zbi);
                            ZigbeeConf[bcur].onoff = ZigbeeConf[zbi].onoff;
                            ZigbeeConf[bcur].ep = (uint16_t)(gang_num + 1 + bn);
                            bn++;
                            memset(used_bct, 0, sizeof(used_bct));
                        }
                        used_bct[bci] = 1;
                        ZigbeeConf[bcur].vbtn_mode = VBTN_MODE_PASSTHROUGH;
                        ZigbeeConf[bcur].zbee_role = ZBEE_ROLE_TRIGGER;
                        zbee_pt_store((bci == 1) ? ZigbeeConf[bcur].pt_double :
                                      (bci == 2) ? ZigbeeConf[bcur].pt_long :
                                                   ZigbeeConf[bcur].pt_single,
                                      sizeof(ZigbeeConf[bcur].pt_single),
                                      trigger_payloads[k], trigger_payloads, trigger_count);
                        if (ZigbeeConf[bcur].action_pool_idx == ACTION_POOL_IDX_NONE) {
                            ZigbeeConf[bcur].action_pool_idx = zbee_action_alloc();
                        }
                        zbee_action_init_none(ZigbeeConf[bcur].action_pool_idx);
                        if (!ZigbeeConf[bcur].zbee_label[0]) {
                            const char *bnm = trigger_names[k][0] ? trigger_names[k] : trigger_payloads[k];
                            strncpy(ZigbeeConf[bcur].zbee_label, bnm,
                                    sizeof(ZigbeeConf[bcur].zbee_label) - 1);
                        }
                        LOG_Z2M("zbee: LEARN SWITCH+BUTTON '%s' ct='%s' -> slot %d (id=%d)\r\n",
                                trigger_payloads[k], bct, bcur, ZbeeIdFromIdx(bcur));
                    }
                }
                if (gang_num == 0) {
                    /* Fallback на старую эвристику / multi-gang без пар — как было раньше */
                    int is_single_switch_pair = (trigger_count == 2 &&
                        (strstr(trigger_payloads[0], "on") || strstr(trigger_payloads[0], "1") || strstr(trigger_payloads[0], "press") ||
                         strstr(trigger_payloads[1], "off") || strstr(trigger_payloads[1], "0") || strstr(trigger_payloads[1], "release")));

                    if (is_single_switch_pair) {
                        ZigbeeConf[zbi].vbtn_mode = VBTN_MODE_PASSTHROUGH;
                        ZigbeeConf[zbi].zbee_role = ZBEE_ROLE_SWITCH;
                        ZigbeeConf[zbi].ep = 1;
                        ZigbeeConf[zbi].topin = 11;
                        strncpy(ZigbeeConf[zbi].pt_single, trigger_payloads[0], sizeof(ZigbeeConf[zbi].pt_single) - 1);
                        ZigbeeConf[zbi].pt_single[sizeof(ZigbeeConf[zbi].pt_single) - 1] = '\0';
                        strncpy(ZigbeeConf[zbi].switch_payload_on, trigger_payloads[0], sizeof(ZigbeeConf[zbi].switch_payload_on) - 1);
                        ZigbeeConf[zbi].switch_payload_on[sizeof(ZigbeeConf[zbi].switch_payload_on) - 1] = '\0';
                        strncpy(ZigbeeConf[zbi].switch_payload_off, trigger_payloads[1], sizeof(ZigbeeConf[zbi].switch_payload_off) - 1);
                        ZigbeeConf[zbi].switch_payload_off[sizeof(ZigbeeConf[zbi].switch_payload_off) - 1] = '\0';
                        if (trigger_names[0][0]) {
                            strncpy(ZigbeeConf[zbi].zbee_label, trigger_names[0], sizeof(ZigbeeConf[zbi].zbee_label) - 1);
                        } else {
                            strncpy(ZigbeeConf[zbi].zbee_label, trigger_payloads[0], sizeof(ZigbeeConf[zbi].zbee_label) - 1);
                        }
                        if (ZigbeeConf[zbi].action_pool_idx == ACTION_POOL_IDX_NONE) {
                            ZigbeeConf[zbi].action_pool_idx = zbee_action_alloc();
                        }
                        LOG_Z2M("zbee: LEARN SINGLE SWITCH slot %d (id=%d) on='%s' off='%s'\r\n",
                                zbi, ZbeeIdFromIdx(zbi), trigger_payloads[0], trigger_payloads[1]);
                    } else {
                        /* Multi-gang switch: каждая кнопка = отдельный канал/слот */
                        for (int k = 0; k < trigger_count; k++) {
                            int target_zbi = (k == 0) ? zbi : alloc_zbee_slot();
                            if (target_zbi < 0) {
                                LOG_Z2M("zbee: LEARN PASSTHROUGH SWITCH no free slot for '%s'\r\n",
                                        trigger_payloads[k]);
                                continue;
                            }

                            if (k > 0) {
                                zbee_learn_init_subslot(target_zbi, zbi);
                            }
                            ZigbeeConf[target_zbi].zbee_role = ZBEE_ROLE_SWITCH;
                            ZigbeeConf[target_zbi].ep = k + 1;
                            ZigbeeConf[target_zbi].vbtn_mode = VBTN_MODE_PASSTHROUGH;
                            strncpy(ZigbeeConf[target_zbi].pt_single, trigger_payloads[k],
                                    sizeof(ZigbeeConf[target_zbi].pt_single) - 1);
                            ZigbeeConf[target_zbi].pt_single[sizeof(ZigbeeConf[target_zbi].pt_single) - 1] = '\0';

                            if (ZigbeeConf[target_zbi].action_pool_idx == ACTION_POOL_IDX_NONE) {
                                ZigbeeConf[target_zbi].action_pool_idx = zbee_action_alloc();
                            }
                            zbee_action_init_none(ZigbeeConf[target_zbi].action_pool_idx);

                            /* Имя: введённое > прежнее имя слота > payload */
                            const char *nm = NULL;
                            if (trigger_names[k][0]) {
                                nm = trigger_names[k];
                            } else if (target_zbi == zbi) {
                                if (ZigbeeConf[zbi].zbee_label[0])
                                    nm = ZigbeeConf[zbi].zbee_label;  /* головной слот */
                            } else {
                                nm = learn_old_label((uint16_t)(k + 1));
                            }
                            if (nm) {
                                strncpy(ZigbeeConf[target_zbi].zbee_label, nm,
                                        sizeof(ZigbeeConf[target_zbi].zbee_label) - 1);
                                ZigbeeConf[target_zbi].zbee_label[sizeof(ZigbeeConf[target_zbi].zbee_label) - 1] = '\0';
                            }

                            LOG_Z2M("zbee: LEARN PASSTHROUGH SWITCH %d '%s' -> slot %d (id=%d)\r\n",
                                    k, trigger_payloads[k], target_zbi, ZbeeIdFromIdx(target_zbi));
                        }
                    }
                }
            } else {
                /* BUTTON: один слот = один набор single/double/long.
                 * Payloads с РАЗНЫМИ click_type группируются в одном слоте
                 * (классический пульт: single/double/hold одной кнопки).
                 * ПОВТОР click_type означает ДРУГУЮ физическую кнопку — для
                 * неё выделяется отдельный слот (как в ветке SWITCH выше).
                 * Раньше дубликат молча затирал предыдущий payload в одном
                 * pt_single/pt_double/pt_long, и все кнопки, кроме последней,
                 * переставали работать, а имя брали только из trigger_names[0]. */
                int used_ct[3] = {0, 0, 0}; /* single, double, long текущего слота */
                int cur = zbi;
                int sub = 0;   /* создано суб-слотов */

                for (int k = 0; k < trigger_count; k++) {
                    const char *ct = trigger_click_types[k];
                    int ci = (strcmp(ct, "double") == 0) ? 1 :
                             (strcmp(ct, "long") == 0)   ? 2 : 0;

                    if (used_ct[ci]) {
                        /* Этот click_type в текущем слоте уже занят — новая кнопка */
                        int nz = alloc_zbee_slot();
                        if (nz < 0) {
                            LOG_Z2M("zbee: LEARN BUTTON no free slot '%s'\r\n",
                                    trigger_payloads[k]);
                            continue;
                        }
                        zbee_learn_init_subslot(nz, zbi);
                        /* Master Enable наследуем от головного слота: onoff == 0
                         * полностью отключает vbtn_execute() для слота */
                        ZigbeeConf[nz].onoff = ZigbeeConf[zbi].onoff;
                        /* ep = номер gang-канала (головной слот получает ep=1 в
                         * Шаге 4); ключ для learn_old_label() при переобучении */
                        ZigbeeConf[nz].ep = (uint16_t)(2 + sub);
                        sub++;
                        cur = nz;
                        memset(used_ct, 0, sizeof(used_ct));
                    }
                    used_ct[ci] = 1;

                    ZigbeeConf[cur].vbtn_mode = VBTN_MODE_PASSTHROUGH;
                    ZigbeeConf[cur].zbee_role = ZBEE_ROLE_TRIGGER;

                    char *pt_dst = (ci == 1) ? ZigbeeConf[cur].pt_double :
                                   (ci == 2) ? ZigbeeConf[cur].pt_long :
                                               ZigbeeConf[cur].pt_single;
                    zbee_pt_store(pt_dst, sizeof(ZigbeeConf[cur].pt_single),
                                  trigger_payloads[k], trigger_payloads, trigger_count);

                    if (ZigbeeConf[cur].action_pool_idx == ACTION_POOL_IDX_NONE) {
                        ZigbeeConf[cur].action_pool_idx = zbee_action_alloc();
                    }
                    zbee_action_init_none(ZigbeeConf[cur].action_pool_idx);

                    /* Имя: головной слот — от первого payload (как раньше);
                     * суб-слот — введённое > прежнее имя по ep > payload */
                    if (k == 0) {
                        if (trigger_names[0][0]) {
                            strncpy(ZigbeeConf[zbi].zbee_label, trigger_names[0],
                                    sizeof(ZigbeeConf[zbi].zbee_label) - 1);
                            ZigbeeConf[zbi].zbee_label[sizeof(ZigbeeConf[zbi].zbee_label) - 1] = '\0';
                        }
                    } else if (cur != zbi && !ZigbeeConf[cur].zbee_label[0]) {
                        const char *nm = trigger_names[k][0] ? trigger_names[k] :
                                         trigger_payloads[k];
                        strncpy(ZigbeeConf[cur].zbee_label, nm,
                                sizeof(ZigbeeConf[cur].zbee_label) - 1);
                        ZigbeeConf[cur].zbee_label[sizeof(ZigbeeConf[cur].zbee_label) - 1] = '\0';
                    }

                    LOG_Z2M("zbee: LEARN PASSTHROUGH BUTTON '%s' ct='%s' -> slot %d (id=%d)\r\n",
                            trigger_payloads[k], ct, cur, ZbeeIdFromIdx(cur));
                }
            }
        } else {
            /* RAW: группируем в один слот по click_type */
            if (ZigbeeConf[zbi].action_pool_idx == ACTION_POOL_IDX_NONE) {
                ZigbeeConf[zbi].action_pool_idx = zbee_action_alloc();
            }
            uint8_t aidx = ZigbeeConf[zbi].action_pool_idx;
            if (aidx < NUMACTIONPOOL) {
                for (int k = 0; k < trigger_count; k++) {
                    const char *ct = trigger_click_types[k];
                    char *act_dst = NULL;
                    if (strcmp(ct, "double") == 0) {
                        act_dst = ZigbeeActionPoolArr[aidx].dclick;
                    } else if (strcmp(ct, "long") == 0) {
                        act_dst = ZigbeeActionPoolArr[aidx].lpress;
                    } else {
                        act_dst = ZigbeeActionPoolArr[aidx].sclick;
                    }
                    strncpy(act_dst, "None", sizeof(ZigbeeActionPoolArr[aidx].sclick) - 1);
                    LOG_Z2M("zbee: LEARN BUTTON '%s' ct='%s' -> slot %d (id=%d)\r\n",
                            trigger_payloads[k], ct, zbi, ZbeeIdFromIdx(zbi));
                }

                zbee_action_init_none(aidx);
            }

            /* Auto-detect RAW/PASSTHROUGH from first payload */
            if (trigger_payloads[0][0]) {
                zbee_vbtn_auto_detect(zbi, trigger_payloads[0]);
            }

            /* Если имена кнопок заданы — используем их как labels */
            if (trigger_names[0][0]) {
                strncpy(ZigbeeConf[zbi].zbee_label, trigger_names[0],
                        sizeof(ZigbeeConf[zbi].zbee_label) - 1);
                ZigbeeConf[zbi].zbee_label[sizeof(ZigbeeConf[zbi].zbee_label) - 1] = '\0';
            }
        }
    }
    /* Если >3 триггеров — каждая кнопка занимает свой sub-slot */
    else if (trigger_count > 3) {
        for (int k = 0; k < trigger_count; k++) {
            int free_zbi = (k == 0) ? zbi : alloc_zbee_slot();
            if (free_zbi < 0) {
                LOG_Z2M("zbee: LEARN TRIGGER no free slot for '%s'\r\n",
                        trigger_payloads[k]);
                continue;
            }

            if (k > 0) {
                memset(&ZigbeeConf[free_zbi], 0, sizeof(ZigbeeConf[free_zbi]));
                ZigbeeConf[free_zbi].action_pool_idx = ACTION_POOL_IDX_NONE;//TODO после memset явно проставлять, а не полагаться на нулевой байт после memset.
                strncpy(ZigbeeConf[free_zbi].zbee_ieee, ZigbeeConf[zbi].zbee_ieee,
                        sizeof(ZigbeeConf[free_zbi].zbee_ieee) - 1);
                ZigbeeConf[free_zbi].zbee_ieee[16] = '\0';
                ZigbeeConf[free_zbi].zbee_endpoint = ZigbeeConf[zbi].zbee_endpoint;
                /* Как в ветке <=3: sub-слот кнопки включается вместе с головным.
                 * Для SWITCH суб-слоты по контракту zbee_learn_init_subslot()
                 * остаются выключенными, поэтому onoff наследуют только TRIGGER. */
                if (!has_switch) {
                    ZigbeeConf[free_zbi].onoff = ZigbeeConf[zbi].onoff;
                }
            }
            ZigbeeConf[free_zbi].zbee_role = has_switch ? ZBEE_ROLE_SWITCH : ZBEE_ROLE_TRIGGER;
            ZigbeeConf[free_zbi].topin = 11;
            ZigbeeConf[free_zbi].ep = k + 1;

            /* Имя: введённое > прежнее имя слота > payload */
            const char *nm = NULL;
            if (trigger_names[k][0]) {
                nm = trigger_names[k];
            } else if (free_zbi == zbi) {
                if (ZigbeeConf[zbi].zbee_label[0])
                    nm = ZigbeeConf[zbi].zbee_label;      /* головной слот */
            } else {
                nm = learn_old_label((uint16_t)(k + 1));  /* sub-slot по ep */
            }
            if (nm) {
                strncpy(ZigbeeConf[free_zbi].zbee_label, nm,
                        sizeof(ZigbeeConf[free_zbi].zbee_label) - 1);
                ZigbeeConf[free_zbi].zbee_label[sizeof(ZigbeeConf[free_zbi].zbee_label) - 1] = '\0';
            }

            /* sclick = "None" (actions not configured yet) */
            if (ZigbeeConf[free_zbi].action_pool_idx == ACTION_POOL_IDX_NONE) {
                ZigbeeConf[free_zbi].action_pool_idx = zbee_action_alloc();
            }
            if (ZigbeeConf[free_zbi].action_pool_idx < NUMACTIONPOOL) {
                uint8_t fidx = ZigbeeConf[free_zbi].action_pool_idx;
                strncpy(ZigbeeActionPoolArr[fidx].sclick, "None",
                        sizeof(ZigbeeActionPoolArr[fidx].sclick) - 1);
            }

            /* PASSTHROUGH: payload в pt_single/pt_double/pt_long по click_type */
            ZigbeeConf[free_zbi].vbtn_mode = VBTN_MODE_PASSTHROUGH;
            if (trigger_payloads[k][0]) {
                const char *ct = trigger_click_types[k];
                char *pt_dst = NULL;
                /* У выключателя слова on/off лежат на месте pt_double/pt_long,
                 * поэтому его payload всегда идёт в pt_single. */
                if (!has_switch && strcmp(ct, "double") == 0) {
                    pt_dst = ZigbeeConf[free_zbi].pt_double;
                } else if (!has_switch && strcmp(ct, "long") == 0) {
                    pt_dst = ZigbeeConf[free_zbi].pt_long;
                } else {
                    pt_dst = ZigbeeConf[free_zbi].pt_single;
                }
                zbee_pt_store(pt_dst, sizeof(ZigbeeConf[free_zbi].pt_single),
                              trigger_payloads[k], trigger_payloads, trigger_count);
                /* Для switch: сохраняем payload в switch_payload_on/off */
                if (has_switch) {
                    if (k == 0) {
                        strncpy(ZigbeeConf[free_zbi].switch_payload_on, trigger_payloads[k], 31);
                        ZigbeeConf[free_zbi].switch_payload_on[31] = '\0';
                    } else if (k == 1) {
                        strncpy(ZigbeeConf[free_zbi].switch_payload_off, trigger_payloads[k], 31);
                        ZigbeeConf[free_zbi].switch_payload_off[31] = '\0';
                    }
                }
                /* Не вызываем zbee_vbtn_auto_detect(): у каждой кнопки в этой
                 * ветке свой слот и свой payload, режим уже PASSTHROUGH.
                 * Автодетект переводил слот в RAW по payload "on"/"off",
                 * после чего кнопки переставали различаться. */
            }

            LOG_Z2M("zbee: LEARN TRIGGER >3 '%s' ct='%s' -> slot %d (id=%d)\r\n",
                    trigger_payloads[k], trigger_click_types[k], free_zbi, ZbeeIdFromIdx(free_zbi));
        }
    }

    /* ── Шаг 3: Мульти-EP слоты ── */
    /* Диапазон диммера из Шага 1.5: memset слота ниже его обнуляет */
    const uint16_t sv_dmin = ZigbeeConf[zbi].dimmer_min;
    const uint16_t sv_dmax = ZigbeeConf[zbi].dimmer_max;
    const uint16_t sv_dcl  = ZigbeeConf[zbi].dimmer_cluster;
    const uint8_t  sv_dat  = (uint8_t)ZigbeeConf[zbi].dimmer_attr;
    int ep_slots_created = 0;
    if (ep_count > 0) {
        /* Слоты кнопок/выключателей, созданные в Шаге 2, не трогаем */
        if (trigger_count == 0) clear_ep_subslots(s_zbee_learn.ieee, zbi);

        for (int t = 0; t < ep_count; t++) {
            int dp = ep_entries[t].dp;
            int slot;
            if (t == 0 && trigger_count == 0) {
                slot = zbi;
            } else {
                slot = (trigger_count > 0) ? -1
                     : find_zbee_slot_by_attr(s_zbee_learn.ieee,
                                              ZigbeeConf[zbi].zbee_endpoint,
                                              (uint16_t)dp);
                if (slot < 0) {
                    slot = alloc_zbee_slot();
                    if (slot < 0) {
                        LOG_Z2M("zbee: LEARN MFR no free slot for EP%d\r\n", dp);
                        continue;
                    }
                }
            }

            memset(&ZigbeeConf[slot], 0, sizeof(ZigbeeConf[slot]));
            /* ВАЖНО: memset обнуляет action_pool_idx в 0, а не в ACTION_POOL_IDX_NONE (0xFF).
             * Без явного сброса все multi-EP слоты одного устройства (EP1, EP5, ...)
             * неявно "делят" ZigbeeActionPoolArr[0], из-за чего SINGLE/DOUBLE/LONG
             * CLICK, назначенный одной кнопке, отображается и срабатывает у всех
             * остальных EP этого устройства. */
            ZigbeeConf[slot].action_pool_idx = ACTION_POOL_IDX_NONE;//TODO после memset явно проставлять, а не полагаться на нулевой байт после memset.
            strncpy(ZigbeeConf[slot].zbee_ieee, s_zbee_learn.ieee,
                    sizeof(ZigbeeConf[slot].zbee_ieee) - 1);
            ZigbeeConf[slot].zbee_ieee[16] = '\0';
            ZigbeeConf[slot].zbee_endpoint = ZigbeeConf[zbi].zbee_endpoint;
            ZigbeeConf[slot].ep = (uint16_t)dp;
            ZigbeeConf[slot].cluster_flags = ep_entries[t].role_flag;
            if (ep_entries[t].role_flag & ZBEE_CL_DIMMER) {
                ZigbeeConf[slot].dimmer_min = sv_dmin;
                ZigbeeConf[slot].dimmer_max = sv_dmax;
                ZigbeeConf[slot].dimmer_cluster = sv_dcl;
                ZigbeeConf[slot].dimmer_attr = sv_dat;
            }
            if (ep_entries[t].is_button) {
                ZigbeeConf[slot].zbee_role = has_switch ? ZBEE_ROLE_SWITCH : ZBEE_ROLE_TRIGGER;
            } else {
                ZigbeeConf[slot].zbee_role = ZBEE_ROLE_MFR;
            }
            ZigbeeConf[slot].topin = 11;
            ZigbeeConf[slot].state = 0;
            ZigbeeConf[slot].dvalue = 0;
            /* Имя: введённое > прежнее имя по ep (DP) > прежнее имя головного слота */
            const char *nm = NULL;
            if (ep_entries[t].label[0]) {
                nm = ep_entries[t].label;
            } else {
                nm = learn_old_label((uint16_t)dp);
                if (!nm && slot == zbi && s_learn_head_label[0])
                    nm = s_learn_head_label;
            }
            if (nm) {
                strncpy(ZigbeeConf[slot].zbee_label, nm,
                        sizeof(ZigbeeConf[slot].zbee_label) - 1);
                ZigbeeConf[slot].zbee_label[sizeof(ZigbeeConf[slot].zbee_label) - 1] = '\0';
            }

            /* Для multi-EP кнопок: сохраняем payload в pt_single */
            if (ep_entries[t].role_flag & ZBEE_CL_ONOFF) {
                char ep_payload[32];
                snprintf(ep_payload, sizeof(ep_payload), "EP%d", dp);
                strncpy(ZigbeeConf[slot].pt_single, ep_payload,
                        sizeof(ZigbeeConf[slot].pt_single) - 1);
                ZigbeeConf[slot].pt_single[sizeof(ZigbeeConf[slot].pt_single) - 1] = '\0';
                ZigbeeConf[slot].vbtn_mode = VBTN_MODE_PASSTHROUGH;
                LOG_Z2M("zbee: LEARN MFR EP%d -> slot %d pt_single='%s'\r\n", dp, slot, ep_payload);
            }

            ep_slots_created++;
            LOG_Z2M("zbee: LEARN MFR EP%d -> slot %d flags=0x%02X label='%s'\r\n",
                    dp, slot, ep_entries[t].role_flag, ep_entries[t].label);
        }
    }

    /* ── Шаг 4: Головной слот — обычные (не multi-EP) устройства ── */
    const char *device_type = "socket";
    if (has_color)           device_type = "color_lamp";
    else if (has_brightness) device_type = "dimmer";
    else if (has_cover)      device_type = "cover";
    else if (has_thermo)     device_type = "thermostat";
    else if (has_lock)       device_type = "lock";
    else if (has_sensor)     device_type = "sensor";
    else if (has_trigger)    device_type = "trigger";
    else if (has_switch)     device_type = "switch";
    else if (has_ep)       device_type = "multi_ep";

    uint8_t new_role = ZBEE_ROLE_ACTUATOR;
    if (has_sensor)  new_role = ZBEE_ROLE_SENSOR;
    if (has_trigger) new_role = ZBEE_ROLE_TRIGGER;
    if (has_switch)  new_role = ZBEE_ROLE_SWITCH;
    if (has_ep)    new_role = ZBEE_ROLE_MFR;

    taskENTER_CRITICAL();
    if (ep_count == 0) {
        /* Обычное (не multi-EP) устройство — обновляем головной слот */
        uint8_t old_role = ZigbeeConf[zbi].zbee_role;
        ZigbeeConf[zbi].cluster_flags = normal_flags;
        
        /* Очищаем данные предыдущей роли при смене типа */
        if (old_role != new_role) {
            if (new_role == ZBEE_ROLE_SWITCH) {
                /* Было кнопкой — очищаем данные кнопки (только если НЕ PASSTHROUGH) */
                if (ZigbeeConf[zbi].vbtn_mode != VBTN_MODE_PASSTHROUGH) {
                    if (ZigbeeConf[zbi].action_pool_idx < NUMACTIONPOOL) {
                        zbee_action_free(ZigbeeConf[zbi].action_pool_idx);
                    }
                    ZigbeeConf[zbi].action_pool_idx = ACTION_POOL_IDX_NONE;
                    ZigbeeConf[zbi].pt_single[0] = '\0';
                    ZigbeeConf[zbi].pt_double[0] = '\0';
                    ZigbeeConf[zbi].pt_long[0] = '\0';
                }
            } else if (new_role == ZBEE_ROLE_TRIGGER) {
                /* Было выключателем — очищаем данные выключателя */
                ZigbeeConf[zbi].onoff = 0;
            }
        }
        
        ZigbeeConf[zbi].zbee_role = new_role;
        if (ZigbeeConf[zbi].ep == 0) ZigbeeConf[zbi].ep = 1;

        /* PIR-метка (occupancy) фиксируем через override=7 (переживает ребут);
         * если датчик переквалифицирован — снимаем устаревший PIR-override */
        if (has_pir) {
            if (ZigbeeConf[zbi].device_type_override != 7) pir_changed = 1;
            ZigbeeConf[zbi].device_type_override = 7;
        } else if (ZigbeeConf[zbi].device_type_override == 7) {
            ZigbeeConf[zbi].device_type_override = 0;
            pir_changed = 1;
        }
    }
    s_zbee_learn.end_reason = ZBEE_END_SAVED;
    s_zbee_learn.active = 0;
    taskEXIT_CRITICAL();

    zbee_learn_unsub();  /* учебные подписки больше не нужны: устройство настроено */
    if (z2m_enabled()) z2m_request_resub();
    extern volatile uint32_t g_ver_zigbee;
    mark_slice_dirty(&g_ver_zigbee);

    extern volatile uint32_t g_ver_button;
    mark_slice_dirty(&g_ver_button);

    /* Появление/исчезновение PIR-строки на странице Security */
    if (pir_changed) mark_slice_dirty(&g_ver_security);

    extern osMessageQueueId_t usbQueueHandle;
    if (usbQueueHandle) {
        /* Сохраняем Zigbee конфигурацию (включая role) */
        uint32_t usbnum = 7;
        xQueueSend(usbQueueHandle, &usbnum, 0);
        /* Также сохраняем PinToPin (связи между пинами) */
        usbnum = 4;
        xQueueSend(usbQueueHandle, &usbnum, 0);
    }

    LOG_Z2M("zbee: LEARN LABEL ieee=%s flags=0x%02X role=%d type=%s ep_slots=%d\r\n",
            s_zbee_learn.ieee, normal_flags, new_role, device_type, ep_slots_created);

    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"status\":true,\"message\":\"Labels saved\","
                  "\"device_type\":\"%s\",\"ep_slots\":%d}",
                  device_type, ep_slots_created);
}

void handle_zigbee_learn_start(struct mg_connection *c, struct mg_http_message *hm) {
    char body[256];
    snprintf(body, sizeof(body), "%.*s", (int)hm->body.len, hm->body.buf);
    struct mg_str json = mg_str(body);

    char *ieee = mg_json_get_str(json, "$.ieee");
    if (!ieee || ieee[0] == '\0') {
        mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                      "{\"status\":false,\"message\":\"Missing ieee\"}");
        if (ieee) mg_free(ieee);
        return;
    }

    zbee_learn_start(ieee);
    mg_free(ieee);

    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"status\":true,\"message\":\"Learning mode started\"}");
}

/* Явная остановка сессии при закрытии окна обучения. Идемпотентный: всегда 200,
   чужую сессию не трогает (сравнение ieee). Дубликат stop не вреден. */
void handle_zigbee_learn_stop(struct mg_connection *c, struct mg_http_message *hm) {
    char body[128];
    snprintf(body, sizeof(body), "%.*s", (int)hm->body.len, hm->body.buf);
    struct mg_str json = mg_str(body);

    char *ieee = mg_json_get_str(json, "$.ieee");
    if (s_zbee_learn.active && ieee && strcmp(ieee, s_zbee_learn.ieee) == 0) {
        zbee_learn_finish(ZBEE_END_STOPPED);
    }
    if (ieee) mg_free(ieee);

    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"status\":true}");
}

/* Статус отправки команды Zigbee: 200 — отправлена, 429 — throttle,
 * 503 — очередь команд полна, 400 — слот не найден. SendZigbeeCommand /
 * SendZigbeeEPCommand сохраняют прежний void-интерфейс; статус нужен пульту
 * (/api/remote/cmd), чтобы вернуть клиенту 429/503 по ТЗ. */
static int zbee_send_cmd_status(const char *zbee_ieee, uint8_t endpoint,
                                uint16_t cluster, uint8_t attribute,
                                const char *json_cmd) {
    extern osMessageQueueId_t zbeeCmdQueueHandle;

    int zbee_idx = -1;
    taskENTER_CRITICAL();
    for (int i = 0; i < NUMZBEE; i++) {
        if (ZigbeeConf[i].zbee_ieee[0] != '\0' &&
            strcmp(ZigbeeConf[i].zbee_ieee, zbee_ieee) == 0 &&
            ZigbeeConf[i].zbee_endpoint == endpoint) {
            zbee_idx = i;
            break;
        }
    }
    taskEXIT_CRITICAL();

    if (zbee_idx < 0) {
        LOG_Z2M("zbee: NO MATCH for %s/%d\r\n", zbee_ieee, endpoint);
        return 400;
    }

    if (!zbee_cmd_throttle_ok(zbee_idx)) {
        LOG_Z2M("zbee: throttled cmd ieee=%s cl=%u attr=%u val='%s'\r\n",
                zbee_ieee, (unsigned) cluster, (unsigned) attribute, json_cmd);
        return 429;
    }

    if (z2m_enabled()) {
        return z2m_send_cmd(zbee_idx, cluster, json_cmd);
    }

    char set_topic[80];
    if (cluster == 0x0006) {
        /* SLZB-OS после обновления: ZCL-команда указывается в топике
         * (0000 = Off, 0001 = On). Payload ON/OFF остаётся прежним. */
        if (strcmp(json_cmd, "OFF") == 0) {
            snprintf(set_topic, sizeof(set_topic),
                     "%s/cmd/%s/%d/%04X/%04X",
                     get_rxzbtop(), zbee_ieee, endpoint, cluster,
                     (unsigned) 0x0000);
        } else if (strcmp(json_cmd, "ON") == 0) {
            snprintf(set_topic, sizeof(set_topic),
                     "%s/cmd/%s/%d/%04X/%04X",
                     get_rxzbtop(), zbee_ieee, endpoint, cluster,
                     (unsigned) 0x0001);
        } else {
            /* прочие payload - прежний формат без суффикса */
            snprintf(set_topic, sizeof(set_topic),
                     "%s/cmd/%s/%d/%04X",
                     get_rxzbtop(), zbee_ieee, endpoint, cluster);
        }
    } else if (cluster == 0x0008) {
        /* SLZB-OS: яркость - команда 0000, payload 1..254 */
        snprintf(set_topic, sizeof(set_topic),
                 "%s/cmd/%s/%d/%04X/%04X",
                 get_rxzbtop(), zbee_ieee, endpoint, cluster,
                 (unsigned) 0x0000);
    } else {
        snprintf(set_topic, sizeof(set_topic),
                 "%s/cmd/%s/%d/%04X/%04X",
                 get_rxzbtop(), zbee_ieee, endpoint, cluster, attribute);
    }

    ZbeeCmdMsg_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    strncpy(cmd.topic, set_topic, sizeof(cmd.topic) - 1);
    strncpy(cmd.payload, json_cmd, sizeof(cmd.payload) - 1);

    if (xQueueSend(zbeeCmdQueueHandle, &cmd, 0) != pdPASS) {
        LOG_Z2M("zbee: QUEUE FULL topic='%s'\r\n", set_topic);
        return 503;
    }
    LOG_Z2M("zbee: QUEUED topic='%s' payload='%s'\r\n", set_topic, json_cmd);
    return 200;
}

void SendZigbeeCommand(const char *zbee_ieee, uint8_t endpoint,
                       uint16_t cluster, uint8_t attribute,
                       const char *json_cmd) {
    (void)zbee_send_cmd_status(zbee_ieee, endpoint, cluster, attribute,
                               json_cmd);
}

static int zbee_send_ep_status(const char *zbee_ieee, uint8_t endpoint,
                               uint16_t dp, const char *val) {
    extern osMessageQueueId_t zbeeCmdQueueHandle;

    if (z2m_enabled()) {
        return z2m_send_dp(zbee_ieee, (uint16_t)dp, val);
    }

    char set_topic[80];
    snprintf(set_topic, sizeof(set_topic),
             "%s/cmd/%s/%d/EF00/%04X",
             get_rxzbtop(), zbee_ieee, endpoint, dp);

    /* Формируем JSON payload для multi-EP */
    char json_payload[64];
    snprintf(json_payload, sizeof(json_payload), "{\"value\":%s}", val);

    ZbeeCmdMsg_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    strncpy(cmd.topic, set_topic, sizeof(cmd.topic) - 1);
    strncpy(cmd.payload, json_payload, sizeof(cmd.payload) - 1);

    if (xQueueSend(zbeeCmdQueueHandle, &cmd, 0) != pdPASS) {
        LOG_Z2M("zbee: QUEUE FULL ep topic='%s'\r\n", set_topic);
        return 503;
    }
    LOG_Z2M("zbee: QUEUED ep topic='%s' payload='%s'\r\n", set_topic,
            json_payload);
    return 200;
}

void SendZigbeeEPCommand(const char *zbee_ieee, uint8_t endpoint,
                           uint16_t dp, const char *val) {
    (void)zbee_send_ep_status(zbee_ieee, endpoint, dp, val);
}

void zbee_rx_inject(const char *topic, const char *payload) {
    if (strstr(topic, "/trigger/") != NULL) {
        mqtt_zigbee_trigger_handler(topic, payload);
    } else {
        mqtt_zigbee_handler(topic, payload);
    }
}

void mqtt_message_handler(const char *topic, const char *payload) {
  if (ha_discovery_handle_rx(topic, payload)) return;
  if (z2m_enabled() && z2m_handle_rx(topic, payload)) return;
  const char *zbtop = get_rxzbtop();
  size_t zbtop_len = strlen(zbtop);
  if (strncmp(topic, zbtop, zbtop_len) == 0 &&
      topic[zbtop_len] == '/') {
    /* Диагностика: реальный формат трафика шлюза (в т.ч. state-репорты) */
    LOG_Z2M("zbee: RX '%s' '%s'\r\n", topic, payload);
    if (strncmp(topic + zbtop_len + 1, "trigger/", 8) == 0) {
      mqtt_zigbee_trigger_handler(topic, payload);
      return;
    }
    mqtt_zigbee_handler(topic, payload);
    return;
  }
  /* Не-zigbee сообщение — логируем для отладки */
  if (strncmp(topic, "zigbee2mqtt/", 12) == 0) {
    LOG_Z2M("MQTT UNHANDLED zigbee topic='%s'\r\n", topic);
  }
  char command[20];
  int id = -1;
  printf("[MQTT] topic='%s' payload='%s'\r\n", topic, payload);
  const char *msg = NULL;

  // Проверяем, начинается ли топик или полезная нагрузка с токена
  if (strncmp(topic, SetSettings.rxmqttop, strlen(SetSettings.rxmqttop)) == 0 &&
      topic[strlen(SetSettings.rxmqttop)] == '/') {
    msg = topic;
  } else if (strncmp(payload, SetSettings.rxmqttop, strlen(SetSettings.rxmqttop)) == 0 &&
             payload[strlen(SetSettings.rxmqttop)] == '/') {
    msg = payload;
  } else {
    printf("[MQTT] Invalid token (expected: %s). Topic: '%s', Payload: '%s'\r\n",
           SetSettings.rxmqttop, topic, payload);
    return;
  }

  // Intercept log/filter/set topic
  char expected_filter_topic[64];
  snprintf(expected_filter_topic, sizeof(expected_filter_topic), "%s/log/filter/set", SetSettings.rxmqttop);
  if (strcmp(topic, expected_filter_topic) == 0) {
      char cat_name[32];
      int enable_val = -1;
      if (sscanf(payload, "%31[^:]:%d", cat_name, &enable_val) == 2) {
          uint32_t mask = logger_get_mask();
          LogCategory_t cat = LOG_CAT_COUNT;
          if (strcmp(cat_name, "SYSTEM") == 0) cat = LOG_CAT_SYSTEM;
          else if (strcmp(cat_name, "MQTT") == 0) cat = LOG_CAT_MQTT;
          else if (strcmp(cat_name, "NET") == 0) cat = LOG_CAT_NET;
          else if (strcmp(cat_name, "GSM") == 0) cat = LOG_CAT_GSM;
          else if (strcmp(cat_name, "SCHEDULER") == 0) cat = LOG_CAT_SCHEDULER;
          else if (strcmp(cat_name, "SENSORS") == 0) cat = LOG_CAT_SENSORS;
          else if (strcmp(cat_name, "PID") == 0) cat = LOG_CAT_PID;
          else if (strcmp(cat_name, "SETTINGS") == 0) cat = LOG_CAT_SETTINGS;
          else if (strcmp(cat_name, "ETH") == 0) cat = LOG_CAT_ETH;
          else if (strcmp(cat_name, "PHY") == 0) cat = LOG_CAT_PHY;

          if (cat < LOG_CAT_COUNT) {
              if (enable_val != 0) {
                  mask |= (1u << cat);
              } else {
                  mask &= ~(1u << cat);
              }
              logger_set_mask(mask);
              printf("[MQTT] Log filter updated via dynamic category %s:%d (new mask: %lu)\r\n", cat_name, enable_val, (unsigned long)mask);
          } else {
              printf("[MQTT] Unknown log category: %s\r\n", cat_name);
          }
      } else {
          char *endptr;
          unsigned long val = strtoul(payload, &endptr, 10);
          if (endptr != payload) {
              logger_set_mask((uint32_t)val);
              printf("[MQTT] Log filter updated via mask: %lu\r\n", val);
          } else {
              printf("[MQTT] Invalid log filter payload: %s\r\n", payload);
          }
      }
      mqtt_publish_logfilter_status();
      return;
  }

  // Пропускаем префикс (токен + слэш)
  const char *command_start = strchr(msg, '/');
  if (!command_start) {
    printf("[MQTT] Invalid message format, no command found: %s\r\n", msg);
    return;
  }
  command_start++; // Пропускаем слэш

  // Извлекаем команду
  if (sscanf(command_start, "%[^/]", command) != 1) {
    printf("[MQTT] Invalid command format in payload: %s\r\n", command_start);
    return;
  }

  // Ищем ID после "id="
  const char *id_part = strstr(command_start, "id=");
  if (!id_part) {
    printf("[MQTT] No id found in payload\r\n");
    return;
  }
  if (sscanf(id_part + 3, "%d", &id) != 1) {
    printf("[MQTT] Invalid id format in payload\r\n");
    return;
  }

  printf("[MQTT] Parsed command: %s, id: %d\r\n", command, id);
  if (strcmp(command, "switch") == 0 && IsZigbeePin(id)) {
    const char *sp = strstr(command_start, "state=");
    int sv;
    if (sp != NULL && sscanf(sp + 6, "%d", &sv) == 1 && sv >= 0 && sv <= 2) {
      int st = cmd_switch_exec(id, sv);
      printf("[MQTT] Zigbee switch id=%d set to %d (status %d)\r\n", id, sv, st);
    } else {
      printf("[MQTT] Zigbee switch id=%d: invalid state\r\n", id);
    }
    return;
  }
  if (strcmp(command, "pwm") == 0 && IsZigbeePin(id)) {
    const char *dp = strstr(command_start, "dvalue=");
    int dv;
    if (dp != NULL && sscanf(dp + 7, "%d", &dv) == 1 && dv >= 0 && dv <= 100) {
      int st = cmd_pwm_exec(id, dv);
      printf("[MQTT] Zigbee pwm id=%d set to %d%% (status %d)\r\n", id, dv, st);
    } else {
      printf("[MQTT] Zigbee pwm id=%d: invalid dvalue\r\n", id);
    }
    return;
  }
  if (strcmp(command, "button") == 0 && IsZigbeePin(id)) {
    int zbi = ZbeeIdx(id), ev = -1;
    const char *ct = strrchr(command_start, '/');
    if (ct != NULL) {
      ct++;
      if (strcmp(ct, "single_click") == 0) ev = 0;
      else if (strcmp(ct, "double_click") == 0) ev = 1;
      else if (strcmp(ct, "long_press") == 0) ev = 2;
    }
    if (ev >= 0 && ZigbeeConf[zbi].zbee_role == ZBEE_ROLE_TRIGGER) {
      vbtn_execute(zbi, ev);
    } else {
      printf("[MQTT] Zigbee button id=%d: invalid click type or role\r\n", id);
    }
    return;
  }
  if (id < 1 || id > NUMPIN) {
    printf("[MQTT] Invalid ID: %d\r\n", id);
    return;
  }
  int pin_idx = id - 1;

  if (strcmp(command, "button") == 0) {
    if (PinsConf[pin_idx].topin == 1) { // BUTTON
      // Ищем тип клика после последнего слэша
      const char *last_slash = strrchr(command_start, '/');
      if (last_slash) {
        const char *click_type = last_slash + 1;
        if (strcmp(click_type, "single_click") == 0 &&
            PinsConf[pin_idx].sclick[0] != '\0') {
          action_handler((uint16_t)id, PinsConf[pin_idx].sclick, "SC");
          printf("[MQTT] Executing single click actions: '%s'\r\n", PinsConf[pin_idx].sclick);
        } else if (strcmp(click_type, "double_click") == 0 &&
                   PinsConf[pin_idx].dclick[0] != '\0') {
          action_handler((uint16_t)id, PinsConf[pin_idx].dclick, "DC");
          printf("[MQTT] Executing double click actions: '%s'\r\n", PinsConf[pin_idx].dclick);
        } else if (strcmp(click_type, "long_press") == 0 &&
                   PinsConf[pin_idx].lpress[0] != '\0') {
          action_handler((uint16_t)id, PinsConf[pin_idx].lpress, "LP");
          printf("[MQTT] Executing long press actions: '%s'\r\n", PinsConf[pin_idx].lpress);
        } else {
          printf("[MQTT] Invalid or unconfigured click type: %s\r\n", click_type);
        }
      } else {
        printf("[MQTT] No click type found in payload\r\n");
      }
    } else {
      printf("[MQTT] Error, button with id = %d doesn't exist or has incorrect topin "
             "value (%d)!\r\n",
             id, PinsConf[pin_idx].topin);
    }
  } else if (strcmp(command, "switch") == 0) {
    if (PinsConf[pin_idx].topin == 3) { // SWITCH
      /* Master Enable: если onoff == 0, игнорируем MQTT-команду */
      if (PinsConf[pin_idx].onoff == 0) {
        printf("[MQTT] Switch %d DISABLED (master off), cmd ignored!\r\n", id);
      } else {
        const char *state_part = strstr(command_start, "state=");
        if (state_part) {
          int value;
          if (sscanf(state_part + 6, "%d", &value) == 1) {
            if (value == 0 || value == 1) {
              processPins(id, value);
              printf("[MQTT] Switch id=%d set to %d\r\n", id, value);
            } else {
              printf("[MQTT] Invalid state value for switch: %d\r\n", value);
            }
          } else {
            printf("[MQTT] Invalid state format in payload\r\n");
          }
        } else {
          printf("[MQTT] No state value found in payload\r\n");
        }
      }
    } else {
      printf("[MQTT] Error, switch with id = %d doesn't exist or has incorrect topin "
             "value (%d)!\r\n",
             id, PinsConf[pin_idx].topin);
    }
  } else if (strcmp(command, "pwm") == 0) {
    if (PinsConf[pin_idx].topin == 5) { // PWM
      if (is_pin_in_autotune(pin_idx)) { /* AutoTune lock */
        printf("[MQTT] PWM %d BLOCKED by AutoTune\r\n", id);
      } else {
        const char *dvalue_part = strstr(command_start, "dvalue=");
        if (dvalue_part) {
          int value;
          if (sscanf(dvalue_part + 7, "%d", &value) == 1) {
            if (value >= 0 && value <= 100) { // dvalue — ПРОЦЕНТ 0-100
              PinsConf[pin_idx].dvalue = value;
              uint32_t pulse_mqtt = pwm_gate_open((uint8_t)pin_idx)
                  ? (uint32_t)((uint64_t)value * PinsConf[pin_idx].pwmmax / 100ULL)
                  : 0;
              __HAL_TIM_SET_COMPARE(&htim[pin_idx], PinsInfo[pin_idx].tim_channel,
                                    pulse_mqtt);
              printf("[MQTT] PWM MQTT %s: %d%% = %lu steps\r\n",
                     PinsInfo[pin_idx].pins, value, (unsigned long)pulse_mqtt);
            } else {
              printf("[MQTT] Invalid dvalue for PWM (must be 0-100): %d\r\n", value);
            }
          } else {
            printf("[MQTT] Invalid dvalue format in payload\r\n");
          }
        } else {
          printf("[MQTT] No dvalue found in payload\r\n");
        }
      }
    } else {
      printf("[MQTT] Error, pwm with id = %d doesn't exist or has incorrect topin "
             "value (%d)!\r\n",
             id, PinsConf[pin_idx].topin);
    }
  } else {
    printf("[MQTT] Unsupported command: %s\r\n", command);
  }
}

/* ─── Разбор строки действий ───
 * Формат токена: "id:action" | "id.sub:action", опционально "id:action?cond".
 * Один и тот же обход выполняет action_handler (реальное действие) и сборка
 * ответа пульта /api/state/remote (только список целей, без выполнения и без
 * проверки условий). */
struct action_exec_ctx {
  const char *press_type;
};

/* Шаг PWM по кнопке: "ID.1:1" = +PWM_BTN_STEP, "ID.2:1" = -PWM_BTN_STEP (только для PWM-пина) */
#define PWM_BTN_STEP 10

static void action_exec_one(int id, int sub_idx, int action, void *vctx) {
  const char *press_type = ((struct action_exec_ctx *)vctx)->press_type;

        switch (action) {
      case 0:
      case 1:
      case 2:
        /* Zigbee-устройства (новые ID 90..289) */
        if (IsZigbeePin((uint16_t)id)) {
          int zbi = ZbeeIdx((uint16_t)id);

          /* SMS/DTMF-команда для Zigbee PIR меняет только On/Off охраны
           * (делается в execute_commands), на устройство ничего не шлём */
          if (zbee_is_pir(&ZigbeeConf[zbi]) && press_type &&
              strcmp(press_type, "CMD") == 0) {
            break;
          }

          /* Sub-index: execute specific action (sclick=0, dclick=1, lpress=2) */
          if (sub_idx > 0 && sub_idx <= 2) {
            if (press_type && strcmp(press_type, "trigger") == 0) {
              /* Защита от feedback loop: trigger не должен отправлять другой trigger */
              break;
            }
            vbtn_execute(zbi, sub_idx - 1);
            break;
          }

          /* No sub-index: check role */
          if (ZigbeeConf[zbi].zbee_role == ZBEE_ROLE_SWITCH) {
            /* Switch: каскадно управляет всеми привязанными через processPins */
            if (ZigbeeConf[zbi].onoff == 0) break;
            ZigbeeConf[zbi].state = (action == 2) ? !ZigbeeConf[zbi].state : action;
            processPins(id, ZigbeeConf[zbi].state);
            break;
          } else if (ZigbeeConf[zbi].zbee_role == ZBEE_ROLE_TRIGGER) {
            if (press_type && strcmp(press_type, "trigger") != 0) {
              vbtn_execute(zbi, action);  /* action 0=off=sclick, 1=on=dclick, 2=toggle=lpress */
            } else {
              /* Normal ON/OFF for button slot */
              if (ZigbeeConf[zbi].zbee_ieee[0] != '\0' && ZigbeeConf[zbi].onoff) {
                const char *cmd;
                if (action == 2) {
                  cmd = (ZigbeeConf[zbi].state) ? "OFF" : "ON";
                } else {
                  cmd = (action == 0) ? "OFF" : "ON";
                }
                SendZigbeeCommand(ZigbeeConf[zbi].zbee_ieee,
                                  ZigbeeConf[zbi].zbee_endpoint,
                                  6, ZBEE_ATTR_ONOFF, cmd);
              }
            }
          } else {
            /* Обычное устройство: ON/OFF */
            if (ZigbeeConf[zbi].zbee_ieee[0] != '\0' && ZigbeeConf[zbi].onoff) {
              const char *cmd;
              if (action == 2) {
                cmd = (ZigbeeConf[zbi].state) ? "OFF" : "ON";
              } else {
                cmd = (action == 0) ? "OFF" : "ON";
              }
              SendZigbeeCommand(ZigbeeConf[zbi].zbee_ieee,
                                ZigbeeConf[zbi].zbee_endpoint,
                                6, ZBEE_ATTR_ONOFF, cmd);
            } else {
            }
          }
          break;
        }
        if (id < 1 || id > NUMPIN)
          break;
        int pin_idx = id - 1;
        if (PinsConf[pin_idx].topin == 5 && (sub_idx == 1 || sub_idx == 2)) {
          int step = (sub_idx == 1) ? PWM_BTN_STEP : -PWM_BTN_STEP;
          /* cmd_pwm_exec ограничивает результат диапазоном 0..100 */
          cmd_pwm_exec(id, (int)PinsConf[pin_idx].dvalue + step);
          break;
        }

        if (PinsConf[pin_idx].topin == 3) {
          /* Если рубильник (Master Enable) отключен, игнорируем любые команды!
           */
          if (PinsConf[pin_idx].onoff == 0) {
            printf("[action_handler] Switch %d DISABLED (master off), action %d blocked\n", id, action);
            break;
          }

          /* Это выключатель (Switch). Команда применяется КО ВСЕМ привязанным
           * устройствам */
          for (int i = 0; i < NUMPINLINKS; i++) {
            if (PinsLinks[i].idin == id) {
              int out_id =
                  PinsLinks[i]
                      .idout; // Используем int, чтобы корректно обработать -1

              /* Защита от мусора или неинициализированных связей:
               * idout — логический ID, 0/-1 и значения вне пространства
               * физических пинов/Zigbee недопустимы. */
              if (out_id < 1 || out_id > ZBEE_ID_MAX) {
                continue;
              }

              /* Zigbee-слоты (ID NUMPIN+1..ZBEE_ID_MAX, т.е. 90..289):
               * раньше отсекались проверкой out_id >= NUMPIN и команда молча
               * терялась. Отправляем
               * их в outputQueue — StartOutputTask сам различает физический
               * пин/Zigbee и отбрасывает роль ZBEE_ROLE_SWITCH. */
              if (IsZigbeePin((uint16_t)out_id)) {
                if (out_id <= ZBEE_ID_MAX) {
                  data_pin_t data_pin = {0}; /* A3: локальная копия */
                  data_pin.id = out_id;
                  data_pin.action = action;
                  if (xQueueSend(outputQueueHandle, (void *)&data_pin, 0) !=
                      pdPASS) {
                    printf("Failed to send cascaded command %d for ZBEE ID %d "
                           "to queue\n",
                           action, out_id);
                  }
                }
                continue;
              }

              /* Если привязанное устройство это ШИМ (PWM) */
              int out_idx = out_id - 1;
              if (PinsConf[out_idx].topin == 5) {
                if (is_pin_in_autotune(out_idx)) continue; /* AutoTune lock */
                uint32_t pulse = 0;
                /* Вычисляем новое состояние для ШИМ */
                uint8_t new_state = action;
                if (action == 2) {
                  /* Для TOGGLE ШИМа нужно знать его текущее состояние.
                     Поскольку onoff может не отражать реальности, используем
                     логику из onoffid */
                  new_state = !PinsConf[out_idx]
                                   .onoff; // Инвертируем виртуальное состояние
                  PinsConf[out_idx].onoff = new_state;
                } else {
                  PinsConf[out_idx].onoff = action;
                }

                if (new_state != 0) {
                  pulse = (uint32_t)((uint64_t)PinsConf[out_idx].dvalue *
                                     PinsConf[out_idx].pwmmax / 100ULL);
                }
                __HAL_TIM_SET_COMPARE(&htim[out_idx],
                                      PinsInfo[out_idx].tim_channel, pulse);
              }
              /* Если обычное устройство (Реле и т.д.) */
              else {
                data_pin_t data_pin = {0}; /* A3: локальная копия */
                data_pin.id = out_id;
                data_pin.action = action;
                if (xQueueSend(outputQueueHandle, (void *)&data_pin, 0) !=
                    pdPASS) {
                  printf(
                      "Failed to send cascaded command %d for ID %d to queue\n",
                      action, out_id);
                }
              }
            }
          }
        } else {
          /* Обычное прямое управление для не-Switch пинов */
          /* SECURITY-пин (датчик) - вход: команда CMD меняет только On/Off
           * (выполнено в execute_commands), на GPIO ничего не пишем */
          if (PinsConf[pin_idx].topin == 10 && press_type &&
              strcmp(press_type, "CMD") == 0) {
            break;
          }
          /* Блокируем выполнение, если устройство отключено (onoff == 0),
             НО только если команда пришла извне (CMD), и это не PWM (у ШИМ onoff хранит текущее состояние) */
          if (PinsConf[pin_idx].topin != 5 && PinsConf[pin_idx].onoff == 0) {
             if (press_type && strcmp(press_type, "CMD") == 0) {
                 break;
             }
          }

          data_pin_t data_pin = {0}; /* A3: локальная копия */
          data_pin.id = id;
          data_pin.action = action;
          if (xQueueSend(outputQueueHandle, (void *)&data_pin, 0) != pdPASS) {
            printf("Failed to send command %d for ID %d to queue\n", action,
                   id);
          }
        }
        break;
      case 3:
      case 4:
      case 5:
        /* Кнопочные события (SC, DC, LP) уже выполнены через process_actions в
           GSM-обработчике. Сюда они попадают только ради отчётов в SMS. Просто
           игнорируем! */
        break;
      default:
        printf("Unknown action %d for ID %d\n", action, id);
        break;
      }
}

int action_str_walk(const char *action_str, action_tok_cb cb, void *ctx,
                    bool eval_cond) {
  if (action_str == NULL || action_str[0] == '\0' ||
      strcmp(action_str, "None") == 0) {
    return 0;
  }
  /* Используем стековый буфер вместо strdup (malloc) — макс. 125 байт из db.h
   */
  char str_buf[128];
  size_t slen = strlen(action_str);
  if (slen >= sizeof(str_buf))
    slen = sizeof(str_buf) - 1;
  memcpy(str_buf, action_str, slen);
  str_buf[slen] = '\0';
  char *saveptr = NULL;
  int found = 0;
  char *token = strtok_r(str_buf, ",", &saveptr);
  while (token != NULL) {
    /* Дополнительное условие срабатывания: "5:1?D2&DV3>50".
     * Разбираем ДО поиска '.', т.к. условие может содержать точку (T5.2). */
    const char *cond = NULL;
    {
      char *qmark = strchr(token, '?');
      if (qmark != NULL) {
        *qmark = '\0';
        cond = qmark + 1;
      }
    }
    if (eval_cond && cond != NULL && !cond_eval(cond)) {
      /* Условие ложно - пропускаем это действие */
      token = strtok_r(NULL, ",", &saveptr);
      continue;
    }
    int id = 0;
    int action = 0;
    int sub_idx = 0;
    /* Поддержка формата: 6:1, 93:2, 93.1:2 (sub-index для Zigbee триггеров) */
    int dot_pos = -1;
    for (int k = 0; token[k]; k++) {
      if (token[k] == '.') { dot_pos = k; break; }
    }
    if (dot_pos >= 0) {
      /* Есть десятичная часть: 93.1:2 */
      token[dot_pos] = '\0';
      id = atoi(token);
      token[dot_pos] = '.';
      sub_idx = atoi(token + dot_pos + 1);
      char *colon = strchr(token + dot_pos, ':');
      if (colon) {
        action = atoi(colon + 1);
      }
    } else {
      int result = sscanf(token, "%d:%d", &id, &action);
      if (result != 2) {
        token = strtok_r(NULL, ",", &saveptr);
        continue;
      }
    }

    if (action < 0 || action > 2) {
      token = strtok_r(NULL, ",", &saveptr);
      continue;
    }

    if (cb != NULL)
      cb(id, sub_idx, action, ctx);
    found++;
    token = strtok_r(NULL, ",", &saveptr);
  }
  return found;
}

void action_handler(uint16_t button_id, const char *action_str,
                    const char *press_type) {
  struct action_exec_ctx ctx;
  ctx.press_type = press_type;
  action_str_walk(action_str, action_exec_one, &ctx, true);
  (void)button_id;
}
/****************************** Sunrise/Sunset
 * *******************************/
void safe_split(const char *input, char *first_part, size_t first_max,
                char *second_part, size_t second_max, char delimiter) {
  const char *delim_pos = strchr(input, delimiter);
  if (delim_pos) {
    size_t first_part_len = (size_t)(delim_pos - input);
    if (first_part_len >= first_max)
      first_part_len = first_max - 1;
    strncpy(first_part, input, first_part_len);
    first_part[first_part_len] = '\0';
    strncpy(second_part, delim_pos + 1, second_max - 1);
    second_part[second_max - 1] = '\0';
  } else {
    strncpy(first_part, input, first_max - 1);
    first_part[first_max - 1] = '\0';
    second_part[0] = '\0';
  }
}

time_t parse_time(const char *time_str) {
  struct tm time_components = timez_copy;
  sscanf(time_str, "%d:%d", &time_components.tm_hour, &time_components.tm_min);
  time_components.tm_sec = 0;
  return mktime(&time_components);
}

void execute_actions(const char *actions, const char *event_type,
                     const char *current_time_str) {
  action_handler(0, actions,
                 event_type); // Первый аргумент 0, поскольку это не имеет
                              // значения для действий sunrise/sunset
}

void Check_SunriseSunset_Actions() {
  //    printf("DEBUG: Input timez: %02d:%02d:%02d\n", timez->tm_hour,
  //    timez->tm_min, timez->tm_sec);
  time_t curtime = mktime(&timez_copy);
  time_t srisetime = parse_time(SetSettings.sunrise);
  time_t ssettime = parse_time(SetSettings.sunset);
  char timestr[9];
  strftime(timestr, sizeof(timestr), "%H:%M:%S", &timez_copy);
  //    printf("Current time: %s\n", timestr);
  // Сброс флагов в начале нового дня
  if (curtime - lastchk >= 86400) { // 86400 seconds in a day
    srise_ok = false;
    sset_ok = false;
    //        printf("DEBUG: Reset daily flags\n");
  }
  lastchk = curtime;
  if (SetSettings.onsunrise && !srise_ok) {
    char offstr[20], acts[128];
    safe_split(SetSettings.srise_pins, offstr, sizeof(offstr), acts, sizeof(acts), '/');
    if (offstr[0] != '\0' && acts[0] != '\0') {
      int offset = atoi(offstr);
      time_t tgttime = srisetime + offset;
      char tgtstr[9];
      strftime(tgtstr, sizeof(tgtstr), "%H:%M:%S", localtime(&tgttime));
      //            printf("SUNRISE + offset: %s to execute actions: %s\n",
      //            tgtstr, acts);
      if (curtime >= tgttime && curtime - tgttime < 300) {
        execute_actions(acts, "Sunrise", timestr);
        srise_ok = true;
        printf("DEBUG: Executed sunrise actions \r\n");
      }
    } else {
      printf("Invalid sunrise settings \r\n");
    }
  } else if (!SetSettings.onsunrise) {
    //    printf("DEBUG: Sunrise actions are disabled \r\n");
  }
  if (SetSettings.onsunset && !sset_ok) {
    char offstr[20], acts[128];
    safe_split(SetSettings.sset_pins, offstr, sizeof(offstr), acts, sizeof(acts), '/');
    if (offstr[0] != '\0' && acts[0] != '\0') {
      int offset = atoi(offstr);
      time_t tgttime = ssettime + offset;
      char tgtstr[9];
      strftime(tgtstr, sizeof(tgtstr), "%H:%M:%S", localtime(&tgttime));
      //            printf("SUNSET + offset: %s to execute actions: %s\n",
      //            tgtstr, acts);
      if (curtime >= tgttime && curtime - tgttime < 300) {
        execute_actions(acts, "Sunset", timestr);
        sset_ok = true;
        printf("DEBUG: Executed sunset actions \r\n");
      }
    } else {
      printf("Invalid sunset settings \r\n");
    }
  } else if (!SetSettings.onsunset) {
    //    printf("DEBUG: Sunset actions are disabled \r\n");
  }
}
static void processPins_core(uint16_t i, uint8_t action);

void processPins(uint16_t i, uint8_t action) {
  if (IsZigbeePin(i)) {
    int links = 0;
    for (int a = 0; a < NUMPINLINKS; a++) {
      if (PinsLinks[a].idin == i) { links++; break; }
    }
    if (links == 0) {
      LOG_Z2M("processPins id=%u action=%u: no links in pintopin\r\n",
              (unsigned) i, (unsigned) action);
    }
  }
  processPins_core(i, action);
}

static void processPins_core(uint16_t i, uint8_t action) {
  // Защита от OOB-доступа к PinsConf[] (ZIGBEE PLAN B)
  if (i >= 1 && i <= NUMPIN) {
    if (PinsConf[i - 1].onoff == 0) {
      printf("[processPins] Switch %d DISABLED (master off), action %d blocked\r\n", i, action);
      return;
    }
  } else if (IsZigbeePin(i)) {
    int zbi = ZbeeIdx(i);
    if (zbi >= 0 && zbi < NUMZBEE && ZigbeeConf[zbi].onoff == 0) {
      printf("[processPins] Zigbee %d DISABLED (master off), action %d blocked\r\n", i, action);
      return;
    }
  } else {
    printf("[processPins] invalid pin ID %u\r\n", i);
    return;
  }
  for (int a = 0; a < NUMPINLINKS; a++) {
    if (PinsLinks[a].idin == i) {
      /* Условие на связь (библиотека условий): пропускаем ложные */
      if (!cond_eval_ref(PinsLinks[a].cond)) {
        continue;
      }
      /* Начальный проход по выключателям на старте: только выходы с режимом
       * Power On State = SWITCH (см. StartInputTask) */
      if (g_ponr_boot_pass && !ponr_boot_pass_allows(PinsLinks[a].idout)) {
        continue;
      }
      data_pin_t data_pin = {0};
      data_pin.id = PinsLinks[a].idout;
      data_pin.action = action;
      data_pin.cntrlid = i;
      if (xQueueSend(outputQueueHandle, (void *)&data_pin, 0) == pdPASS) {
        //				printf("Successfully sent to
        // queue\r\n");
      } else {
        printf("Failed to send to queue\r\n");
      }
    }
  }
}

void parse_monitoring_json(char *json, struct dbPinsConf *PinsConf,
                           const struct dbPinsInfo *PinsInfo, uint8_t count) {
  struct mg_str body = mg_str_n(json, strlen(json));
  int id = (int)mg_json_get_long(body, "$.id", -1);
  if (id < 1 || id > count) {
    printf("button ID out of bounds or not found %d\r\n", id);
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int pin_idx = id - 1;
  PinsConf[pin_idx].ptype = (uint8_t)mg_json_get_long(body, "$.ptype", PinsConf[pin_idx].ptype);
  char *action = mg_json_get_str(body, "$.action");
  if (action) {
    strncpy(PinsConf[pin_idx].sclick, action, sizeof(PinsConf[pin_idx].sclick) - 1);
    PinsConf[pin_idx].sclick[sizeof(PinsConf[pin_idx].sclick) - 1] = '\0';
    mg_free(action);
  }
  char *send_sms = mg_json_get_str(body, "$.send_sms");
  if (send_sms) {
    strncpy(PinsConf[pin_idx].send_sms, send_sms, sizeof(PinsConf[pin_idx].send_sms) - 1);
    PinsConf[pin_idx].send_sms[sizeof(PinsConf[pin_idx].send_sms) - 1] = '\0';
    mg_free(send_sms);
  }
  char *info = json_get_str_allow_empty(body, "$.info");
  if (info) {
    strncpy(PinsConf[pin_idx].info, info, sizeof(PinsConf[pin_idx].info) - 1);
    PinsConf[pin_idx].info[sizeof(PinsConf[pin_idx].info) - 1] = '\0';
    mg_free(info);
  }
  PinsConf[pin_idx].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", PinsConf[pin_idx].onoff);
  int usbnum = 1;
  xQueueSend(usbQueueHandle, &usbnum, 0);

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}

/* ─── POST /api/security/set: monitoring для виртуального пина (Zigbee-PIR) ───
 * id = NUMPIN + 1 + индекс слота (ZBEE_ID_BASE + zbi).
 * Действие хранится в пуле действий (sclick),
 * send_sms — флаг в слоте. ptype игнорируется: слот всегда PIR. */
static void parse_monitoring_json_zbee(const char *json, int zbi) {
  struct mg_str body = mg_str_n(json, strlen(json));

  ZigbeeConf[zbi].onoff =
      (uint8_t)mg_json_get_long(body, "$.onoff", ZigbeeConf[zbi].onoff);

  char *action = mg_json_get_str(body, "$.action");
  if (action) {
    if (action[0] != '\0' && strcmp(action, "None") != 0) {
      if (ZigbeeConf[zbi].action_pool_idx >= NUMACTIONPOOL) {
        ZigbeeConf[zbi].action_pool_idx = zbee_action_alloc();
      }
      uint8_t aidx = ZigbeeConf[zbi].action_pool_idx;
      if (aidx < NUMACTIONPOOL) {
        strncpy(ZigbeeActionPoolArr[aidx].sclick, action,
                sizeof(ZigbeeActionPoolArr[aidx].sclick) - 1);
        ZigbeeActionPoolArr[aidx]
            .sclick[sizeof(ZigbeeActionPoolArr[aidx].sclick) - 1] = '\0';
      } else {
        printf("monitoring zbee: action pool FULL, action dropped\r\n");
      }
    } else if (ZigbeeConf[zbi].action_pool_idx < NUMACTIONPOOL) {
      ZigbeeActionPoolArr[ZigbeeConf[zbi].action_pool_idx].sclick[0] = '\0';
    }
    mg_free(action);
  }

  char *send_sms = mg_json_get_str(body, "$.send_sms");
  if (send_sms) {
    ZigbeeConf[zbi].sec_send_sms = (strcmp(send_sms, "YES") == 0) ? 1 : 0;
    mg_free(send_sms);
  }

  char *info = json_get_str_allow_empty(body, "$.info");
  if (info) {
    strncpy(ZigbeeConf[zbi].zbee_label, info,
            sizeof(ZigbeeConf[zbi].zbee_label) - 1);
    ZigbeeConf[zbi].zbee_label[sizeof(ZigbeeConf[zbi].zbee_label) - 1] = '\0';
    mg_free(info);
  }

  uint32_t usbnum = 7; /* zigbee.ini */
  xQueueSend(usbQueueHandle, &usbnum, 0);
  mark_slice_dirty(&g_ver_security);

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}

/* ─── POST /api/security/set ─── */
void handle_security_set(struct mg_connection *c, struct mg_http_message *hm) {
  size_t len = hm->body.len;

  /* ── Валидация размера ── */
  if (len == 0) {
    mg_http_reply(c, 400, s_json_header,
                  "{\"status\":false,\"message\":\"Empty request body\"}");
    return;
  }
  if (len >= G_BODY_SIZE) {
    mg_http_reply(c, 413, s_json_header,
                  "{\"status\":false,\"message\":\"Payload too large\"}");
    return;
  }

  memcpy(g_body, hm->body.buf, len);
  g_body[len] = '\0';

  struct mg_str body = mg_str_n(hm->body.buf, len);
  char *type = mg_json_get_str(body, "$.type");
  if (type) {
    if (strcmp(type, "sim800l") == 0) {
      parse_sim800l_json(g_body);
    } else if (strcmp(type, "monitoring") == 0) {
      /* Строка действия датчика не должна обрезаться */
      const char *const act_paths[] = {"$.action"};
      const int act_limits[] = {125};
      if (reply_if_str_too_long(c, body, act_paths, act_limits, 1)) {
        mg_free(type);
        return;
      }
      int mid = (int)mg_json_get_long(body, "$.id", -1);
      if (IsZigbeePin(mid)) {
        parse_monitoring_json_zbee(g_body, ZbeeIdx(mid));
      } else {
        parse_monitoring_json(g_body, PinsConf, PinsInfo, NUMPIN);
      }
    }
    mg_free(type);
  }

  /* ── Ответ ── */
  char response[256];
  snprintf(response, sizeof(response),
           "{\"status\":true,\"message\":\"Received JSON data\",\"length\":%lu}",
           (unsigned long)len);

  mg_http_reply(c, 200, s_json_header, "%s", response);
  /* НЕТ pvPortMalloc / vPortFree */
}
/****************************** OneWire *******************************/
typedef struct {
  bool hitempac; // Флаг активности верхнего порога температуры
  bool lwtempac; // Флаг активности нижнего порога температуры
  bool hihumact; // Флаг активности верхнего порога влажности
  bool lwhumact; // Флаг активности нижнего порога влажности
} sensor_state_t;

/* process_actions() удалена.
 * Все вызовы переведены на action_handler(), который поддерживает:
 *  - каскадные связи PinsLinks
 *  - Switch-логику (topin==3)
 *  - управление PWM (тип 5)
 *  - проверки onoff / master enable / autotune.
 */

void check_DHT22_limits(void) {
  // Проверка DHT22 датчиков
  for (uint8_t pin = 0; pin < MAX_DHT22_P; pin++) {
    if (!dht22[pin].onoff || !dht22[pin].valid) {
      continue;
    }
    float temp = dht22[pin].temp;
    float humid = dht22[pin].humid;

    float t_hyst = 0.5f; // Гистерезис температуры
    float h_hyst = 2.0f; // Гистерезис влажности

    /* ── Проверка порогов температуры ── */
    if (dht22[pin].upt == dht22[pin].lowt) {
      if (temp >= (dht22[pin].upt + t_hyst)) {
        if (!dht22[pin].upflag) {
          dht22[pin].upflag = 1;
          dht22[pin].lowflag = 0;
          if (dht22[pin].actup[0] != '\0') {
            action_handler(pin, dht22[pin].actup, "DHT22_HIGH_T");
            { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
              char s_th[16]; fmt_float(s_th, sizeof(s_th), dht22[pin].upt + t_hyst, 4);
              printf("DHT22 Pin %d: Temperature HIGH trigger for %s: %s >= %s\n",
                   pin, dht22[pin].info, s_t, s_th); }
          }
        }
      } else if (temp <= (dht22[pin].lowt - t_hyst)) {
        if (!dht22[pin].lowflag) {
          dht22[pin].lowflag = 1;
          dht22[pin].upflag = 0;
          if (dht22[pin].actlow[0] != '\0') {
            action_handler(pin, dht22[pin].actlow, "DHT22_LOW_T");
            { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
              char s_tl[16]; fmt_float(s_tl, sizeof(s_tl), dht22[pin].lowt - t_hyst, 4);
              printf("DHT22 Pin %d: Temperature LOW trigger for %s: %s <= %s\n",
                   pin, dht22[pin].info, s_t, s_tl); }
          }
        }
      }
    } else {
      if (temp >= dht22[pin].upt) {
        if (!dht22[pin].upflag) {
          dht22[pin].upflag = 1;
          if (dht22[pin].actup[0] != '\0') {
            action_handler(pin, dht22[pin].actup, "DHT22_HIGH_T");
            { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
              char s_th[16]; fmt_float(s_th, sizeof(s_th), dht22[pin].upt, 4);
              printf("DHT22 Pin %d: Temperature HIGH trigger for %s: %s >= %s\n",
                   pin, dht22[pin].info, s_t, s_th); }
          }
        }
      } else if (temp <= (dht22[pin].upt - t_hyst)) {
        dht22[pin].upflag = 0;
      }

      if (temp <= dht22[pin].lowt) {
        if (!dht22[pin].lowflag) {
          dht22[pin].lowflag = 1;
          if (dht22[pin].actlow[0] != '\0') {
            action_handler(pin, dht22[pin].actlow, "DHT22_LOW_T");
            { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
              char s_tl[16]; fmt_float(s_tl, sizeof(s_tl), dht22[pin].lowt, 4);
              printf("DHT22 Pin %d: Temperature LOW trigger for %s: %s <= %s\n",
                   pin, dht22[pin].info, s_t, s_tl); }
          }
        }
      } else if (temp >= (dht22[pin].lowt + t_hyst)) {
        dht22[pin].lowflag = 0;
      }
    }

    /* ── Проверка порогов влажности ── */
    if (dht22[pin].uph == dht22[pin].lowh) {
      if (humid >= (dht22[pin].uph + h_hyst)) {
        if (!dht22[pin].uphflg) {
          dht22[pin].uphflg = 1;
          dht22[pin].lowhflg = 0;
          if (dht22[pin].actuh[0] != '\0') {
            action_handler(pin, dht22[pin].actuh, "DHT22_HIGH_H");
            { char s_h[16]; fmt_float(s_h, sizeof(s_h), humid, 4);
              char s_hh[16]; fmt_float(s_hh, sizeof(s_hh), dht22[pin].uph + h_hyst, 4);
              printf("DHT22 Pin %d: Humidity HIGH trigger for %s: %s >= %s\n",
                   pin, dht22[pin].info, s_h, s_hh); }
          }
        }
      } else if (humid <= (dht22[pin].lowh - h_hyst)) {
        if (!dht22[pin].lowhflg) {
          dht22[pin].lowhflg = 1;
          dht22[pin].uphflg = 0;
          if (dht22[pin].actlh[0] != '\0') {
            action_handler(pin, dht22[pin].actlh, "DHT22_LOW_H");
            { char s_h[16]; fmt_float(s_h, sizeof(s_h), humid, 4);
              char s_hl[16]; fmt_float(s_hl, sizeof(s_hl), dht22[pin].lowh - h_hyst, 4);
              printf("DHT22 Pin %d: Humidity LOW trigger for %s: %s <= %s\n",
                   pin, dht22[pin].info, s_h, s_hl); }
          }
        }
      }
    } else {
      if (humid >= dht22[pin].uph) {
        if (!dht22[pin].uphflg) {
          dht22[pin].uphflg = 1;
          if (dht22[pin].actuh[0] != '\0') {
            action_handler(pin, dht22[pin].actuh, "DHT22_HIGH_H");
            { char s_h[16]; fmt_float(s_h, sizeof(s_h), humid, 4);
              char s_hh[16]; fmt_float(s_hh, sizeof(s_hh), dht22[pin].uph, 4);
              printf("DHT22 Pin %d: Humidity HIGH trigger for %s: %s >= %s\n",
                   pin, dht22[pin].info, s_h, s_hh); }
          }
        }
      } else if (humid <= (dht22[pin].uph - h_hyst)) {
        dht22[pin].uphflg = 0;
      }

      if (humid <= dht22[pin].lowh) {
        if (!dht22[pin].lowhflg) {
          dht22[pin].lowhflg = 1;
          if (dht22[pin].actlh[0] != '\0') {
            action_handler(pin, dht22[pin].actlh, "DHT22_LOW_H");
            { char s_h[16]; fmt_float(s_h, sizeof(s_h), humid, 4);
              char s_hl[16]; fmt_float(s_hl, sizeof(s_hl), dht22[pin].lowh, 4);
              printf("DHT22 Pin %d: Humidity LOW trigger for %s: %s <= %s\n",
                   pin, dht22[pin].info, s_h, s_hl); }
          }
        }
      } else if (humid >= (dht22[pin].lowh + h_hyst)) {
        dht22[pin].lowhflg = 0;
      }
    }
  }
}

onewire_config_t *ow_conf = NULL;  /* выделяется в DTCM в zagotovka_dtcm_init() */

void init_ds18b20(OneWire_t *OneWire, GPIO_TypeDef *OneWirePort,
                  uint16_t OneWirePin, uint8_t *owflag, uint8_t *temp_cnt,
                  uint8_t pin_id, uint8_t pin_index) {
  *owflag = 0;
  *temp_cnt = 0;
  uint8_t OneWireDevices;

  //	printf("\r\n[DEBUG] Starting OneWire initialization for pin ID %d (index
  //%d)...\r\n", pin_id, pin_index);
  // Сразу устанавливаем флаг, так как пин уже проверен
  *owflag = 1;

  uint8_t Ds18b20TryToFind = 5;
  do {
	  /* 1-Wire использует DWT->CYCCNT, а не TIM1: TIM1 перенастраивается кодом ШИМ
	   * (PSC/ARR зависят от заданной частоты), поэтому его тик не равен 1 мкс. */
    OneWire_Init(OneWire, OneWirePort, OneWirePin);
    *temp_cnt = 0;
    osDelay(3000);

    /* ── ДИАГНОСТИКА физического уровня шины ── */
    {
      uint8_t idle_high =
          (HAL_GPIO_ReadPin(OneWirePort, OneWirePin) == GPIO_PIN_SET) ? 1 : 0;
      uint8_t presence = OneWire_Reset(OneWire);   /* 0 = датчик ответил */
      printf("[OW-DIAG] pin %d try %d/5: idle=%s presence=%s\r\n",
             pin_id, 6 - Ds18b20TryToFind,
             idle_high ? "HIGH" : "LOW",
             presence == 0 ? "YES" : "NO");
      OneWire_Diag(OneWire, pin_id);
    }

    OneWireDevices = OneWire_First(OneWire);

    while (OneWireDevices) {
      osDelay(100);
      (*temp_cnt)++;
      OneWire_GetFullROM(OneWire, pin_index, *temp_cnt - 1);
      //			printf("[DEBUG] Found sensor %d, address: ",
      //*temp_cnt);			for (int j = 0; j < 8; j++) {
      // printf("%04X ", ds18b20[pin_index].sensors[*temp_cnt - 1].addr[j]);
      //			}
      //			printf("\r\n");
      OneWireDevices = OneWire_Next(OneWire);
    }

    if (*temp_cnt != 0) {
      ds18b20[pin_index].numsens = *temp_cnt; // Обновлено
      //			printf("[DEBUG] Total sensors found on pin %d:
      //%d\r\n", pin_id, *temp_cnt);
      break;
    } else {
      //			printf("[DEBUG] No sensors found on pin %d,
      // attempt %d of %d\r\n", pin_id, 5 - Ds18b20TryToFind + 1, 5);
    }
    Ds18b20TryToFind--;
  } while (Ds18b20TryToFind > 0);

  if (*temp_cnt == 0) {
    printf("[ERROR] Failed to find any sensors on pin %d!\r\n", pin_id);
    *owflag = 0;
  } else {
    for (uint8_t i = 0; i < *temp_cnt; i++) {
      osDelay(50);
      //			printf("[DEBUG] Configuring sensor %d on pin
      //%d...\r\n", i + 1, pin_id);			printf("[DEBUG] Sensor
      //%d address: ", i + 1);			for (int j = 0; j < 8;
      // j++) {
      // printf("%04X ", ds18b20[pin_index].sensors[i].addr[j]);  // Обновлено
      //			}
      //			printf("\r\n");
      DS18B20_SetResolution(OneWire,
                            ds18b20[pin_index].sensors[i].addr, // Обновлено
                            DS18B20_Resolution_12bits);
      osDelay(50);
      DS18B20_DisableAlarmTemperature(
          OneWire, ds18b20[pin_index].sensors[i].addr); // Обновлено
      //			printf("[DEBUG] Sensor %d on pin %d configured
      // successfully\r\n", i + 1, pin_id);
    }
    //		printf("[DEBUG] All sensors on pin %d configured\r\n",
    // pin_id);
  }
}
void process_ds18b20(OneWire_t *OneWire, uint8_t owflag, uint8_t pin) {
  if (pin >= MAX_DS18B20_P || ds18b20[pin].numsens == 0) {
    return;
  }

  if (owflag && ds18b20[pin].onoff) {
    /* ── 1. Проверяем, жива ли шина (OneWire Reset) ── */
    uint8_t presence = OneWire_Reset(OneWire);
    if (presence != 0) {
      /* Нет ответа от устройств — шина оборвана или датчики не отвечают */
      ds18b20[pin].error_cnt++;
      if (ds18b20[pin].error_cnt == 1) {
        printf("[WARN] DS18B20 bus %s (pin idx %d): no presence pulse!\r\n",
               ds18b20[pin].pin, pin);
      }
      /* Помечаем все сенсоры невалидными */
      for (uint8_t s = 0; s < ds18b20[pin].numsens && s < MAX_DS18B20_PER_PIN;
           s++) {
        ds18b20[pin].sensors[s].valid = false;
      }
      /* Авто-отключение шины при DS18B20_MAX_BUS_ERRORS подряд */
      if (ds18b20[pin].error_cnt >= DS18B20_MAX_BUS_ERRORS) {
        ds18b20[pin].onoff = 0;
        ds18b20[pin].auto_disabled = 1;
        printf("[WARN] DS18B20 bus %s (pin idx %d): AUTO-DISABLED after %d "
               "consecutive errors! "
               "Will retry in %d sec.\r\n",
               ds18b20[pin].pin, pin, ds18b20[pin].error_cnt,
               DS18B20_REINIT_INTERVAL_MS / 1000);
      }
      osDelay(100);
      return;
    }

    /* ── 2. Запускаем конверсию ── */
    DS18B20_StartAll(OneWire);
    uint32_t start_time = HAL_GetTick();
    bool conversion_ok = false;
    while (1) {
      if (DS18B20_AllDone(OneWire)) {
        conversion_ok = true;
        break;
      }
      if ((HAL_GetTick() - start_time) >= _DS18B20_CONVERT_TIMEOUT_MS) {
        break;
      }
      osDelay(10);
    }

    if (!conversion_ok) {
      /* Конверсия не завершилась — НЕ пытаемся читать, чтобы не зависнуть */
      printf("[ERROR] Conversion timeout on pin %s (index %d)!\r\n",
             ds18b20[pin].pin, pin);
      ds18b20[pin].error_cnt++;
      for (uint8_t s = 0; s < ds18b20[pin].numsens && s < MAX_DS18B20_PER_PIN;
           s++) {
        ds18b20[pin].sensors[s].valid = false;
      }
      /* Авто-отключение при слишком многих подряд ошибках */
      if (ds18b20[pin].error_cnt >= DS18B20_MAX_BUS_ERRORS) {
        ds18b20[pin].onoff = 0;
        ds18b20[pin].auto_disabled = 1;
        printf("[WARN] DS18B20 bus %s (pin idx %d): AUTO-DISABLED after %d "
               "errors!\r\n",
               ds18b20[pin].pin, pin, ds18b20[pin].error_cnt);
      }
      osDelay(10);
      return;
    }

    /* ── 3. Чтение датчиков (только если конверсия успешна) ── */
    bool any_valid = false;
    for (uint8_t sens = 0;
         sens < ds18b20[pin].numsens && sens < MAX_DS18B20_PER_PIN; sens++) {
      osDelay(5);
      float temp;
      bool valid =
          DS18B20_Read(OneWire, ds18b20[pin].sensors[sens].addr, &temp);

      if (valid) {
        any_valid = true;
        ds18b20[pin].sensors[sens].temp = temp;
        ds18b20[pin].sensors[sens].valid = true;
        ds18b20[pin].sensors[sens].errorflg = false; /* сброс флага ошибки */
        check_ds18b20_changes(pin, sens); // Проверка изменений temp для mqtt
        float upt = ds18b20[pin].sensors[sens].upt;
        float lowt = ds18b20[pin].sensors[sens].lowt;

        float t_hyst = 0.5f;

        if (upt == lowt) {
          // Режим термостата с одной точкой
          if (temp >= (upt + t_hyst)) {
            if (!ds18b20[pin].sensors[sens].upflag) {
              ds18b20[pin].sensors[sens].upflag = 1;
              ds18b20[pin].sensors[sens].lowflag = 0;
              if (ds18b20[pin].sensors[sens].actup[0] != '\0') {
                { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
                  char s_th[16]; fmt_float(s_th, sizeof(s_th), upt + t_hyst, 4);
                  printf("DS18B20 Pin %d, Sensor %d Temperature HIGH trigger for %s: %s >= %s\n",
                       pin, sens, ds18b20[pin].sensors[sens].info, s_t, s_th); }
                action_handler(pin, ds18b20[pin].sensors[sens].actup, "DS18B20_HIGH_T");
              }
            }
          } else if (temp <= (lowt - t_hyst)) {
            if (!ds18b20[pin].sensors[sens].lowflag) {
              ds18b20[pin].sensors[sens].lowflag = 1;
              ds18b20[pin].sensors[sens].upflag = 0;
              if (ds18b20[pin].sensors[sens].actlow[0] != '\0') {
                { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
                  char s_tl[16]; fmt_float(s_tl, sizeof(s_tl), lowt - t_hyst, 4);
                  printf("DS18B20 Pin %d, Sensor %d with "
                       "address:%02X%02X%02X%02X%02X%02X%02X%02X Temperature LOW "
                       "trigger for %s: %s <= %s\n",
                       pin, sens, ds18b20[pin].sensors[sens].addr[0],
                       ds18b20[pin].sensors[sens].addr[1], ds18b20[pin].sensors[sens].addr[2],
                       ds18b20[pin].sensors[sens].addr[3], ds18b20[pin].sensors[sens].addr[4],
                       ds18b20[pin].sensors[sens].addr[5], ds18b20[pin].sensors[sens].addr[6],
                       ds18b20[pin].sensors[sens].addr[7], ds18b20[pin].sensors[sens].info, s_t, s_tl); }
                action_handler(pin, ds18b20[pin].sensors[sens].actlow, "DS18B20_LOW_T");
              }
            }
          }
        } else {
          // Независимые пороги
          if (temp >= upt) {
            if (!ds18b20[pin].sensors[sens].upflag) {
              ds18b20[pin].sensors[sens].upflag = 1;
              if (ds18b20[pin].sensors[sens].actup[0] != '\0') {
                { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
                  char s_th[16]; fmt_float(s_th, sizeof(s_th), upt, 4);
                  printf("DS18B20 Pin %d, Sensor %d Temperature HIGH trigger for %s: %s >= %s\n",
                       pin, sens, ds18b20[pin].sensors[sens].info, s_t, s_th); }
                action_handler(pin, ds18b20[pin].sensors[sens].actup, "DS18B20_HIGH_T");
              }
            }
          } else if (temp <= (upt - t_hyst)) {
            ds18b20[pin].sensors[sens].upflag = 0;
          }

          if (temp <= lowt) {
            if (!ds18b20[pin].sensors[sens].lowflag) {
              ds18b20[pin].sensors[sens].lowflag = 1;
              if (ds18b20[pin].sensors[sens].actlow[0] != '\0') {
                { char s_t[16]; fmt_float(s_t, sizeof(s_t), temp, 4);
                  char s_tl[16]; fmt_float(s_tl, sizeof(s_tl), lowt, 4);
                  printf("DS18B20 Pin %d, Sensor %d with "
                       "address:%02X%02X%02X%02X%02X%02X%02X%02X Temperature LOW "
                       "trigger for %s: %s <= %s\n",
                       pin, sens, ds18b20[pin].sensors[sens].addr[0],
                       ds18b20[pin].sensors[sens].addr[1], ds18b20[pin].sensors[sens].addr[2],
                       ds18b20[pin].sensors[sens].addr[3], ds18b20[pin].sensors[sens].addr[4],
                       ds18b20[pin].sensors[sens].addr[5], ds18b20[pin].sensors[sens].addr[6],
                       ds18b20[pin].sensors[sens].addr[7], ds18b20[pin].sensors[sens].info, s_t, s_tl); }
                action_handler(pin, ds18b20[pin].sensors[sens].actlow, "DS18B20_LOW_T");
              }
            }
          } else if (temp >= (lowt + t_hyst)) {
            ds18b20[pin].sensors[sens].lowflag = 0;
          }
        }
      } else {
        ds18b20[pin].sensors[sens].valid = false;
        if (!ds18b20[pin].sensors[sens].errorflg) {
          printf("[ERROR] Failed to read sensor %d on pin %s! Status: "
                 "valid=%d\r\n",
                 sens + 1, ds18b20[pin].pin, valid);
          ds18b20[pin].sensors[sens].errorflg = true;
        }
      }
    }

    /* ── 4. Обновление счётчика ошибок ── */
    if (any_valid) {
      ds18b20[pin].error_cnt = 0; /* Сброс — шина работает */
    } else {
      ds18b20[pin].error_cnt++;
      if (ds18b20[pin].error_cnt >= DS18B20_MAX_BUS_ERRORS) {
        ds18b20[pin].onoff = 0;
        ds18b20[pin].auto_disabled = 1;
        printf("[WARN] DS18B20 bus %s (pin idx %d): AUTO-DISABLED - all "
               "sensors invalid %d times!\r\n",
               ds18b20[pin].pin, pin, ds18b20[pin].error_cnt);
      }
    }
    osDelay(1);
  }
}

void print_all_sensors_data(void) {
  bool has_sens = false;

  // Обработка DS18B20 датчиков
  for (uint8_t pin = 0; pin < MAX_DS18B20_P; pin++) {
    if (!ds18b20[pin].onoff) {
      continue; // Пропускаем неактивные пины
    }

    if (ds18b20[pin].numsens > 0) {
      has_sens = true;
      printf("\r\nDS18B20 Pin[%s] sensors:\r\n", ds18b20[pin].pin);

      for (uint8_t i = 0; i < ds18b20[pin].numsens && i < MAX_DS18B20_PER_PIN;
           i++) {
        if (ds18b20[pin].sensors[i].valid) {
          { char s_t[16];  fmt_float(s_t,  sizeof(s_t),  ds18b20[pin].sensors[i].temp, 5);
            char s_lo[16]; fmt_float(s_lo, sizeof(s_lo), ds18b20[pin].sensors[i].lowt, 2);
            char s_hi[16]; fmt_float(s_hi, sizeof(s_hi), ds18b20[pin].sensors[i].upt,  2);
            printf(
              "ROM:%02X%02X%02X%02X%02X%02X%02X%02X Sensor[%d] temp = %s "
              "Limits: %s to %s C Info:",
              ds18b20[pin].sensors[i].addr[0], ds18b20[pin].sensors[i].addr[1],
              ds18b20[pin].sensors[i].addr[2], ds18b20[pin].sensors[i].addr[3],
              ds18b20[pin].sensors[i].addr[4], ds18b20[pin].sensors[i].addr[5],
              ds18b20[pin].sensors[i].addr[6], ds18b20[pin].sensors[i].addr[7],
              i, s_t, s_lo, s_hi); }
          if (ds18b20[pin].sensors[i].info[0] != '\0') {
            printf("%s\r\n", ds18b20[pin].sensors[i].info);
          }
        } else {
          printf("  Sensor[%d] = ERROR (invalid reading)\r\n", i);
        }
      }
    }
  }

  // Обработка DHT22 датчиков
  for (uint8_t pin = 0; pin < MAX_DHT22_P; pin++) {
    if (!dht22[pin].onoff) {
      continue; // Пропускаем неактивные пины
    }

    has_sens = true;
    printf("\r\nDHT22 Pin[%s] sensor:\r\n", dht22[pin].pin);

    if (dht22[pin].valid) {
      { char s_t[16]; fmt_float(s_t, sizeof(s_t), dht22[pin].temp, 5);
        char s_h[16]; fmt_float(s_h, sizeof(s_h), dht22[pin].humid, 5);
        printf("  Temperature = %s C, Humidity = %s%%\r\n", s_t, s_h); }

      // Вывод информации о пределах
      { char s_lo[16]; fmt_float(s_lo, sizeof(s_lo), dht22[pin].lowt, 2);
        char s_hi[16]; fmt_float(s_hi, sizeof(s_hi), dht22[pin].upt, 2);
        printf("    Temperature limits: %s to %s C\r\n", s_lo, s_hi); }
      { char s_lo[16]; fmt_float(s_lo, sizeof(s_lo), dht22[pin].lowh, 2);
        char s_hi[16]; fmt_float(s_hi, sizeof(s_hi), dht22[pin].uph, 2);
        printf("    Humidity limits: %s to %s %%\r\n", s_lo, s_hi); }
      if (dht22[pin].info[0] != '\0') {
        printf("    Info: %s\r\n", dht22[pin].info);
      }
    } else {
      printf("  Sensor = ERROR (invalid reading)\r\n");
    }
  }

  if (!has_sens) {
    printf("\r\nNo active sensors found!\r\n");
  }
  printf("\r\n");
}

void DWT_Init(void) {
  // Включаем счетчик циклов DWT
  CoreDebug->DEMCR |=
      CoreDebug_DEMCR_TRCENA_Msk; // Включаем модуль ядра Cortex-M7, который
                                  // включает счетчик циклов DWT.
  DWT->LAR = 0xC5ACCE55;
  DWT->CYCCNT = 0;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

void delay_us(uint32_t us) {
  uint32_t start = DWT->CYCCNT;
  uint32_t cycles = us * (SystemCoreClock / 1000000);
  while ((DWT->CYCCNT - start) < cycles)
    ; /* overflow-safe: unsigned subtraction wraps correctly */
}
/********************** END  DWT ****************************/
// Функция для конвертации строки пина в GPIO_PIN_x
uint16_t get_gpio_pin_number(const char *pin_str) {
  // Ожидаем формат "PCx" где x - номер пина
  if (strlen(pin_str) < 3)
    return 0;

  int pin_num = atoi(&pin_str[2]); // Получаем число после PC
  return GPIO_PIN_0 << pin_num;    // Преобразуем в GPIO_PIN_x
}

// Функция для получения GPIO порта из строки
GPIO_TypeDef *get_gpio_port(const char *pin_str) {
  if (strlen(pin_str) < 2)
    return NULL;

  switch (pin_str[1]) {
  case 'A':
    return GPIOA;
  case 'B':
    return GPIOB;
  case 'C':
    return GPIOC;
  case 'D':
    return GPIOD;
  case 'E':
    return GPIOE;
  case 'F':
    return GPIOF;
  default:
    return NULL;
  }
}

void DHT22_Init(uint8_t index, uint8_t id) {
  dht22[index].id = id;
  strncpy(dht22[index].pin, PinsInfo[id - 1].pins, sizeof(dht22[index].pin) - 1);
  dht22[index].onoff = 1;
  dht22[index].typsensr = 2; // DHT22
  dht22[index].lastread = 0;

  GPIO_TypeDef *port = PinsInfo[id - 1].gpio_name; // GPIOF
  uint16_t pin = PinsInfo[id - 1].hal_pin;         // GPIO_PIN_6

  GPIO_InitTypeDef GPIO_InitStructPrivate = {0};
  GPIO_InitStructPrivate.Pin = pin;
  GPIO_InitStructPrivate.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStructPrivate.Speed = GPIO_SPEED_FREQ_LOW;
  GPIO_InitStructPrivate.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(port, &GPIO_InitStructPrivate);

  HAL_GPIO_WritePin(port, pin, GPIO_PIN_SET);
}

uint8_t DHT22_Start(uint8_t index) {
  uint8_t Response = 0;
  if (!IsPinId(dht22[index].id)) return 0; // Safety check
  GPIO_TypeDef *port = PinsInfo[dht22[index].id - 1].gpio_name;
  uint16_t pin = PinsInfo[dht22[index].id - 1].hal_pin;
  if (!port) return 0; // Protection against uninitialized pins
  GPIO_InitTypeDef GPIO_InitStructPrivate = {0};
  GPIO_InitStructPrivate.Pin = pin;
  GPIO_InitStructPrivate.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStructPrivate.Speed = GPIO_SPEED_FREQ_LOW;
  GPIO_InitStructPrivate.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(port, &GPIO_InitStructPrivate);

  HAL_GPIO_WritePin(port, pin, GPIO_PIN_RESET);
  delay_us(1500);

  taskENTER_CRITICAL();
  HAL_GPIO_WritePin(port, pin, GPIO_PIN_SET);
  delay_us(30);
  GPIO_InitStructPrivate.Mode = GPIO_MODE_INPUT;
  GPIO_InitStructPrivate.Pull = GPIO_PULLUP;
  HAL_GPIO_Init(port, &GPIO_InitStructPrivate);

  // Ожидаем, пока датчик прижмет линию к LOW (таймаут 100 мкс)
  uint32_t t_start = DWT->CYCCNT;
  uint32_t t_cycles = 100 * (SystemCoreClock / 1000000);
  while (HAL_GPIO_ReadPin(port, pin) && (DWT->CYCCNT - t_start) < t_cycles) {
  }

  // Если датчик прижал линию, ждем пока он ее отпустит (таймаут 150 мкс)
  if (!HAL_GPIO_ReadPin(port, pin)) {
    t_start = DWT->CYCCNT;
    t_cycles = 150 * (SystemCoreClock / 1000000);
    while (!HAL_GPIO_ReadPin(port, pin) && (DWT->CYCCNT - t_start) < t_cycles) {
    }

    // Если датчик отпустил линию, ждем спада перед началом передачи данных (таймаут 150 мкс)
    if (HAL_GPIO_ReadPin(port, pin)) {
      t_start = DWT->CYCCNT;
      t_cycles = 150 * (SystemCoreClock / 1000000);
      while (HAL_GPIO_ReadPin(port, pin) && (DWT->CYCCNT - t_start) < t_cycles) {
      }
      Response = 1;
    }
  }

  taskEXIT_CRITICAL();
  return Response;
}

uint8_t DHT22_Read(uint8_t index) {
  if (!IsPinId(dht22[index].id)) return 0; // Safety check
  GPIO_TypeDef *port = PinsInfo[dht22[index].id - 1].gpio_name;
  uint16_t pin = PinsInfo[dht22[index].id - 1].hal_pin;
  if (!port) return 0; // Protection against uninitialized pins
  uint8_t data = 0;
  for (uint8_t i = 0; i < 8; i++) {
    taskENTER_CRITICAL();
    // 1. Ожидаем перехода линии в HIGH (начало полезного сигнала бита)
    uint32_t t_start = DWT->CYCCNT;
    uint32_t t_cycles = 100 * (SystemCoreClock / 1000000);
    while (!HAL_GPIO_ReadPin(port, pin) && (DWT->CYCCNT - t_start) < t_cycles) {
    }

    uint32_t t_rise = DWT->CYCCNT;

    // 2. Ожидаем спада линии в LOW (конец полезного сигнала бита)
    while (HAL_GPIO_ReadPin(port, pin) && (DWT->CYCCNT - t_rise) < t_cycles) {
    }

    uint32_t t_fall = DWT->CYCCNT;
    taskEXIT_CRITICAL();

    // Измеряем длительность HIGH-импульса в микросекундах
    uint32_t high_us = (t_fall - t_rise) / (SystemCoreClock / 1000000);

    // По спецификации DHT22: HIGH импульс ~26-28 мкс - это '0', ~70 мкс - это '1'.
    // Используем порог 40 мкс для надежной дискриминации.
    if (high_us > 40) {
      data |= (1 << (7 - i));
    }
  }
  return data;
}

void process_dht22(uint8_t indx) {
  uint32_t tnow = HAL_GetTick();
  if (tnow - dht22[indx].lastread < 2000) { // 2с: снижает вероятность в 4 раза попадания в окно ETH DMA
    return;
  }
  dht22[indx].lastread = tnow;

  /* Suspend scheduler to prevent task preemption during the ~5ms DHT22
   * bit-banging transaction. DHT22_Start/DHT22_Read use per-bit
   * taskENTER_CRITICAL() for sub-100us timing precision — between bits
   * interrupts are enabled, giving ETH DMA/SysTick their service windows. */

  /* Retry: до 3 попыток чтения при checksum error.
   * Пауза 10мс между попытками — датчик успевает восстановиться. */
#define DHT22_MAX_RETRIES 3 // Количество попыток
  uint8_t response = 0;
  uint8_t data[5] = {0};
  bool checksum_ok = false;

  for (uint8_t attempt = 0; attempt < DHT22_MAX_RETRIES && !checksum_ok; attempt++) {
    if (attempt > 0) {
      osDelay(10); // Пауза между повторными попытками
    }

    vTaskSuspendAll();

    response = DHT22_Start(indx);
    if (response) {
      for (uint8_t i = 0; i < 5; i++) {
        data[i] = DHT22_Read(indx);
      }
    }

    xTaskResumeAll();

    if (response &&
        (data[4] == ((data[0] + data[1] + data[2] + data[3]) & 0xFF))) {
      checksum_ok = true;
    }
  }

  /* Обработка данных — ВНЕ критической секции */
  if (checksum_ok) {
    dht22[indx].humid = ((data[0] << 8) | data[1]) / 10.0f;

    int16_t temp = (data[2] & 0x7F) << 8 | data[3];
    if (data[2] & 0x80) {
      temp = -temp;
    }
    dht22[indx].temp = temp / 10.0f;
    dht22[indx].valid = true;
    dht22[indx].errflag = false;
    check_dht22_changes(indx); // Проверка изменений temp для mqtt
  } else if (response) {
    /* Датчик ответил, но checksum не прошёл после всех попыток */
    if (!dht22[indx].errflag) {
      printf("DHT22_%d: Checksum error (all %d attempts failed)\r\n", indx,
             DHT22_MAX_RETRIES);
      dht22[indx].errflag = true;
    }
    dht22[indx].valid = false;
  } else {
    if (!dht22[indx].errflag) {
      dht22[indx].errflag = true;
      printf("DHT22_%d: No response detected\r\n", indx);
    }
    dht22[indx].valid = false;
  }
}

/**********************************************/
char *pars_temp_sensors(char *buffer, int buffer_size) {
  int offset = 0;
  // Начало JSON
  offset += snprintf(buffer + offset, buffer_size - offset, "{");
  // Обработка DS18B20
  offset += snprintf(buffer + offset, buffer_size - offset, "\"ds18b20\":[");
  int first_ds = 1;
  for (uint8_t i = 0; i < MAX_DS18B20_P; i++) {
    if (ds18b20[i].typsensr == 1) {
      for (uint8_t j = 0; j < ds18b20[i].numsens; j++) {
        if (ds18b20[i].sensors[j].valid == true) {
          if (!first_ds) {
            offset += snprintf(buffer + offset, buffer_size - offset, ",");
          }
          { char s_t[16]; fmt_float(s_t, sizeof(s_t), ds18b20[i].sensors[j].temp, 2);
            offset += snprintf(
              buffer + offset, buffer_size - offset,
              "{\"addr\":\"%02X%02X%02X%02X%02X%02X%02X%02X\",\"temp\":%s}",
              ds18b20[i].sensors[j].addr[0], ds18b20[i].sensors[j].addr[1],
              ds18b20[i].sensors[j].addr[2], ds18b20[i].sensors[j].addr[3],
              ds18b20[i].sensors[j].addr[4], ds18b20[i].sensors[j].addr[5],
              ds18b20[i].sensors[j].addr[6], ds18b20[i].sensors[j].addr[7],
              s_t); }
          first_ds = 0;
        }
      }
    }
  }
  offset += snprintf(buffer + offset, buffer_size - offset, "],");
  // Обработка DHT22
  offset += snprintf(buffer + offset, buffer_size - offset, "\"dht22\":[");
  int first_dht = 1;
  for (uint8_t i = 0; i < MAX_DHT22_P; i++) {
    if (dht22[i].typsensr == 2 && dht22[i].valid == true) {
      if (!first_dht) {
        offset += snprintf(buffer + offset, buffer_size - offset, ",");
      }
      { char s_t[16]; fmt_float(s_t, sizeof(s_t), dht22[i].temp, 2);
        char s_h[16]; fmt_float(s_h, sizeof(s_h), dht22[i].humid, 2);
        offset += snprintf(buffer + offset, buffer_size - offset,
                         "{\"id\":%d,\"temp\":%s,\"humidity\":%s}",
                         dht22[i].id, s_t, s_h); }
      first_dht = 0;
    }
  }
  offset += snprintf(buffer + offset, buffer_size - offset, "]}");
  return buffer;
}
/******************** Moon **************************/
// Optimized Julian Date calculation
double calculateJulianDate(DateTime dt) {
  int32_t y = dt.year;
  int32_t m = dt.month;
  if (m <= 2) {
    y--;
    m += 12;
  }

  int32_t a = y / 100;
  int32_t b = 2 - a + (a / 4);

  double jd = (int32_t)(365.25 * (y + 4716)) + (int32_t)(30.6001 * (m + 1)) +
              dt.day + b - 1524.5;

  jd += dt.hour / 24.0 + dt.minute / 1440.0 + dt.second / 86400.0;
  return jd;
}

double calculateNextFullMoon(double jd) {
  double k = floor((jd - 2451550.09766) / 29.530588861);
  double T, T2, T3, T4;
  double E, M, Ms, F;
  double W1, W2;
  double jde;

  k = k - 0.5;

  do {
    k++;
    // Увеличена точность расчета T
    T = k / 1236.85;
    T2 = T * T;
    T3 = T2 * T;
    T4 = T3 * T;

    // Уточненные коэффициенты
    jde = 2451550.09765 + k * 29.530588861 + 0.000154374 * T2 -
          0.000000150 * T3 + 0.000000000730 * T4;

    // Учет периодических возмущений с повышенной точностью
    E = 1.0 - 0.002516 * T - 0.0000074 * T2;
    M = RAD * fmod(2.5534 + 29.10535669 * k - 0.0000014 * T2 - 0.00000011 * T3,
                   360.0);
    Ms = RAD * fmod(201.5643 + 385.81693528 * k + 0.0107582 * T2 +
                        0.00001238 * T3 - 0.000000058 * T4,
                    360.0);
    F = RAD * fmod(160.7108 + 390.67050274 * k - 0.0016118 * T2 -
                       0.00000227 * T3 + 0.000000011 * T4,
                   360.0);

    // Уточненные коэффициенты периодических возмущений
    jde += -0.407020 * sin(Ms) + 0.172410 * E * sin(M) +
           0.016080 * sin(2 * Ms) + 0.010390 * sin(2 * F) +
           0.007390 * E * sin(Ms - M) - 0.005140 * E * sin(Ms + M) +
           0.002080 * E * E * sin(2 * M) +
           0.001900 * sin(Ms - 2 * F); // Добавлен дополнительный член

    W1 = 0.003060 - 0.000380 * E * cos(M) + 0.000260 * cos(Ms) -
         0.000020 * cos(Ms - M) + 0.000020 * cos(Ms + M);
    W2 = 0.004360 * sin(Ms) + 0.000250 * sin(M);

    jde += W1 * sin(F) + W2;

  } while (jde <= jd);

  return jde;
}

void calculateMoonPhase(DateTime current, DateTime *next) {
  double jdNow = calculateJulianDate(current);
  double jdNext = calculateNextFullMoon(jdNow);
  double daysUntil = jdNext - jdNow;
  (void)daysUntil; // Убираем предупреждение

  // Конвертация юлианской даты обратно в календарную
  double z = floor(jdNext + 0.5);
  double f = jdNext + 0.5 - z;

  double alpha = floor((z - 1867216.25) / 36524.25);
  double A = z + 1 + alpha - floor(alpha / 4);
  double B = A + 1524;
  double C = floor((B - 122.1) / 365.25);
  double D = floor(365.25 * C);
  double E = floor((B - D) / 30.6001);

  next->day = B - D - floor(30.6001 * E);
  next->month = (E < 14) ? E - 1 : E - 13;
  next->year = (next->month > 2) ? C - 4716 : C - 4715;

  // Расчет времени
  f *= 24;
  next->hour = floor(f);
  f = (f - next->hour) * 60;
  next->minute = floor(f);
  next->second = floor((f - next->minute) * 60);

  DateTime local = *next;             // Создаем копию для local времени
  local.hour += SetSettings.timezone; // Добавляем локальное время
  if (local.hour >= 24) {
    local.hour -= 24;
    local.day++;
    // Здесь можно добавить обработку перехода месяца/года если нужно
  }
  int len = snprintf(SetSettings.fullmoon, sizeof(SetSettings.fullmoon),
                     "%02d.%02d.%04d %02d:%02d", next->day, next->month,
                     next->year, local.hour, local.minute);
  if (len < 0 || (size_t)len >= sizeof(SetSettings.fullmoon)) {
    printf("ERROR: len > SetSettings.fullmoon! \n");
  }
  //    printf("Debug: JD Now = %.6f\n", jdNow);
  //    printf("Debug: JD Next = %.6f\n", jdNext);
  //    printf("Debug: Days until = %.6f\n", daysUntil);
  //    printf("Next full moon GMT: %04d-%02d-%02d %02d:%02d:%02d  \r\n",
  //    next->year, next->month, next->day, next->hour, next->minute,
  //    next->second); printf("Next full moon MSK: %04d-%02d-%02d
  //    %02d:%02d:%02d
  //    \r\n", local.year, local.month, local.day, local.hour, local.minute,
  //    local.second);
}

void checkPortClockStatus(GPIO_TypeDef *GPIO_Port) {
  /* Универсальная функция включения тактирования GPIO.
   * Покрывает все порты STM32F767 (A-K).
   * Используется вместо дублирующей enablePort() в setings.c. */
  if (GPIO_Port == GPIOA) {
    __HAL_RCC_GPIOA_CLK_ENABLE();
  } else if (GPIO_Port == GPIOB) {
    __HAL_RCC_GPIOB_CLK_ENABLE();
  } else if (GPIO_Port == GPIOC) {
    __HAL_RCC_GPIOC_CLK_ENABLE();
  } else if (GPIO_Port == GPIOD) {
    __HAL_RCC_GPIOD_CLK_ENABLE();
  } else if (GPIO_Port == GPIOE) {
    __HAL_RCC_GPIOE_CLK_ENABLE();
  } else if (GPIO_Port == GPIOF) {
    __HAL_RCC_GPIOF_CLK_ENABLE();
  } else if (GPIO_Port == GPIOG) {
    __HAL_RCC_GPIOG_CLK_ENABLE();
  } else if (GPIO_Port == GPIOH) {
    __HAL_RCC_GPIOH_CLK_ENABLE();
  } else if (GPIO_Port == GPIOI) {
    __HAL_RCC_GPIOI_CLK_ENABLE();
#ifdef GPIOJ
  } else if (GPIO_Port == GPIOJ) {
    __HAL_RCC_GPIOJ_CLK_ENABLE();
#endif
#ifdef GPIOK
  } else if (GPIO_Port == GPIOK) {
    __HAL_RCC_GPIOK_CLK_ENABLE();
#endif
  }
}

/* Очередь SMS-тревог: битовая маска по индексам слотов (slot = id - 1).
 * Физические ID 1..NUMPIN -> биты 0..NUMPIN-1,
 * Zigbee ID NUMPIN+1..NUMPIN+NUMZBEE -> биты NUMPIN..NUMPIN+NUMZBEE-1.
 * Датчики только выставляют бит, а отправляет SMS задача SIM800L
 * (sms_alarm_poll), чтобы не блокировать SecurityTask / MQTT-обработчик
 * и не писать в UART модема из двух задач одновременно. */
static volatile uint8_t s_sms_alarm_mask[(NUMPIN + NUMZBEE + 7) / 8];

void sms_alarm_request(int id) {
  if (id < 1 || id > NUMPIN + NUMZBEE) return;
  int slot = id - 1;
  taskENTER_CRITICAL();
  s_sms_alarm_mask[slot / 8] |= (uint8_t)(1u << (slot % 8));
  taskEXIT_CRITICAL();
}

void sms_alarm_poll(void) {
  /* Перебираем маску БАЙТАМИ (не битами): 37 байт вместо 289 битов. */
  for (size_t b = 0; b < sizeof(s_sms_alarm_mask); b++) {

    /* Быстрая проверка без критической секции. Чтение одного байта
     * атомарно. Если в байте нет заявок - сразу к следующему.
     * Если заявка появится сразу после проверки - она не потеряется,
     * её подхватит следующий вызов (через 1 мс). */
    if (s_sms_alarm_mask[b] == 0) continue;

    /* Критическая секция - только когда заявка реально есть:
     * забираем весь байт целиком и обнуляем его за один вход. */
    uint8_t pending;
    taskENTER_CRITICAL();
    pending = s_sms_alarm_mask[b];
    s_sms_alarm_mask[b] = 0;
    taskEXIT_CRITICAL();

    /* Разбираем забранные биты уже вне критической секции;
     * порядок отправки тот же: по возрастанию ID. */
    for (uint8_t bit = 0; bit < 8; bit++) {
      if (!(pending & (uint8_t)(1u << bit))) continue;
      int id = (int)(b * 8u + bit) + 1;
      if (id > NUMPIN + NUMZBEE) continue;   /* защита от мусорных битов */
      send_sms(id);
    }
  }
}

/* ------------------------------------------------------------------
 * Удалённый "рубильник" On/Off (SMS / DTMF). Единый формат: ID#КОД*
 *   КОД 00 / 11 - пины (Button, Switch, Encoder, PWM без энкодера,
 *                 OneWire, Security, SIM800L, Zigbee): выключить / включить
 *   КОД 33 / 44 - строки Cron
 *   КОД 55 / 66 - слоты PID
 * sub > 0 - дочерняя строка Zigbee вида "93.1" (ищется по display id).
 * Делает то же, что ползунок на сайте (parse_onoff_json и т.д.), плюс
 * обновляет ETag страницы и ставит сохранение конфига в очередь USB.
 * Возвращает 1 при успехе (label = "Pin5=OFF"), 0 при ошибке.
 * ------------------------------------------------------------------ */
static void remote_onoff_save(uint8_t usbnum_val) {
  if (usbQueueHandle) {
    xQueueSend(usbQueueHandle, &usbnum_val, 0);
  }
}

static int remote_onoff_pin(int id, int sub, uint8_t onoff, char *label,
                            size_t label_sz) {
  const int label_id = id;
  const int label_sub = sub;

  /* ID 0 - не строка таблицы (нумерация пинов начинается с 1) */
  if (id < 1 || id > ZBEE_ID_MAX) return 0;

  if (sub > 0) {
    /* Дочерняя строка Zigbee: "N.M" - ищем слот по display id */
    char want[24];
    int found = -1;
    snprintf(want, sizeof(want), "%d.%d", id, sub);
    for (int i = 0; i < NUMZBEE; i++) {
      char disp[24];
      if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
      calc_zigbee_display_id(i, disp, sizeof(disp));
      if (strcmp(disp, want) == 0) {
        found = i;
        break;
      }
    }
    if (found < 0) return 0;
    id = ZbeeIdFromIdx(found);
  } else if (IsZigbeePin(id)) {
    int zi = ZbeeIdx(id);
    if (zi >= NUMZBEE || ZigbeeConf[zi].zbee_ieee[0] == '\0') return 0;
  } else {
    /* Физический пин: только типы, у которых есть колонка On/Off.
     * ID 2 (индекс 1) - общий ползунок SIM800L (страница Security). */
    uint8_t t = PinsConf[id - 1].topin;
    if (id != 2 && t != 1 && t != 3 && t != 4 && t != 5 && t != 8 && t != 9 &&
        t != 10)
      return 0;
    /* PWM: рубильник только у строки PWM без энкодера и без PID. У PWM с
     * энкодером рубильник у энкодера (его ID), у PID - слот PID (55/66). Во
     * время AutoTune настройки PWM заблокированы. Иначе команда не имела бы
     * эффекта, а SMS-отчёт показал бы ложный успех. */
    if (id != 2 && t == 5 &&
        (pwm_owned_by_pid((uint8_t)(id - 1)) ||
         pwm_has_encoder_link((uint8_t)(id - 1)) ||
         is_pin_in_autotune((uint8_t)(id - 1))))
      return 0;
  }

  if (IsPinId(id) && PinsConf[id - 1].topin == 4) {
    /* OneWire: On/Off хранится в записи сенсора (DS18B20 / DHT22) */
    int done = 0;
    taskENTER_CRITICAL();
    for (int j = 0; j < MAX_DS18B20_P && !done; j++) {
      if (ds18b20[j].typsensr == 1 && ds18b20[j].id == (uint8_t)id) {
        ds18b20[j].onoff = onoff;
        done = 1;
      }
    }
    for (int j = 0; j < MAX_DHT22_P && !done; j++) {
      if (dht22[j].typsensr == 2 && dht22[j].id == (uint8_t)id) {
        dht22[j].onoff = onoff;
        done = 1;
      }
    }
    taskEXIT_CRITICAL();
    if (!done) return 0;
    remote_onoff_save(5); /* onewire.ini */
    mark_slice_dirty(&g_ver_onewire);
    mark_slice_dirty(&g_ver_sensors);
    mark_slice_dirty(&g_ver_pins);
    if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
  } else {
    /* Остальное - тот же путь, что у /api/onoff/set */
    char json[48];
    snprintf(json, sizeof(json), "{\"id\":%d,\"onoff\":%d}", id, (int)onoff);
    parse_onoff_json(json, PinsConf, NUMPIN);

    if (IsPinId(id)) {
      switch (PinsConf[id - 1].topin) {
        case 1:  mark_slice_dirty(&g_ver_button);   break;
        case 3:  mark_slice_dirty(&g_ver_switch);   break;
        case 5:
        case 8:
        case 9:  mark_slice_dirty(&g_ver_encoder);  break;
        case 10: mark_slice_dirty(&g_ver_security); break;
        default: break;
      }
      if (id == 2 && PinsConf[id - 1].topin != 10) mark_slice_dirty(&g_ver_security);
      mark_slice_dirty(&g_ver_pins);
      /* parse_onoff_json сохраняет не чаще раза в 5 с - сохраняем явно */
      remote_onoff_save(1); /* pins.ini */
    } else {
      /* Zigbee: parse_onoff_json уже поставил сохранение zigbee.ini */
      mark_slice_dirty(&g_ver_zigbee);
      mark_slice_dirty(&g_ver_switch);
      mark_slice_dirty(&g_ver_button);
    }
  }

  if (label_sub > 0) {
    snprintf(label, label_sz, "Pin%d.%d=%s", label_id, label_sub,
             onoff ? "ON" : "OFF");
  } else {
    snprintf(label, label_sz, "Pin%d=%s", label_id, onoff ? "ON" : "OFF");
  }
  return 1;
}

static int remote_onoff_cron(int id, uint8_t onoff, char *label,
                             size_t label_sz) {
	/* Номера строк Cron в колонке No начинаются с 1 (индекс = номер - 1);
	 * доступны только строки, видимые на странице */
	if (id < 1) return 0;
	id -= 1;
	if (id >= NUMTASK || id >= (int)SetSettings.numline) return 0;
  taskENTER_CRITICAL();
  dbCrontxt[id].onoff = onoff;
  taskEXIT_CRITICAL();
  mark_slice_dirty(&g_ver_timers);
  remote_onoff_save(3); /* cron.ini */
  if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
  snprintf(label, label_sz, "Cron%d=%s", id+1, onoff ? "ON" : "OFF");
  return 1;
}

static int remote_onoff_pid(int id, uint8_t onoff, char *label,
                            size_t label_sz) {
  /* Номера PID в колонке ID начинаются с 1 */
  int slot = id - 1;
  if (PidConf == NULL) return 0;
  if (slot < 0 || slot >= PID_MAX_SLOTS || slot >= (int)SetSettings.pidline)
    return 0;
  PidConf[slot].onoff = onoff;
  mark_slice_dirty(&g_ver_pid);
  remote_onoff_save(6); /* pid.ini */
  if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
  snprintf(label, label_sz, "PID%d=%s", id, onoff ? "ON" : "OFF");
  return 1;
}

int remote_onoff_set(int code, int id, int sub, char *label, size_t label_sz) {
  if (label == NULL || label_sz == 0) return 0;
  label[0] = '\0';
  switch (code) {
    case 0:  return remote_onoff_pin(id, sub, 0, label, label_sz);
    case 11: return remote_onoff_pin(id, sub, 1, label, label_sz);
    case 33: return sub > 0 ? 0 : remote_onoff_cron(id, 0, label, label_sz);
    case 44: return sub > 0 ? 0 : remote_onoff_cron(id, 1, label, label_sz);
    case 55: return sub > 0 ? 0 : remote_onoff_pid(id, 0, label, label_sz);
    case 66: return sub > 0 ? 0 : remote_onoff_pid(id, 1, label, label_sz);
    default: return 0;
  }
}

/* Яркость PWM по SMS/DTMF: ID#P75*# / ID#975*#. Только PWM без энкодера и без
 * PID (как у рубильника On/Off) и Zigbee-димеры. Возврат 1 - выполнено. */
int remote_pwm_set(int id, int sub, int pct, char *label, size_t label_sz) {
  if (label == NULL || label_sz == 0) return 0;
  label[0] = '\0';
  if (sub > 0 || pct < 0 || pct > 100) return 0;
  if (IsPinId(id)) {
    uint8_t idx = (uint8_t)PinIdxFromId(id);
    if (PinsConf[idx].topin != 5) return 0;
    if (pwm_owned_by_pid(idx) || pwm_has_encoder_link(idx) ||
        is_pin_in_autotune(idx))
      return 0;
  } else if (!IsZigbeePin(id)) {
    return 0;
  }
  if (cmd_pwm_exec(id, pct) != 200) return 0;
  remote_defer_save(IsZigbeePin(id) ? 7 : 1);
  snprintf(label, label_sz, "Pin%d=%d%%", id, pct);
  return 1;
}

void send_sms(int index) {
  char index_str[4];
  snprintf(index_str, sizeof(index_str), "%03d", index);

  // Блок обработки специальных кодов
  if (index == SMS_ENABLE_CODE || (index == SMS_DISABLE_CODE)) {

    char message[GSM_RX_BUFFER_SIZE];
    snprintf(message, GSM_RX_BUFFER_SIZE,
             index == SMS_ENABLE_CODE
                 ? "ALL SMS notifications are switched ON!"
                 : "ALL SMS notifications are switched OFF!");

    osDelay(1000);
    // Устанавливаем формат номера
    HAL_UART_Transmit(GSM, (uint8_t *)"AT+CSCS=\"GSM\"\r\n",
                      strlen("AT+CSCS=\"GSM\"\r\n"), 1000);
    osDelay(100);
    // Устанавливаем текстовый режим
    HAL_UART_Transmit(GSM, (uint8_t *)"AT+CMGF=1\r\n", strlen("AT+CMGF=1\r\n"),
                      1000);
    osDelay(100);
    // Устанавливаем ID отправителя
    char clip[64];
    snprintf(clip, sizeof(clip), "AT+CLIP=\"%s\"\r\n", SetSettings.tel);
    HAL_UART_Transmit(GSM, (uint8_t *)clip, strlen(clip), 1000);
    osDelay(100);
    // Указываем номер получателя
    char str[GSM_RX_BUFFER_SIZE];
    snprintf(str, GSM_RX_BUFFER_SIZE, "AT+CMGS=\"%s\"\r\n", SetSettings.tel);
    HAL_UART_Transmit(GSM, (uint8_t *)str, strlen(str), 1000);
    osDelay(100);
    // Отправляем текст сообщения
    HAL_UART_Transmit(GSM, (uint8_t *)message, strlen(message), 1000);
    osDelay(100);
    // Завершаем отправку SMS
    uint8_t ctrlZ = 26;
    HAL_UART_Transmit(GSM, &ctrlZ, 1, 1000);
    return;
  }

  /* Zigbee PIR: флаг Send SMS хранится в ZigbeeConf[].sec_send_sms */
  if (IsZigbeePin(index)) {
    int zbi = ZbeeIdx(index);
    if (PinsConf[1].onoff != 1 || !ZigbeeConf[zbi].sec_send_sms ||
        !ZigbeeConf[zbi].onoff || SetSettings.tel[0] == '\0') {
      return;
    }
    osDelay(1000);
    HAL_UART_Transmit(GSM, (uint8_t *)"AT+CSCS=\"GSM\"\r\n",
                      strlen("AT+CSCS=\"GSM\"\r\n"), 1000);
    osDelay(100);
    HAL_UART_Transmit(GSM, (uint8_t *)"AT+CMGF=1\r\n", strlen("AT+CMGF=1\r\n"),
                      1000);
    osDelay(100);
    char zstr[GSM_RX_BUFFER_SIZE];
    snprintf(zstr, GSM_RX_BUFFER_SIZE, "AT+CMGS=\"%s\"\r\n", SetSettings.tel);
    HAL_UART_Transmit(GSM, (uint8_t *)zstr, strlen(zstr), 1000);
    osDelay(100);
    char zmsg[GSM_RX_BUFFER_SIZE];
    snprintf(zmsg, GSM_RX_BUFFER_SIZE, "ALARM:ID=%d:%s", index,
             ZigbeeConf[zbi].zbee_label);
    HAL_UART_Transmit(GSM, (uint8_t *)zmsg, strlen(zmsg), 1000);
    osDelay(100);
    uint8_t zctrlZ = 26;
    HAL_UART_Transmit(GSM, &zctrlZ, 1, 1000);
    return;
  }
  if (!IsPinId(index)) return;

  // Regular SMS handling
  if (PinsConf[1].onoff == 1 && strcmp(PinsConf[index - 1].send_sms, "YES") == 0) {
    osDelay(1000);
    // Устанавливаем формат номера
    HAL_UART_Transmit(GSM, (uint8_t *)"AT+CSCS=\"GSM\"\r\n",
                      strlen("AT+CSCS=\"GSM\"\r\n"), 1000);
    osDelay(100);
    // Устанавливаем текстовый режим
    HAL_UART_Transmit(GSM, (uint8_t *)"AT+CMGF=1\r\n", strlen("AT+CMGF=1\r\n"),
                      1000);
    osDelay(100);
    // Устанавливаем ID отправителя (ваш номер)
    char clip[64];
    snprintf(clip, sizeof(clip), "AT+CLIP=\"%s\"\r\n", SetSettings.tel);
    HAL_UART_Transmit(GSM, (uint8_t *)clip, strlen(clip), 1000);
    osDelay(100);
    // Отправляем SMS
    char str[GSM_RX_BUFFER_SIZE];
    snprintf(str, GSM_RX_BUFFER_SIZE, "AT+CMGS=\"%s\"\r\n", SetSettings.tel);
    HAL_UART_Transmit(GSM, (uint8_t *)str, strlen(str), 1000);
    osDelay(100);
    // Формируем новое сообщение в формате "ALARM:%d:%d:%s"
    char message[GSM_RX_BUFFER_SIZE];
    snprintf(message, GSM_RX_BUFFER_SIZE, "ALARM:ID=%d:%s", index,
             PinsConf[index - 1].info);
    HAL_UART_Transmit(GSM, (uint8_t *)message, strlen(message), 1000);
    osDelay(100);
    uint8_t ctrlZ = 26;
    HAL_UART_Transmit(GSM, &ctrlZ, 1, 1000);
  }
}

/******************** Send data via MQTT **************************/
typedef struct {
  uint8_t
      changes[BYTES_FOR_BITS(MAX_DHT22_P)]; // 89 датчиков = 89 бит ≈ 12 байт
} dht22_changes_t; // Для отслеживания изменений температур dht22

typedef struct {
  uint8_t changes[MAX_DS18B20_P][BYTES_FOR_BITS(
      MAX_DS18B20_PER_PIN)]; // 89 пинов × 256 датчиков = 22784 бит
} ds18b20_changes_t;         // Для отслеживания изменений температур ds18b20

dht22_changes_t dht22_changes;
ds18b20_changes_t ds18b20_changes;

void check_dht22_changes(
    uint8_t sensor_id) {          // Функция проверки изменений для DHT22
  if (sensor_id >= MAX_DHT22_P) { // Защита от выхода за границы
    return;
  }
  if (dht22[sensor_id].temp != dht22[sensor_id].prevtemp ||
      dht22[sensor_id].humid != dht22[sensor_id].prvhumid) {
    taskENTER_CRITICAL();
    dht22_changes.changes[sensor_id / 8] |= (1 << (sensor_id % 8));
    taskEXIT_CRITICAL();
  }
}
// Функция проверки изменений для DS18B20
void check_ds18b20_changes(uint8_t pin_id, uint8_t sensor_id) {
  if (ds18b20[pin_id].sensors[sensor_id].temp !=
      ds18b20[pin_id].sensors[sensor_id].prevtemp) {
    taskENTER_CRITICAL();
    ds18b20_changes.changes[pin_id][sensor_id / 8] |=
        (1 << (sensor_id % 8)); // Устанавливаем бит изменения
    taskEXIT_CRITICAL();
  }
}
// Функция публикации изменений DHT22 - НЕ ИСПОЛЬЗУЕТСЯ!
//void publish_dht22_changes(struct mg_connection *conn) {
//  if (!conn || conn->is_closing) return;
//  if (SetSettings.check_mqtt != 1 || SetSettings.txmqttop[0] == '\0') return;
//  char payload[150];
//
//  for (uint8_t i = 0; i < NUMPIN; i++) {
//    if (PinsConf[i].topin == 4) {
//      for (uint8_t j = 0; j < MAX_DHT22_P; j++) {
//        if (dht22[j].id == i && dht22[j].typsensr == 2) {
//          uint8_t byte_index = j / 8;
//          uint8_t bit_index = j % 8;
//
//          if (dht22_changes.changes[byte_index] & (1 << bit_index)) {
//            if (dht22[j].onoff && dht22[j].valid) {
//
//              // Гистерезис: температура 0.2°C, влажность 1.0%
//              float diff_temp = dht22[j].temp - dht22[j].prevtemp;
//              float diff_hum  = dht22[j].humid - dht22[j].prvhumid;
//              if (diff_temp < 0) diff_temp = -diff_temp;
//              if (diff_hum  < 0) diff_hum  = -diff_hum;
//
//              if (diff_temp < 0.2f && diff_hum < 1.0f) {
//                // Мелкие флуктуации — сбрасываем флаг, не отправляем
//                dht22_changes.changes[byte_index] &= ~(1 << bit_index);
//                break;
//              }
//
//              snprintf(payload, sizeof(payload),
//                       "dht22/ID=%d/temp=%.3f,hum=%.1f",
//                       i, dht22[j].temp, dht22[j].humid);
//              send_mqtt_message(conn, "/dht22/", payload);
//              dht22[j].prevtemp  = dht22[j].temp;
//              dht22[j].prvhumid  = dht22[j].humid;
//            }
//            dht22_changes.changes[byte_index] &= ~(1 << bit_index);
//          }
//          break;
//        }
//      }
//    }
//  }
//}

// Функция публикации изменений DS18B20 - НЕ ИСПОЛЬЗУЕТСЯ!
//void publish_ds18b20_changes(struct mg_connection *conn) {
//  if (!conn || conn->is_closing) return;
//  if (SetSettings.check_mqtt != 1 || SetSettings.txmqttop[0] == '\0') return;
//  char payload[150];
//  char addr_str[17];
//
//  for (uint8_t pin = 0; pin < MAX_DS18B20_P; pin++) {
//    if (ds18b20[pin].onoff) {
//      for (uint8_t sensor = 0; sensor < ds18b20[pin].numsens; sensor++) {
//        if (ds18b20_changes.changes[pin][sensor / 8] & (1 << (sensor % 8))) {
//          if (ds18b20[pin].sensors[sensor].valid) {
//
//            // ← Гистерезис 0.2°C — не отправляем мелкие флуктуации
//            float diff = ds18b20[pin].sensors[sensor].temp -
//                         ds18b20[pin].sensors[sensor].prevtemp;
//            if (diff < 0) diff = -diff; // fabsf
//            if (diff < 0.2f) {
//              // Сбрасываем флаг но не отправляем
//              ds18b20_changes.changes[pin][sensor / 8] &=
//                  ~(1 << (sensor % 8));
//              continue;
//            }
//
//            snprintf(addr_str, sizeof(addr_str),
//                     "%02x%02x%02x%02x%02x%02x%02x%02x",
//                     ds18b20[pin].sensors[sensor].addr[0],
//                     ds18b20[pin].sensors[sensor].addr[1],
//                     ds18b20[pin].sensors[sensor].addr[2],
//                     ds18b20[pin].sensors[sensor].addr[3],
//                     ds18b20[pin].sensors[sensor].addr[4],
//                     ds18b20[pin].sensors[sensor].addr[5],
//                     ds18b20[pin].sensors[sensor].addr[6],
//                     ds18b20[pin].sensors[sensor].addr[7]);
//
//            snprintf(payload, sizeof(payload),
//                     "ds18b20/ID=%d/sn:%s/temp=%.2f",
//                     pin, addr_str, ds18b20[pin].sensors[sensor].temp);
//            send_mqtt_message(conn, "/ds18b20/", payload);
//            ds18b20[pin].sensors[sensor].prevtemp =
//                ds18b20[pin].sensors[sensor].temp;
//          }
//          ds18b20_changes.changes[pin][sensor / 8] &= ~(1 << (sensor % 8));
//        }
//      }
//    }
//  }
//}

/*** PWM change tracking — выделяется в DTCM через dtcm_prev_pwm_dvalue ***/
#define prev_pwm_dvalue dtcm_prev_pwm_dvalue

//void publish_pwm_changes(struct mg_connection *conn) { - НЕ ИСПОЛЬЗУЕТСЯ!
//  if (!conn || conn->is_closing) return;
//  if (SetSettings.check_mqtt != 1 || SetSettings.txmqttop[0] == '\0') return;
//  char payload[64];
//
//  for (uint8_t i = 0; i < NUMPIN; i++) {
//    if (PinsConf[i].topin != 5) continue;  /* только PWM-пины */
//    if (abs((int)PinsConf[i].dvalue - (int)prev_pwm_dvalue[i]) < 2) continue; /* Гистерезис: отправляем только если изменение >= 2 единицы */
//
//    snprintf(payload, sizeof(payload), "ID=%d/dvalue=%d", i, PinsConf[i].dvalue);
//    send_mqtt_message(conn, "/pwm/", payload);
//    prev_pwm_dvalue[i] = PinsConf[i].dvalue;
//  }
//}

/*** MQTT Queue Rate Limiter — защита от переполнения очереди ***/
#define MQTT_QUEUE_MAX_PER_SEC  20  /* максимум 20 событий/сек = 1200/мин */

static uint32_t s_mqtt_rate_tick  = 0;
static uint16_t s_mqtt_rate_count = 0;

void mqtt_queue_send_safe(uint8_t command, uint16_t deviceId,
                          uint8_t state, uint8_t reserved) {
  (void)reserved;

  uint32_t now = HAL_GetTick();

  /* Сброс счётчика каждую секунду */
  if (now - s_mqtt_rate_tick >= 1000) {
    s_mqtt_rate_tick  = now;
    s_mqtt_rate_count = 0;
  }

  /* Rate limit — если превышен лимит, пропускаем только критичные */
  if (s_mqtt_rate_count >= MQTT_QUEUE_MAX_PER_SEC) {
    /* Критичные события всегда проходят (они редкие по природе):
     * 1=Device, 2=Switch, 3=LongPress, 4=SingleClick,
     * 5=DoubleClick, 6=Security, 8=OnOff, 11=ZBEE_SECURITY */
    bool is_critical = (command <= 6 || command == 8 || command == 11);
    if (!is_critical) return;  /* 7=Timer, 9=PWM_TIMER — заменены на batch, сюда не попадают */
  }

  MqttMessage_t msg = {
    .command  = command,
    .deviceId = deviceId,
    .state    = state
  };

  if (xQueueSend(mqttQueueHandle, &msg, 0) == pdPASS) {
    s_mqtt_rate_count++;
  }
}

/*** Batch MQTT publish — все изменения сенсоров в одном JSON-пакете ***/
void publish_sensor_batch(struct mg_connection *conn) {
  /* conn может быть NULL в режиме «только локальный MQTT-сервер» */
  if (!conn && !SetSettings.check_mqtt_srv) return;
  if (conn && (conn->is_closing || conn->is_draining)) return;
  if (SetSettings.check_mqtt != 1 && SetSettings.check_mqtt_srv != 1) return;
  if (SetSettings.txmqttop[0] == '\0') return;

  char *batch_buf = (char *)dtcm_sensor_batch;
  int off = 0;
  int count = 0;
  int avail;

  off += snprintf(batch_buf + off, DTCM_BUF_SENSOR_BATCH - off, "{");

  /* --- DS18B20 --- */
  for (uint8_t pin = 0; pin < MAX_DS18B20_P; pin++) {
    if (!ds18b20[pin].onoff) continue;
    /* Snapshot битов изменений под критической секцией -- race-free */
    uint8_t snap[BYTES_FOR_BITS(MAX_DS18B20_PER_PIN)];
    taskENTER_CRITICAL();
    memcpy(snap, ds18b20_changes.changes[pin], sizeof(snap));
    memset(ds18b20_changes.changes[pin], 0, sizeof(snap));
    taskEXIT_CRITICAL();
    for (uint8_t s = 0; s < ds18b20[pin].numsens; s++) {
      if (!(snap[s / 8] & (1 << (s % 8)))) continue;
      if (!ds18b20[pin].sensors[s].valid) continue;
      /* Гистерезис 0.2C */
      float diff = ds18b20[pin].sensors[s].temp - ds18b20[pin].sensors[s].prevtemp;
      if (diff < 0) diff = -diff;
      if (diff < 0.2f) continue;
      /* Добавляем в пакет: ключ = серийный номер DS18B20 */
      avail = DTCM_BUF_SENSOR_BATCH - off;
      if (avail > 64) {
        char s_t[16]; fmt_float(s_t, sizeof(s_t), ds18b20[pin].sensors[s].temp, 2);
        int added = snprintf(batch_buf + off, avail,
                        "%s\"%02X%02X%02X%02X%02X%02X%02X%02X\":%s",
                        count > 0 ? "," : "",
                        ds18b20[pin].sensors[s].addr[0],
                        ds18b20[pin].sensors[s].addr[1],
                        ds18b20[pin].sensors[s].addr[2],
                        ds18b20[pin].sensors[s].addr[3],
                        ds18b20[pin].sensors[s].addr[4],
                        ds18b20[pin].sensors[s].addr[5],
                        ds18b20[pin].sensors[s].addr[6],
                        ds18b20[pin].sensors[s].addr[7],
                        s_t);
        if (added > 0 && added < avail) {
          off += added;
          ds18b20[pin].sensors[s].prevtemp = ds18b20[pin].sensors[s].temp;
          count++;
        }
      }
    }
  }

  /* --- DHT22 --- */
  /* Snapshot всего массива изменений под критической секцией */
  {
    uint8_t snap[BYTES_FOR_BITS(MAX_DHT22_P)];
    taskENTER_CRITICAL();
    memcpy(snap, dht22_changes.changes, sizeof(snap));
    memset(dht22_changes.changes, 0, sizeof(snap));
    taskEXIT_CRITICAL();
    for (uint8_t j = 0; j < MAX_DHT22_P; j++) {
      uint8_t bi = j / 8, bm = j % 8;
      if (!(snap[bi] & (1 << bm))) continue;
      if (!dht22[j].onoff || !dht22[j].valid) continue;
      if (dht22[j].typsensr != 2) continue;
      /* Гистерезис: температура 0.2C, влажность 1.0% */
      float dt = dht22[j].temp - dht22[j].prevtemp;
      float dh = dht22[j].humid - dht22[j].prvhumid;
      if (dt < 0) dt = -dt;
      if (dh < 0) dh = -dh;
      if (dt < 0.2f && dh < 1.0f) continue;
      /* Добавляем в пакет: "h<pin>":[temp, humidity] */
      avail = DTCM_BUF_SENSOR_BATCH - off;
      if (avail > 64) {
        char s_t[16]; fmt_float(s_t, sizeof(s_t), dht22[j].temp, 1);
        char s_h[16]; fmt_float(s_h, sizeof(s_h), dht22[j].humid, 1);
        int added = snprintf(batch_buf + off, avail,
                        "%s\"h%d\":[%s,%s]",
                        count > 0 ? "," : "",
                        /* Определяем номер пина по dht22[j].id */
                        dht22[j].id, s_t, s_h);
        if (added > 0 && added < avail) {
          off += added;
          dht22[j].prevtemp = dht22[j].temp;
          dht22[j].prvhumid = dht22[j].humid;
          count++;
        }
      }
    }
  }

  /* --- PWM --- */
  for (uint8_t i = 0; i < NUMPIN; i++) {
    if (PinsConf[i].topin != 5) continue;
    if (abs((int)PinsConf[i].dvalue - (int)prev_pwm_dvalue[i]) < 2) continue;
    avail = DTCM_BUF_SENSOR_BATCH - off;
    if (avail > 32) {
      int added = snprintf(batch_buf + off, avail,
                      "%s\"p%d\":%d",
                      count > 0 ? "," : "",
                      i + 1, PinsConf[i].dvalue);
      if (added > 0 && added < avail) {
        off += added;
        prev_pwm_dvalue[i] = PinsConf[i].dvalue;
        count++;
      }
    }
  }

  avail = DTCM_BUF_SENSOR_BATCH - off;
  if (avail > 0) {
    off += snprintf(batch_buf + off, avail, "}");
  }

  /* Отправляем ОДИН пакет (только если есть изменения) */
  if (count > 0) {
    send_mqtt_message(conn, "/sensors/", batch_buf);
  }
}

/*********************** OFFLINE TIME *******************************/

/*** Timer Batch MQTT — состояние пинов всех активных таймеров раз в 1 сек ***/
/* Размер буфера привязан к MAXSIZE (db.h): каждый таймер ≈80 байт JSON */
#define TIMER_BATCH_BUF_SIZE  (NUMTASK * 80 + 256)

void send_mqtt_timer_batch(struct mg_connection *conn) {
  /* conn может быть NULL в режиме «только локальный MQTT-сервер» */
  if (!conn && !SetSettings.check_mqtt_srv) return;
  if (conn && (conn->is_closing || conn->is_draining)) return;
  if (SetSettings.check_mqtt != 1 && SetSettings.check_mqtt_srv != 1) return;
  if (SetSettings.txmqttop[0] == '\0') return;

  char *tbuf = (char *)dtcm_timer_batch;

  /* Отслеживание изменений — выделяется в DTCM через dtcm_prev_gpio/dtcm_prev_duty */
#define prev_gpio dtcm_prev_gpio
#define prev_duty dtcm_prev_duty
  static bool     prev_init = false;

  if (!prev_init) {
    memset(prev_gpio, 0xFF, sizeof(uint8_t) * NUMPIN);
    for (int i = 0; i < NUMPIN; i++) prev_duty[i] = -1;
    prev_init = true;
  }

  /* 1. Проверяем есть ли хоть один включённый таймер */
  bool any_active = false;
  for (int i = 0; i < NUMTASK; i++) {
    taskENTER_CRITICAL();
    bool active = (dbCrontxt[i].onoff == 1);
    taskEXIT_CRITICAL();
    if (active) { any_active = true; break; }
  }
  if (!any_active) return;

  /* 2. Сканируем все таймеры и формируем JSON */
  bool has_changes = false;
  int off = 0;

  /* Timestamp из cronetime (глобальный, обновляется в CronTask) */
  {
    extern time_t cronetime;
    struct tm ts_local;
    struct tm *tp = localtime(&cronetime);
    if (tp) {
      memcpy(&ts_local, tp, sizeof(ts_local));
      off += snprintf(tbuf + off, DTCM_BUF_TIMER_BATCH - off,
                      "{\"ts\":\"%04d-%02d-%02dT%02d:%02d:%02d\"",
                      ts_local.tm_year + 1900, ts_local.tm_mon + 1, ts_local.tm_mday,
                      ts_local.tm_hour, ts_local.tm_min, ts_local.tm_sec);
    } else {
      off += snprintf(tbuf + off, DTCM_BUF_TIMER_BATCH - off, "{\"ts\":\"\"");
    }
  }

  for (int i = 0; i < NUMTASK; i++) {
    int avail = (int)DTCM_BUF_TIMER_BATCH - off;
    if (avail < 80) break;

    struct dbCron cron_copy;
    taskENTER_CRITICAL();
    cron_copy = dbCrontxt[i];
    taskEXIT_CRITICAL();

    bool is_pwm = (strstr(cron_copy.activ, "pwm:") != NULL);
    const char *pfx = is_pwm ? "pwmtim" : "tim";

    if (cron_copy.onoff == 0 || cron_copy.activ[0] == '\0') {
      off += snprintf(tbuf + off, avail, ",\"%s_%d\":[]", pfx, i);
      continue;
    }

    /* Парсим activ — локальная копия (strtok модифицирует) */
    char acopy[256];
    strncpy(acopy, cron_copy.activ, sizeof(acopy) - 1);
    acopy[sizeof(acopy) - 1] = '\0';

    off += snprintf(tbuf + off, (int)DTCM_BUF_TIMER_BATCH - off,
                    ",\"%s_%d\":[", pfx, i);

    char *sptr = NULL;
    char *tok = strtok_r(acopy, ",", &sptr);
    int pcnt = 0;

    while (tok != NULL) {
      avail = (int)DTCM_BUF_TIMER_BATCH - off;
      if (avail < 64) break;

      if (strncmp(tok, "pwm:", 4) == 0) {
        /* PWM: "pwm:<id>" + 3 аргумента (dur, start, end) */
        int pid = atoi(tok + 4);
        if (IsPinId(pid) && PinsConf[pid - 1].topin == 5) {
          int pidx = pid - 1;
          int duty = PinsConf[pidx].dvalue;
          if (prev_duty[pidx] != (int16_t)duty) {
            prev_duty[pidx] = (int16_t)duty;
            has_changes = true;
          }
          off += snprintf(tbuf + off, avail,
                          "%s{\"pwmid\":\"%d\",\"duty\":\"%d\",\"info\":\"%.29s\"}",
                          pcnt > 0 ? "," : "", pid, duty, PinsConf[pidx].info);
          pcnt++;
        }
        /* Пропускаем 3 аргумента (dur, start, end) */
        for (int s = 0; s < 3 && tok != NULL; s++)
          tok = strtok_r(NULL, ",", &sptr);
      } else if (tok[0] == 'p' && tok[1] >= '0' && tok[1] <= '9') {
        /* Pause token — пропускаем */
      } else {
        /* Обычный: "id:action" */
        int pid = atoi(tok);
        if (IsPinId(pid)) {
          int pidx = pid - 1;
          uint8_t st = PinsConf[pidx].on;
          if (prev_gpio[pidx] != st) {
            prev_gpio[pidx] = st;
            has_changes = true;
          }
          off += snprintf(tbuf + off, avail,
                          "%s{\"id\":\"%d\",\"state\":\"%s\",\"info\":\"%.29s\"}",
                          pcnt > 0 ? "," : "", pid,
                          st ? "ON" : "OFF", PinsConf[pidx].info);
          pcnt++;
        }
      }
      tok = strtok_r(NULL, ",", &sptr);
    }

    avail = (int)DTCM_BUF_TIMER_BATCH - off;
    if (avail > 1) off += snprintf(tbuf + off, avail, "]");
  }

  /* Закрываем JSON */
  {
    int avail = (int)DTCM_BUF_TIMER_BATCH - off;
    if (avail > 1) off += snprintf(tbuf + off, avail, "}");
  }

  /* Отправляем ТОЛЬКО при изменениях */
  if (has_changes) {
    send_mqtt_message(conn, "/timers/", tbuf);
  }
}
volatile uint8_t onlineFlg = 0; // Флаг онлайн статуса
lwdtc_cron_ctx_t offlineTime;

uint8_t getBitValue(const uint8_t *array, uint8_t arraySize) {
  for (uint8_t byte = 0; byte < arraySize; byte++) {
    if (array[byte] == 0)
      continue;

    for (uint8_t bit = 0; bit < 8; bit++) {
      if (array[byte] & (1 << bit)) {
        return byte * 8 + bit;
      }
    }
  }
  return 0;
}

void setBitInArray(uint8_t *array, uint8_t arraySize, uint8_t value) {
  if (value >= arraySize * 8)
    return;
  uint8_t byteIndex = value / 8;
  uint8_t bitIndex = value % 8;
  if (byteIndex < arraySize) {
    array[byteIndex] |= (1 << bitIndex);
  }
}

void init_offline_time(void) {
  memset(&offlineTime, 0, sizeof(lwdtc_cron_ctx_t));
  offlineTime.flags = 0;

  setBitInArray(offlineTime.sec, sizeof(offlineTime.sec), SetSettings.sec % 60);
  setBitInArray(offlineTime.min, sizeof(offlineTime.min), SetSettings.min % 60);
  setBitInArray(offlineTime.hour, sizeof(offlineTime.hour),
                SetSettings.hour % 24);
  setBitInArray(offlineTime.mday, sizeof(offlineTime.mday),
                SetSettings.mday - 1);
  setBitInArray(offlineTime.mon, sizeof(offlineTime.mon), SetSettings.mon);
  setBitInArray(offlineTime.year, sizeof(offlineTime.year), SetSettings.year);
}

struct tm convert_cron_to_tm(const lwdtc_cron_ctx_t *cron_time) {
  struct tm timeinfo = {0};
  // Конвертируем значения из битовых полей в обычные числа
  timeinfo.tm_sec = getBitValue(cron_time->sec, sizeof(cron_time->sec));
  timeinfo.tm_min = getBitValue(cron_time->min, sizeof(cron_time->min));
  timeinfo.tm_hour = getBitValue(cron_time->hour, sizeof(cron_time->hour));
  timeinfo.tm_mday =
      getBitValue(cron_time->mday, sizeof(cron_time->mday)) + 1; // 0-30 -> 1-31
  timeinfo.tm_mon = getBitValue(cron_time->mon, sizeof(cron_time->mon)) -
                    1; // Корректировка для соответствия tm
  timeinfo.tm_year =
      getBitValue(cron_time->year, sizeof(cron_time->year)) + 100;
  timeinfo.tm_isdst = -1;

  return timeinfo;
}

time_t initializeTime(void) {
  time_t timestamp;
  if (!onlineFlg) {
    struct tm timeinfo = convert_cron_to_tm(&offlineTime);
    timestamp = mktime(&timeinfo);
    s_boot_timestamp = timestamp * 1000;
    return timestamp;
  } else {
    timestamp = (time_t)(s_boot_timestamp / 1000);
  }
  return timestamp;
}
// extern bool *flagmqtt;

// void setup_mqtt(struct mg_mgr *mgr, struct mg_tcpip_if *mif){
//     if (mif->state != MG_TCPIP_STATE_READY) {// Проверяем готовность сети
//         MG_INFO(("setup_mqtt: Network not ready, skipping MQTT setup"));
//         return; // Если сеть не готова, выходим
//     }
//     // Инициализация MQTT (выполняется только один раз)
//     if (SetSettings.check_mqtt) {
//         set_mqtt_topic(SetSettings.txmqttop);  // Установим топик
//         (например, "Swarm") MG_INFO(("set_mqtt_topic: Topic set to: %s",
//         SetSettings.txmqttop));
//
//         // Формирование URL с корректной схемой mqtt://
//         char mqtt_url[50];  // Увеличен размер буфера для URL
//         int result = snprintf(mqtt_url, sizeof(mqtt_url),
//         "http://%d.%d.%d.%d:%d",
//                               SetSettings.mqtt_hst0, SetSettings.mqtt_hst1,
//                               SetSettings.mqtt_hst2, SetSettings.mqtt_hst3,
//                               SetSettings.mqtt_prt);
//         if (result < 0 || result >= sizeof(mqtt_url)) {
//             MG_ERROR(("Error: MQTT URL truncated or formatting error"));
//         } else {
//             set_mqtt_url(mqtt_url);
//             MG_INFO(("MQTT URL set: %s", mqtt_url));
//         }
//
//         // Добавление таймера для MQTT
//         MG_INFO(("Adding MQTT timer"));
//         mg_timer_add(mgr, 3000, MG_TIMER_REPEAT | MG_TIMER_RUN_NOW,
//         timer_fn_mqtt, mgr); *flagmqtt = true; // Устанавливаем флаг, что
//         инициализация выполнена
//     } else {
//         MG_INFO(("MQTT is disabled in settings"));
//         *flagmqtt = true; // Устанавливаем флаг, чтобы не пытаться
//         инициализировать снова
//     }
// }

/******************** Zerg section ****************************/
// Проверка валидности данных
bool is_settings_valid(const HTTPSsettings *settings) {
  // Если указатель NULL, возвращаем false
  if (settings == NULL) {
    return false;
  }

  // Проверяем магическое значение
  if (settings->magic != SETTINGS_MAGIC_VALUE) {
    return false;
  }

  // Проверяем контрольную сумму и целостность строковых полей
  uint32_t calculated_crc = calculate_crc(settings);
  return (calculated_crc == settings->crc) && settings_strings_terminated(settings);
}

// Инициализация настроек HTTPS
bool initialize_https_settings(void) {
	printf("[SET] struct=%u slot=%u\n", (unsigned)sizeof(HTTPSsettings),(unsigned)SETTINGS_ALIGNED_SIZE);
  // Получаем указатель на действительные настройки
  const HTTPSsettings *valid_settings = get_valid_settings();

  // Если валидных настроек нет, создаем настройки по умолчанию
  if (valid_settings == NULL) {
    printf("No valid settings found, resetting to defaults\n");
    return reset_to_defaults();
  }

  if (valid_settings->ota_pending == 1) {
    // During OTA trial — do NOT write anything to Flash here.
    // Bootloader tracks ota_boot_retries; mg_ota_commit() clears ota_pending.
    // Writing Flash here would break the retry counter.
    uint32_t vtor = *(volatile uint32_t *)0xE000ED08;
    uint8_t current_bank = (vtor == 0x08100000) ? 1 : 0;
    printf("[OTA] Trial boot: bank=%u pending=%u state=%u retries=%u\n",
           current_bank, valid_settings->ota_pending,
           valid_settings->ota_state, valid_settings->ota_boot_retries);
  }

  return true;
}

// Сброс настроек к значениям по умолчанию
bool reset_to_defaults(void) {
  printf("Resetting HTTPS settings to defaults\n");

  // Инициализируем буфер значениями по умолчанию
  HTTPSsettings *default_settings = (HTTPSsettings *)writebuf;
  memset(default_settings, 0, sizeof(HTTPSsettings));
  /* Не терять состояние OTA: активный банк, счётчики, версии и CRC образов. */
  if (s_ota_cache_ok) {
    ota_cache_restore(default_settings);
  }

  // Устанавливаем значения по умолчанию
  default_settings->magic = SETTINGS_MAGIC_VALUE;
  strcpy(default_settings->domain, "zagotovka.examle.com");
  default_settings->port = 8443;         // Стандартный порт mangoose
  default_settings->timeout = 5000;      // Тайм-аут 5 секунд
  default_settings->retry_cnt = 3;       // 3 попытки
  default_settings->connection_mode = 0; // Режим соединения по умолчанию

  // Очистим TLS-связанные поля
  memset(default_settings->tls_key, 0, sizeof(default_settings->tls_key));
  memset(default_settings->tls_cert, 0, sizeof(default_settings->tls_cert));
  memset(default_settings->tls_ca, 0, sizeof(default_settings->tls_ca));
  memset(default_settings->telegram_token, 0,
         sizeof(default_settings->telegram_token));

  // Вычисляем CRC и записываем настройки во флеш
  default_settings->crc = calculate_crc(default_settings);
  printf("Default settings prepared, magic: 0x%08lu, crc: 0x%08lu\n",
         default_settings->magic, default_settings->crc);

  bool result = write_settings_to_flash(default_settings);
  printf("Write to flash result: %d\n", result);

  return result;
}

// Восстановление из резервной копии
bool restore_from_backup(void) {
  // Проверяем валидность резервной копии
  if (!is_settings_valid(flash_settings_backup)) {
    return false;
  }

  // Копируем резервную копию во временный буфер
  memcpy(writebuf, flash_settings_backup, sizeof(HTTPSsettings));

  // Записываем во флеш
  return write_settings_to_flash((const HTTPSsettings *)writebuf);
}

// Создание резервной копии настроек
bool backup_settings(void) {
  // Проверяем валидность основной копии
  if (!is_settings_valid(flash_settings)) {
    return false;
  }

  // Копируем основную копию во временный буфер
  memcpy(writebuf, flash_settings, sizeof(HTTPSsettings));

  // Записываем во флеш
  return write_settings_to_flash((const HTTPSsettings *)writebuf);
}

// Функции доступа к полям настроек
bool https_get_domain(char *domain, size_t max_len) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL || domain == NULL || max_len == 0) {
    return false;
  }

  strncpy(domain, settings->domain, max_len - 1);
  domain[max_len - 1] = '\0'; // Убедимся, что строка завершена нулем
  return true;
}

bool https_set_domain(const char *domain) {
  if (domain == NULL) {
    return false;
  }

  // Получаем текущие настройки
  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults(); // Если нет валидных настроек, создаем
                                // настройки по умолчанию
  }

  // Копируем текущие настройки во временный буфер
  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  // Обновляем конкретное поле
  strncpy(new_settings->domain, domain, sizeof(new_settings->domain) - 1);
  new_settings->domain[sizeof(new_settings->domain) - 1] = '\0';

  // Записываем обновленные настройки
  return write_settings_to_flash(new_settings);
}

bool https_get_tls_key(char *key, size_t max_len) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL || key == NULL || max_len == 0) {
    return false;
  }

  strncpy(key, settings->tls_key, max_len - 1);
  key[max_len - 1] = '\0';
  return true;
}

bool https_set_tls_key(const char *key) {
  if (key == NULL) {
    return false;
  }

  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  strncpy(new_settings->tls_key, key, sizeof(new_settings->tls_key) - 1);
  new_settings->tls_key[sizeof(new_settings->tls_key) - 1] = '\0';

  s_tls_loaded = false;  /* invalidate TLS cert+key cache */
  return update_and_write_settings(new_settings);
}

bool https_get_tls_cert(char *cert, size_t max_len) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL || cert == NULL || max_len == 0) {
    return false;
  }

  strncpy(cert, settings->tls_cert, max_len - 1);
  cert[max_len - 1] = '\0';
  return true;
}

bool https_set_tls_cert(const char *cert) {
  if (cert == NULL) {
    return false;
  }

  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  strncpy(new_settings->tls_cert, cert, sizeof(new_settings->tls_cert) - 1);
  new_settings->tls_cert[sizeof(new_settings->tls_cert) - 1] = '\0';

  s_tls_loaded = false;  /* invalidate TLS cert+key cache */
  return update_and_write_settings(new_settings);
}

bool https_get_tls_ca(char *ca, size_t max_len) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL || ca == NULL || max_len == 0) {
    return false;
  }

  strncpy(ca, settings->tls_ca, max_len - 1);
  ca[max_len - 1] = '\0';
  return true;
}

bool https_set_tls_ca(const char *ca) {
  if (ca == NULL) {
    return false;
  }

  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  strncpy(new_settings->tls_ca, ca, sizeof(new_settings->tls_ca) - 1);
  new_settings->tls_ca[sizeof(new_settings->tls_ca) - 1] = '\0';

  return update_and_write_settings(new_settings);
}

bool https_get_telegram_token(char *token, size_t max_len) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL || token == NULL || max_len == 0) {
    return false;
  }

  strncpy(token, settings->telegram_token, max_len - 1);
  token[max_len - 1] = '\0';
  return true;
}

bool https_set_telegram_token(const char *token) {
  if (token == NULL) {
    return false;
  }

  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  strncpy(new_settings->telegram_token, token,
          sizeof(new_settings->telegram_token) - 1);
  new_settings->telegram_token[sizeof(new_settings->telegram_token) - 1] = '\0';

  return update_and_write_settings(new_settings);
}

uint16_t https_get_port(void) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL) {
    return 8443; // Порт по умолчанию, если настройки недоступны
  }

  return settings->port;
}

bool https_set_port(uint16_t port) {
  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  new_settings->port = port;

  return update_and_write_settings(new_settings);
}

uint32_t https_get_timeout(void) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL) {
    return 5000; // Тайм-аут по умолчанию
  }

  return settings->timeout;
}

bool https_set_timeout(uint32_t timeout) {
  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  new_settings->timeout = timeout;

  return update_and_write_settings(new_settings);
}

uint8_t https_get_retry_cnt(void) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL) {
    return 3; // Число попыток по умолчанию
  }

  return settings->retry_cnt;
}

bool https_set_retry_cnt(uint8_t retry_cnt) {
  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  new_settings->retry_cnt = retry_cnt;

  return update_and_write_settings(new_settings);
}

uint8_t https_get_connection_mode(void) {
  const HTTPSsettings *settings = get_valid_settings();
  if (settings == NULL) {
    return 0; // Режим по умолчанию
  }

  return settings->connection_mode;
}

bool https_set_connection_mode(uint8_t mode) {
  const HTTPSsettings *current = get_valid_settings();
  if (current == NULL) {
    return reset_to_defaults();
  }

  memcpy(writebuf, current, sizeof(HTTPSsettings));
  HTTPSsettings *new_settings = (HTTPSsettings *)writebuf;

  new_settings->connection_mode = mode;

  return update_and_write_settings(new_settings);
}

// Функция проверки наличия действительных настроек во Flash
bool has_valid_settings(void) { return get_valid_settings() != NULL; }

/************************** PID Controller *********************************/

/* ──── Таблица пресетов (из Plan_PID.txt) ──── */
typedef struct {
  uint16_t Ts_ms;
  float lambda_factor;
  uint8_t pwm_start;
  uint8_t pwm_max;
  float temp_max;
  float temp_min;
  uint16_t pause_sec;
  float Kp;
  float Ki;
  float Kd;
} PidPreset_t;

/* ──── Таблица пресетов (безопасная версия) ──── */
/*
 * temp_max  — аварийный порог останова автотюна и PID
 * temp_min  — нижний аварийный порог
 * pwm_max   — ограничение мощности во время автотюна
 * pwm_start — начальная мощность (рабочая точка до тюна)
 * Ts_ms     — период: DS18B20 min=750ms, DHT22 min=2000ms
 *
 * SAFETY: автотюн обязан проверять T < temp_max каждый тик
 *         и T > temp_min для охлаждающих контуров
 */

static const PidPreset_t pid_presets[] = {

  /* ──────────────────────────────────────────────────────────────────
   * Idx  Ts_ms   lf     ps   pm   Tmax   Tmin    pause  Kp     Ki      Kd
   * ────────────────────────────────────────────────────────────────── */

  /* 0 - Placeholder (не использовать) */
  { 1000, 0.5f,   30, 100, 100.0f,  -55.0f,    0, 0.0f,  0.0f,   0.0f },

  /* 1 - Паяльная станция
   * DS18B20 only — DHT22 слишком медленный для этого объекта
   * Ts=1000ms — минимум для DS18B20
   * temp_max=150°C — типичный предел жала/платформы
   * pwm_max=100% — допустимо, объект металл, инерция низкая
   * ВНИМАНИЕ: пользователь должен убедиться что Tset < 125°C        */
  { 1000, 0.3f,   30, 100, 150.0f,  -55.0f,    0, 10.0f, 0.5f,   1.0f },

  /* 2 - Кулер (охлаждение, вентилятор)
   * Инверсный контур: Kp/Ki отрицательные
   * temp_max=70°C — порог перегрева охлаждаемого объекта
   * pwm_max=100% — вентилятор, нет риска перегрева от PWM           */
  { 1000, 0.5f,   20, 100,  70.0f,  -55.0f,    0, -5.0f, -0.1f,  0.0f },

  /* 3 - 3D-принтер (хотэнд/стол)
   * Ts=1000ms — DS18B20 минимум
   * temp_max=120°C — PLA/PETG, для ABS пользователь меняет Tset
   * pwm_max=100% — хотэнд допускает полную мощность
   * safety_margin встроен: temp_max на 20-30°C выше типичного Tset  */
  { 1000, 0.4f,   30, 100, 120.0f,   0.0f,     0, 5.0f,  0.2f,   0.5f },

  /* 4 - Форточка/вентиляция (инверсный, сервопривод или вентилятор)
   * Ts=2000ms — совместим и с DS18B20 и с DHT22
   * temp_max=60°C — помещение, нет риска
   * pwm_max=100% — привод форточки                                   */
  { 2000, 0.5f,   20, 100,  60.0f,  -55.0f,    0, -2.0f, -0.05f, 0.0f },

  /* 5 - Тёплый пол
   * Ts=5000ms — медленный объект, DHT22 совместим
   * temp_max=40°C — защита стяжки/покрытия (типичный Tset=28-35°C)
   * pwm_max=70%  — ограничение мощности, исключает перегрев стяжки
   * ВНИМАНИЕ: если Tset > 35°C — пользователь меняет temp_max сам   */
  { 5000, 0.8f,   20,  70,  40.0f,   0.0f,     0, 2.0f,  0.05f,  0.0f },

  /* 6 - Холодильник
   * Ts=5000ms — компрессор, быстрый цикл вреден
   * pause_sec=180 — защита компрессора: минимум 3 мин между включ.
   * temp_max=10°C — верхний порог (инверсный контур охлаждения)
   * temp_min=-25°C — защита от заморозки обычного холодильника
   * pwm_max=100% — компрессор on/off                                 */
  { 5000, 1.0f,   40, 100,  10.0f,  -25.0f,  180, -10.0f,-0.2f,  0.0f },

  /* 7 - Аквариум
   * Ts=3000ms — DS18B20 и DHT22 совместимы
   * temp_max=32°C — критический порог для большинства рыб
   *                 типичный Tset=24-26°C, запас ~6°C
   * pwm_max=60%  — нагреватель аквариума, малая инерция воды
   * ВНИМАНИЕ: temp_max=32°C жёстко, пользователь не должен
   *           ставить Tset > 28°C для этого пресета                 */
  { 3000, 0.6f,   20,  60,  32.0f,   15.0f,   0, 2.0f,  0.05f,  0.0f },

  /* 8 - Инкубатор
   * Ts=3000ms — DS18B20 и DHT22 совместимы
   * temp_max=40°C — критично: выше 40°C гибель эмбрионов
   *                 типичный Tset=37-38°C, запас всего 2°C
   * pwm_max=50%  — малая мощность нагревателя, точное регулирование
   * lambda=0.4   — более агрессивное регулирование для точности      */
  { 3000, 0.4f,   20,  50,  40.0f,   35.0f,   0, 5.0f,  0.1f,   0.0f },

  /* 9 - Теплица
   * Ts=5000ms — медленный объект, DHT22 совместим
   * temp_max=35°C — защита растений
   * pwm_max=80%  — обогреватель теплицы
   * temp_min=5°C — защита от заморозки                               */
  { 5000, 0.7f,   20,  80,  35.0f,   5.0f,    0, 2.0f,  0.05f,  0.0f },
};
#define PID_PRESET_COUNT (sizeof(pid_presets) / sizeof(pid_presets[0]))

/* ──── apply_pid_preset: копирует параметры пресета в слот ──── */
static void apply_pid_preset(int slot, uint8_t preset_idx) {
  if (preset_idx == 0 || preset_idx >= PID_PRESET_COUNT)
    return;
  const PidPreset_t *p = &pid_presets[preset_idx];
  PidConf[slot].preset = preset_idx;
  PidConf[slot].Ts_ms = p->Ts_ms;
  PidConf[slot].lambda_factor = p->lambda_factor;
  PidConf[slot].pwm_start = p->pwm_start;
  PidConf[slot].pwm_max = p->pwm_max;
  PidConf[slot].temp_max = p->temp_max;
  PidConf[slot].temp_min = p->temp_min;
  PidConf[slot].pause_sec = p->pause_sec;
  /* Устанавливаем типовые Kp/Ki/Kd для проверки работы */
  PidConf[slot].Kp = p->Kp;
  PidConf[slot].Ki = p->Ki;
  PidConf[slot].Kd = p->Kd;
}

void apply_pid_preset_extern(int slot, uint8_t preset_idx) {
  apply_pid_preset(slot, preset_idx);
}

/* ──── gen_pid_json: формирует JSON для /api/pid/get ──── */
void gen_pid_json(char *buffer, int buffer_size) {
  int pos = 0;
  pos += snprintf(buffer + pos, buffer_size - pos,
                  "{\"lang\":\"%s\",\"pidline\":%d,\"pid\":[", SetSettings.lang,
                  SetSettings.pidline);

  for (int i = 0; i < PID_MAX_SLOTS && pos < buffer_size - 100; i++) {
    if (i > 0)
      pos += snprintf(buffer + pos, buffer_size - pos, ",");

    /* Имя PWM-пина и его Duty */
    const char *pin_name = "";
    uint16_t pin_id = PidConf[i].pwm_pin_id;
    int current_duty = 0;
    if (pin_id >= 1 && pin_id <= NUMPIN) {
      pin_name = PinsInfo[pin_id - 1].pins;
      current_duty = PinsConf[pin_id - 1].dvalue;
    }

    pos += snprintf(buffer + pos, buffer_size - pos,
                    "{\"id\":%d,\"pins\":\"%s\",\"pinact\":", i + 1, pin_name);

    /* pinact объект */
    if (pin_id >= 1 && pin_id <= NUMPIN) {
      pos += snprintf(buffer + pos, buffer_size - pos, "{\"%s\":%d}", pin_name,
                      pin_id);
    } else {
      pos += snprintf(buffer + pos, buffer_size - pos, "{}");
    }

    char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), PidConf[i].tmpset, 1);
    char s_tc[16]; fmt_float(s_tc, sizeof(s_tc), PidConf[i].tmpcur, 1);
    uint16_t sp_id = PidConf[i].sensor_pin_id;
    const char *sp_name = (PidConf[i].selsens != PID_SENS_NONE &&
                           sp_id >= 1 && sp_id <= NUMPIN)
                          ? PinsInfo[sp_id - 1].pins : "";
    int tmpok = (PidConf[i].selsens != PID_SENS_NONE &&
                 PidConf[i].stale_cnt == 0) ? 1 : 0;
    char ce_raw[COND_LEN];
    char ce_expr[2 * COND_LEN + 8];
    cond_text_copy(PidConf[i].cond, ce_raw, sizeof(ce_raw));
    json_escape_str(ce_expr, ce_raw, sizeof(ce_expr));
    pos += snprintf(buffer + pos, buffer_size - pos,
                    ",\"selsens\":\"%d\",\"sernum\":\"%s\",\"presets\":\"%d\""
                    ",\"tmpset\":\"%s\",\"tmpcur\":\"%s\""
                    ",\"duty\":%d,\"info\":\"%s\",\"onoff\":%d"
                    ",\"cond\":%d,\"cexpr\":\"%s\""
                    ",\"tune_state\":%d,\"tune_progress\":%d"
                    ",\"sensor_pin_id\":%d,\"sensor_pin\":\"%s\",\"tmpok\":%d}",
                    (int)PidConf[i].selsens, PidConf[i].sernum,
                    PidConf[i].preset, s_ts, s_tc,
                    current_duty, PidConf[i].info, PidConf[i].onoff,
                    PidConf[i].cond, ce_expr,
                    (int)PidConf[i].tune_state, (int)PidConf[i].tune_progress,
                    (int)sp_id, sp_name, tmpok);
  }
pos += snprintf(buffer + pos, buffer_size - pos, "]}");
 }

/* ──── pid_bind_ds18b20: привязка PID-слота к DS18B20 по серийному номеру ────
 * Ищет датчик с серийником PidConf[slot].sernum и записывает кэш
 * sensor_pin_id / sensor_sub_idx. Возвращает true, если датчик найден. */
static bool pid_bind_ds18b20(int slot) {
  const char *want = PidConf[slot].sernum;
  if (want[0] == '\0')
    return false;

  for (int p = 0; p < MAX_DS18B20_P; p++) {
    if (ds18b20[p].typsensr != 1)
      continue;
    for (int s = 0; s < ds18b20[p].numsens && s < MAX_DS18B20_PER_PIN; s++) {
      const uint8_t *a = ds18b20[p].sensors[s].addr;
      char addr_str[17];
      snprintf(addr_str, sizeof(addr_str), "%02X%02X%02X%02X%02X%02X%02X%02X",
               a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
      if (strcasecmp(addr_str, want) == 0) {
        PidConf[slot].sensor_pin_id  = ds18b20[p].id;
        PidConf[slot].sensor_sub_idx = (uint8_t)s;
        return true;
      }
    }
  }
  return false;
}

/* ──── parse_pid_json: парсит JSON от /api/pid/set ──── */


void parse_pid_json(const char *json) {
  struct mg_str body = mg_str_n(json, strlen(json));
  g_cond_error = false;

  long id_val = mg_json_get_long(body, "$.id", -1);
  if (id_val < 0) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  int id = (int)id_val - 1;
  if (id < 0 || id >= PID_MAX_SLOTS) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  /* Дополнительное условие работы регулятора. Разбираем ДО применения
   * остальных полей: некорректное условие не должно оставлять слот
   * изменённым наполовину. "cexpr" - свободное выражение, "cond" - номер. */
  int pid_cond = cond_parse_json(body);
  if (pid_cond == COND_PARSE_ERR) {
    if (my_DgnTaskHandle)
      xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }

  int pa_ofs = mg_json_get(body, "$.pinact", NULL);
  if (pa_ofs >= 0) {
    struct mg_str pa = mg_str_n(json + pa_ofs, strlen(json) - (size_t)pa_ofs);
    size_t pos = 0;
    struct mg_str key, val;
    if ((pos = mg_json_next(pa, pos, &key, &val)) > 0) {
      long pwm = mg_json_get_long(val, "$", 0);
      if (pwm == 0 || IsPinId((int)pwm))
        PidConf[id].pwm_pin_id = (uint16_t)pwm;
    }
  }

  if (mg_json_get(body, "$.selsens", NULL) >= 0) {
    char *sv_str = mg_json_get_str(body, "$.selsens");
    if (sv_str) {
      PidConf[id].selsens = (PidSensorType_e)atoi(sv_str);
      mg_free(sv_str);
    } else {
      PidConf[id].selsens = (PidSensorType_e)mg_json_get_long(body, "$.selsens", 0);
    }
  }

  char *sernum = mg_json_get_str(body, "$.sernum");
  if (sernum) {
    strncpy(PidConf[id].sernum, sernum, sizeof(PidConf[id].sernum) - 1);
    PidConf[id].sernum[sizeof(PidConf[id].sernum) - 1] = '\0';
    mg_free(sernum);
  }

  if (mg_json_get(body, "$.sensor_pin_id", NULL) >= 0) {
    long sp = mg_json_get_long(body, "$.sensor_pin_id", 0);
    if (sp == 0 || IsPinId((int)sp))
      PidConf[id].sensor_pin_id = (uint16_t)sp;
  }

  if (mg_json_get(body, "$.presets", NULL) >= 0) {
    char *pv_str = mg_json_get_str(body, "$.presets");
    long pv = 0;
    if (pv_str) {
      pv = atol(pv_str);
      mg_free(pv_str);
    } else {
      pv = mg_json_get_long(body, "$.presets", 0);
    }
    if (pv > 0 && pv < (int)PID_PRESET_COUNT) {
      apply_pid_preset(id, (uint8_t)pv);
    }
  }

  if (mg_json_get(body, "$.tmpset", NULL) >= 0) {
    char *ts_str = mg_json_get_str(body, "$.tmpset");
    if (ts_str) {
      PidConf[id].tmpset = (float)atof(ts_str);
      mg_free(ts_str);
    } else {
      double dval = 0;
      if (mg_json_get_num(body, "$.tmpset", &dval)) {
        PidConf[id].tmpset = (float)dval;
      } else {
        PidConf[id].tmpset = (float)mg_json_get_long(body, "$.tmpset", 0);
      }
    }
  }

  char *info = json_get_str_allow_empty(body, "$.info");
  if (info) {
    strncpy(PidConf[id].info, info, sizeof(PidConf[id].info) - 1);
    PidConf[id].info[sizeof(PidConf[id].info) - 1] = '\0';
    mg_free(info);
  }

  if (mg_json_get(body, "$.onoff", NULL) >= 0) {
    PidConf[id].onoff = (uint8_t)mg_json_get_long(body, "$.onoff", 0);
  }

  /* Дополнительное условие работы регулятора (вычислено выше) */
  if (pid_cond != COND_PARSE_KEEP) {
    PidConf[id].cond = (uint8_t)pid_cond;
  }

  /* Привязка к конкретному датчику. Выполняется только если UI прислал хотя бы
   * одно из полей выбора датчика (частичные запросы, например переключение
   * onoff, существующую привязку не трогают). */
  bool sens_touched = (mg_json_get(body, "$.selsens", NULL) >= 0) ||
                      (mg_json_get(body, "$.sernum", NULL) >= 0) ||
                      (mg_json_get(body, "$.sensor_pin_id", NULL) >= 0);
  if (sens_touched) {
    if (PidConf[id].selsens == PID_SENS_DS18B20) {
      if (pid_bind_ds18b20(id)) {
        printf("[PID] DS18B20 matched: slot=%d pin_id=%d sub=%d\r\n", id,
               PidConf[id].sensor_pin_id, PidConf[id].sensor_sub_idx);
      } else {
        PidConf[id].sensor_pin_id  = 0;
        PidConf[id].sensor_sub_idx = 0;
        printf("[PID] DS18B20 not found: slot=%d sernum=%s\r\n", id,
               PidConf[id].sernum);
      }
    } else if (PidConf[id].selsens == PID_SENS_DHT22) {
      long sp = mg_json_get_long(body, "$.sensor_pin_id", -1);
      bool found = false;
      if (sp > 0) {
        for (int p = 0; p < MAX_DHT22_P; p++) {
          if (dht22[p].typsensr == 2 && dht22[p].id == (uint8_t)sp) {
            found = true;
            break;
          }
          }
        }
      if (found) {
        PidConf[id].sensor_pin_id  = (uint8_t)sp;
        PidConf[id].sensor_sub_idx = 0;
        PidConf[id].sernum[0]      = '\0';
        printf("[PID] DHT22 bound: slot=%d pin_id=%ld\r\n", id, sp);
      } else {
        PidConf[id].sensor_pin_id  = 0;
        PidConf[id].sensor_sub_idx = 0;
        printf("[PID] DHT22 pin id=%ld not found: slot=%d\r\n", sp, id);
      }
    } else {
      PidConf[id].sensor_pin_id  = 0;
      PidConf[id].sensor_sub_idx = 0;
    }
  }

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);

  { char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), PidConf[id].tmpset, 1);
    printf("[PID] Slot %d updated: pwm=%d sens=%d preset=%d tmpset=%s "
         "onoff=%d\r\n",
         id, PidConf[id].pwm_pin_id, (int)PidConf[id].selsens,
         PidConf[id].preset, s_ts, PidConf[id].onoff); }
}

/* ──── parse_pidline_json: парсит { "pidline": N } ──── */
void parse_pidline_json(char *json_string, struct dbSettings *settings) {
  struct mg_str body = mg_str_n(json_string, strlen(json_string));
  long pidline = mg_json_get_long(body, "$.pidline", -1);
  if (pidline >= 0) {
    settings->pidline = (uint8_t)pidline;
  }
  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
}

/* ──── handle_pid_get: HTTP GET /api/pid/get ──── */
void handle_pid_get(struct mg_connection *c) {
  char buf[640];

  mg_printf(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n");

  int len = snprintf(buf, sizeof(buf),
                     "{\"lang\":\"%s\",\"pidline\":%d,\"pid\":[",
                     SetSettings.lang, SetSettings.pidline);
  mg_http_write_chunk(c, buf, (size_t)len);

  for (int i = 0; i < PID_MAX_SLOTS; i++) {
    dbPidConf pid;
    taskENTER_CRITICAL();
    pid = PidConf[i];
    taskEXIT_CRITICAL();

    if (i > 0)
      mg_send(c, ",", 1);

    const char *pin_name = "";
    uint16_t pin_id = pid.pwm_pin_id;
    int current_duty = 0;
    if (pin_id >= 1 && pin_id <= NUMPIN) {
      pin_name = PinsInfo[pin_id - 1].pins;
      taskENTER_CRITICAL();
      current_duty = PinsConf[pin_id - 1].dvalue;
      taskEXIT_CRITICAL();
    }

    len = snprintf(buf, sizeof(buf),
                   "{\"id\":%d,\"pins\":\"%s\",\"pinact\":",
                   i + 1, pin_name);
    mg_http_write_chunk(c, buf, (size_t)len);

    if (pin_id >= 1 && pin_id <= NUMPIN) {
      len = snprintf(buf, sizeof(buf), "{\"%s\":%d}", pin_name, pin_id);
    } else {
      len = snprintf(buf, sizeof(buf), "{}");
    }
    mg_http_write_chunk(c, buf, (size_t)len);

    { char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), pid.tmpset, 1);
      char s_tc[16]; fmt_float(s_tc, sizeof(s_tc), pid.tmpcur, 1);
      uint16_t sp_id = pid.sensor_pin_id;
      const char *sp_name = (pid.selsens != PID_SENS_NONE &&
                             sp_id >= 1 && sp_id <= NUMPIN)
                            ? PinsInfo[sp_id - 1].pins : "";
      int tmpok = (pid.selsens != PID_SENS_NONE && pid.stale_cnt == 0) ? 1 : 0;
      char ce_raw[COND_LEN];
      char ce_expr[2 * COND_LEN + 8];
      cond_text_copy(pid.cond, ce_raw, sizeof(ce_raw));
      json_escape_str(ce_expr, ce_raw, sizeof(ce_expr));
      len = snprintf(buf, sizeof(buf),
                   ",\"selsens\":\"%d\",\"sernum\":\"%s\",\"presets\":\"%d\""
                   ",\"tmpset\":\"%s\",\"tmpcur\":\"%s\""
                   ",\"duty\":%d,\"info\":\"%s\",\"onoff\":%d"
                   ",\"cond\":%d,\"cexpr\":\"%s\""
                   ",\"tune_state\":%d,\"tune_progress\":%d"
                   ",\"sensor_pin_id\":%d,\"sensor_pin\":\"%s\",\"tmpok\":%d}",
                   (int)pid.selsens, pid.sernum,
                   pid.preset, s_ts, s_tc,
                   current_duty, pid.info, pid.onoff,
                   pid.cond, ce_expr,
                   (int)pid.tune_state, (int)pid.tune_progress,
                   (int)sp_id, sp_name, tmpok); }
    mg_http_write_chunk(c, buf, (size_t)len);
  }

  mg_send(c, "]}", 2);
}

#define PID_POST_HDR "Connection: close\r\n" \
                     "Content-Type: application/json\r\n" \
                     "Cache-Control: no-cache\r\n"

/* ──── handle_pid_set: HTTP POST /api/pid/set ──── */
void handle_pid_set(struct mg_connection *c, struct mg_http_message *hm) {
  if (hm->body.len == 0) {
    mg_http_reply(c, 400, PID_POST_HDR, "{\"error\":\"empty body\"}");
    return;
  }
  if (hm->body.len >= G_BODY_SIZE) {
    mg_http_reply(c, 413, PID_POST_HDR, "{\"error\":\"payload too large\"}");
    return;
  }

  memcpy(g_body, hm->body.buf, hm->body.len);
  g_body[hm->body.len] = '\0';

  parse_pid_json(g_body);

  /* Некорректное условие — 400, слот PID не изменён */
  if (g_cond_error) {
    mg_http_reply(c, 400, PID_POST_HDR, "{\"status\":false,\"message\":\"%s\"}",
                  g_cond_error_msg);
    return;
  }

  /* Сохранение на Flash */
  uint8_t num = 6;
  xQueueSend(usbQueueHandle, &num, 0);
  /* Встроенный пул выражений мог измениться (новое свободное условие) */
  if (cond_pool_take_dirty()) {
    num = 8;
    if (xQueueSend(usbQueueHandle, &num, 0) != pdPASS) cond_pool_set_dirty();
  }

  mg_http_reply(c, 200, PID_POST_HDR, "{\"status\":\"ok\"}");
  /* НЕТ pvPortMalloc / vPortFree */
}

/* ──── handle_pidline_set: HTTP POST /api/pidline/set ──── */
void handle_pidline_set(struct mg_connection *c, struct mg_http_message *hm) {
  /* Копируем тело в стековый буфер для NUL-терминации перед cJSON_Parse */
  char buf[512];
  if (hm->body.len >= sizeof(buf)) {
    mg_http_reply(c, 413, PID_POST_HDR,
                  "{\"error\":\"payload too large\"}");
    return;
  }
  memcpy(buf, hm->body.buf, hm->body.len);
  buf[hm->body.len] = '\0';

  parse_pidline_json(buf, &SetSettings);
  mark_slice_dirty(&g_ver_pid);

  /* Сохранение настроек */
  uint8_t num = 2;
  xQueueSend(usbQueueHandle, &num, 0);

  mg_http_reply(c, 200, PID_POST_HDR, "{\"status\":\"ok\"}");
}

/* ──── pid_read_temperature: читает T из ds18b20[]/dht22[] ──── */
float pid_read_temperature(int slot) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return -999.0f;

  if (PidConf[slot].selsens == PID_SENS_DS18B20) {
    /* Быстрый путь: кэшированные sensor_pin_id / sensor_sub_idx. Если кэш не
     * сработал (пин не найден, например после пересканирования шины или для
     * слота, сохранённого до исправления привязки), один раз перепривязываемся
     * по серийному номеру. */
    for (int attempt = 0; attempt < 2; attempt++) {
      uint8_t pin_id = PidConf[slot].sensor_pin_id;
      uint8_t sub    = PidConf[slot].sensor_sub_idx;
      for (int p = 0; p < MAX_DS18B20_P; p++) {
        if (ds18b20[p].id == pin_id && ds18b20[p].typsensr == 1 &&
            ds18b20[p].onoff) {
          if (sub < ds18b20[p].numsens && ds18b20[p].sensors[sub].valid) {
            return ds18b20[p].sensors[sub].temp;
          }
          return -999.0f; /* датчик не валиден или sub вне диапазона */
        }
      }
      if (attempt == 0 && !pid_bind_ds18b20(slot))
        break;
    }
    return -999.0f; /* пин не найден */
  } else if (PidConf[slot].selsens == PID_SENS_DHT22) {
    /* Поиск по pin ID */
    for (int p = 0; p < MAX_DHT22_P; p++) {
      if (dht22[p].typsensr != 2 || !dht22[p].onoff)
        continue;
      if (dht22[p].id == PidConf[slot].sensor_pin_id) {
        if (dht22[p].valid) {
          return dht22[p].temp;
        }
        return -999.0f;
      }
    }
    return -999.0f;
  }

  return -999.0f;
}

/* ──── is_pin_in_autotune: true если pin_id занят автотюном PID ──── */
bool is_pin_in_autotune(uint8_t pin_id) {
  for (int i = 0; i < PID_MAX_SLOTS; i++) {
    if (PidConf[i].pwm_pin_id == (uint16_t)(pin_id + 1) &&
        (PidConf[i].tune_state == PID_TUNE_STEP ||
         PidConf[i].tune_state == PID_TUNE_BIAS)) {
      return true;
    }
  }
  return false;
}

/* ──── pid_set_pwm: устанавливает duty% на PWM-пин ──── */
void pid_set_pwm(int slot, uint8_t duty) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return;
  uint16_t pin_id = PidConf[slot].pwm_pin_id;
  if (pin_id < 1 || pin_id > NUMPIN)
    return;
  int pin_idx = pin_id - 1;
  if (PinsConf[pin_idx].topin != 5)
    return; /* не PWM-пин */

  if (duty > 100)
    duty = 100;

  /* Записываем duty в PinsConf для консистентности */
  PinsConf[pin_idx].dvalue = duty;

  /* Расчёт pulse аналогично InitPin (setings.c) */
  uint32_t period = PinsConf[pin_idx].pwmmax;
  uint32_t pulse = (uint32_t)((uint64_t)duty * period / 100ULL);

  __HAL_TIM_SET_COMPARE(&htim[pin_idx], PinsInfo[pin_idx].tim_channel, pulse);
}

/* ──── pid_set_pwm_f: устанавливает duty% (float) на PWM-пин ──── */
/* Используется автотюном для дробной точности бинарного поиска.    */
void pid_set_pwm_f(int slot, float duty) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return;
  uint16_t pin_id = PidConf[slot].pwm_pin_id;
  if (pin_id < 1 || pin_id > NUMPIN)
    return;
  int pin_idx = pin_id - 1;
  if (PinsConf[pin_idx].topin != 5)
    return; /* не PWM-пин */

  if (duty < 0.0f)
    duty = 0.0f;
  if (duty > 100.0f)
    duty = 100.0f;

  /* Записываем округлённое значение в dvalue для UI */
  PinsConf[pin_idx].dvalue = (int)(duty + 0.5f);

  /* Расчёт pulse с дробной точностью */
  uint32_t period = PinsConf[pin_idx].pwmmax;
  uint32_t pulse = (uint32_t)(duty * (float)period / 100.0f + 0.5f);

  __HAL_TIM_SET_COMPARE(&htim[pin_idx], PinsInfo[pin_idx].tim_channel, pulse);
}

/* ──── Адаптивная стабилизация: утилита ──── */
#define IIR_ALPHA 0.90f
/* Пороги σ/err и счётчик стабильности теперь в PidConf[slot] — зависят от датчика.
 * Инициализируются в pid_autotune_start(). */

static float tune_calc_sigma(int slot) {
  float avg = 0.0f;
  for (int i = 0; i < 10; i++)
    avg += PidConf[slot].tune_T_samples[i];
  avg /= 10.0f;
  float sum_sq = 0.0f;
  for (int i = 0; i < 10; i++) {
    float d = PidConf[slot].tune_T_samples[i] - avg;
    sum_sq += d * d;
  }
  return sqrtf(sum_sq / 10.0f);
}

/* ──── pid_autotune_start: инициализация авто-тюна ──── */
void pid_autotune_start(int slot) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return;

  /* Проверка: датчик и PWM должны быть назначены */
  if (PidConf[slot].pwm_pin_id == 0 || PidConf[slot].selsens == PID_SENS_NONE) {
    printf("[PID] AutoTune ERROR: slot=%d not configured (pwm=%d sens=%d)\r\n",
           slot, PidConf[slot].pwm_pin_id, (int)PidConf[slot].selsens);
    PidConf[slot].tune_state = PID_TUNE_ERROR;
    return;
  }

  /* ── 1. Адаптивные пороги под тип датчика ── */
  if (PidConf[slot].selsens == PID_SENS_DS18B20) {
    PidConf[slot].tune_sigma_thr = 0.10f;  /* DS18B20 шум ~0.05-0.08°C */
    PidConf[slot].tune_err_thr   = 0.50f;  /* точность DS18B20 +-0.5°C */
  } else {
    PidConf[slot].tune_sigma_thr = 0.30f;  /* DHT22 шум ~0.15-0.25°C   */
    PidConf[slot].tune_err_thr   = 0.50f;  /* DHT22 точность ±0.5°C    */
  }

  /* ── 2. Счётчик стабильности в тиках ── */
  /* При Ts=1000ms → 30 сек, при Ts=3000ms → 30 сек, при Ts=5000ms → 50 сек */
  PidConf[slot].tune_stable_req =
      (PidConf[slot].Ts_ms > 0)
          ? (uint16_t)(30000U / PidConf[slot].Ts_ms)
          : 30;
  if (PidConf[slot].tune_stable_req < 10)
    PidConf[slot].tune_stable_req = 10; /* минимум 10 тиков */
  PidConf[slot].tune_stable_cnt = 0;

  /* ── 3. Валидация уставок vs пределов ── */
  if (PidConf[slot].tmpset >= PidConf[slot].temp_max) {
    { char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), PidConf[slot].tmpset, 1);
      char s_tm[16]; fmt_float(s_tm, sizeof(s_tm), PidConf[slot].temp_max, 1);
      printf("[PID] AutoTune ERROR: Tset=%s >= temp_max=%s\r\n", s_ts, s_tm); }
    PidConf[slot].tune_state = PID_TUNE_ERROR;
    return;
  }
  if ((PidConf[slot].temp_max - PidConf[slot].tmpset) < 2.0f) {
    { char s_m[16]; fmt_float(s_m, sizeof(s_m), PidConf[slot].temp_max - PidConf[slot].tmpset, 1);
      printf("[PID] AutoTune ERROR: margin to temp_max < 2C (%s)\r\n", s_m); }
    PidConf[slot].tune_state = PID_TUNE_ERROR;
    return;
  }
  if (PidConf[slot].tmpset <= PidConf[slot].temp_min) {
    { char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), PidConf[slot].tmpset, 1);
      char s_tm[16]; fmt_float(s_tm, sizeof(s_tm), PidConf[slot].temp_min, 1);
      printf("[PID] AutoTune ERROR: Tset=%s <= temp_min=%s\r\n", s_ts, s_tm); }
    PidConf[slot].tune_state = PID_TUNE_ERROR;
    return;
  }

  /* ── 4. Безопасный step_delta ── */
  {
    float safe_dT = (PidConf[slot].temp_max - PidConf[slot].tmpset) * 0.5f;
    if (safe_dT < 5.0f)
      safe_dT = 5.0f; /* минимум для различимого отклика */

    if (fabsf(PidConf[slot].K_gain) > 0.001f) {
      /* Повторный тюн — K_gain известен */
      PidConf[slot].tune_step_delta = safe_dT / PidConf[slot].K_gain;
    } else {
      /* Первый тюн — консервативная оценка 30% от диапазона */
      PidConf[slot].tune_step_delta =
          0.3f * ((float)PidConf[slot].pwm_max - (float)PidConf[slot].pwm_start);
    }
    /* Жёсткие границы */
    float max_delta =
        0.6f * ((float)PidConf[slot].pwm_max - (float)PidConf[slot].pwm_start);
    if (PidConf[slot].tune_step_delta < 10.0f)
      PidConf[slot].tune_step_delta = 10.0f;
    if (PidConf[slot].tune_step_delta > max_delta)
      PidConf[slot].tune_step_delta = max_delta;
    if (PidConf[slot].tune_step_delta > 40.0f)
      PidConf[slot].tune_step_delta = 40.0f;
  }

  /* Диагностика: выведем параметры датчика */
  printf("[PID] AutoTune start: slot=%d selsens=%d sernum='%s' "
         "sensor_pin_id=%d\r\n",
         slot, (int)PidConf[slot].selsens, PidConf[slot].sernum,
         PidConf[slot].sensor_pin_id);

  /* Попытка чтения с ретраем (датчик может ещё не завершить первую конверсию) */
  float T = -999.0f;
  for (int attempt = 0; attempt < 3; attempt++) {
    T = pid_read_temperature(slot);
    { char s_t[16]; fmt_float(s_t, sizeof(s_t), T, 2);
      printf("[PID] AutoTune read attempt %d: T=%s\r\n", attempt, s_t); }
    if (T > -900.0f)
      break;      /* Валидное значение */
    osDelay(500); /* Ждём 500 мс и пробуем снова */
  }

  if (T < -900.0f) {
    { char s_t[16]; fmt_float(s_t, sizeof(s_t), T, 1);
      printf("[PID] AutoTune ERROR: slot=%d sensor not readable (T=%s)\r\n",
           slot, s_t); }
    PidConf[slot].tune_state = PID_TUNE_ERROR;
    return;
  }

  PidConf[slot].T_filtered = T;
  PidConf[slot].tmpcur = T;

  /* ── 5. Сброс всех runtime-полей автотюна ── */
  PidConf[slot].tune_progress = 0;
  PidConf[slot].tune_phase_b = 0;
  PidConf[slot].tune_iter = 0;
  PidConf[slot].tune_lo = 0.0f;
  PidConf[slot].tune_hi = 0.0f;
  PidConf[slot].tune_tau_sum = 0.0f;
  PidConf[slot].tune_tau_n = 0;
  PidConf[slot].tune_stab_start = HAL_GetTick();
  PidConf[slot].tune_stable_cnt = 0;
  PidConf[slot].tune_T_start = T;
  PidConf[slot].tune_T_end = T;
  PidConf[slot].tune_step_start_tick = HAL_GetTick();
  PidConf[slot].tune_step_pwm = (float)PidConf[slot].pwm_start;
  PidConf[slot].tune_step_phase = 0; /* фаза 0: ждём стабилизации до шага */

  /* Сброс PID-интегратора и выхода */
  PidConf[slot].integral = 0.0f;
  PidConf[slot].prev_error = 0.0f;
  PidConf[slot].pwm_out = 0;

  /* Предварительная заливка буфера сэмплов текущей T */
  for (int i = 0; i < 10; i++)
    PidConf[slot].tune_T_samples[i] = T;

  /* Устанавливаем начальный PWM = pwm_start */
  pid_set_pwm_f(slot, PidConf[slot].tune_step_pwm);

  PidConf[slot].tune_state = PID_TUNE_STEP;
  { char s_t[16];  fmt_float(s_t,  sizeof(s_t),  T, 1);
    char s_st[16]; fmt_float(s_st, sizeof(s_st), PidConf[slot].tune_sigma_thr, 2);
    char s_et[16]; fmt_float(s_et, sizeof(s_et), PidConf[slot].tune_err_thr, 2);
    char s_sd[16]; fmt_float(s_sd, sizeof(s_sd), PidConf[slot].tune_step_delta, 1);
    printf("[PID] AutoTune STARTED slot=%d T=%s pwm_start=%d "
         "sigma_thr=%s err_thr=%s stable_req=%d step_delta=%s%%\r\n",
         slot, s_t, PidConf[slot].pwm_start,
         s_st, s_et,
         PidConf[slot].tune_stable_req, s_sd); }
}

/* ──── pid_autotune_stop: остановка авто-тюна ──── */
void pid_autotune_stop(int slot) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return;

  PidConf[slot].tune_state = PID_TUNE_IDLE;
  PidConf[slot].tune_progress = 0;
  pid_set_pwm(slot, 0);
  printf("[PID] AutoTune STOPPED slot=%d\r\n", slot);
}

/* ──── pid_autotune_tick: главный автомат авто-тюна ──── */
/* Вызывается из StartPIDTask каждые Ts_ms, когда tune_state == STEP или BIAS */
void pid_autotune_tick(int slot) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return;

  uint32_t now = HAL_GetTick();

  /* 1. Чтение температуры */
  float T_raw = pid_read_temperature(slot);
  if (T_raw < -100.0f)
    return; /* датчик не валиден — пропускаем тик */

  /* ── SAFETY: аварийный останов при перегреве ── */
  if (T_raw >= PidConf[slot].temp_max) {
    pid_set_pwm(slot, 0);
    PidConf[slot].tune_state = PID_TUNE_ERROR;
    PidConf[slot].tune_progress = 0;
    { char s_t[16];  fmt_float(s_t,  sizeof(s_t),  T_raw, 2);
      char s_tm[16]; fmt_float(s_tm, sizeof(s_tm), PidConf[slot].temp_max, 2);
      printf("[PID] SAFETY TRIP slot=%d T=%s >= temp_max=%s\r\n",
           slot, s_t, s_tm); }
    return;
  }

  /* 2. IIR-фильтрация */
  PidConf[slot].T_filtered =
      IIR_ALPHA * PidConf[slot].T_filtered + (1.0f - IIR_ALPHA) * T_raw;
  float T = PidConf[slot].T_filtered;
  PidConf[slot].tmpcur = T_raw; /* для UI — реальная T */

  /* 2. Обновляем кольцевой буфер сэмплов */
  PidConf[slot].tune_T_samples[PidConf[slot].tune_sample_idx] = T;
  PidConf[slot].tune_sample_idx = (PidConf[slot].tune_sample_idx + 1) % 10;

  /* ═══════════════════════════════════════════════
   *  ШАГОВЫЙ ТЕСТ (PID_TUNE_STEP)
   * ═══════════════════════════════════════════════ */
  if (PidConf[slot].tune_state == PID_TUNE_STEP) {
    float sigma = tune_calc_sigma(slot);

    switch (PidConf[slot].tune_step_phase) {
    case 0: /* Фаза 0: ждём стабилизации на pwm_start */
      /* Прогресс: 0..5% */
      PidConf[slot].tune_progress = 0;

      if (sigma < PidConf[slot].tune_sigma_thr) {
        PidConf[slot].tune_stable_cnt++;
      } else {
        PidConf[slot].tune_stable_cnt = 0;
      }

      /* Таймаут: 5 минут макс на стабилизацию начальной точки */
      if (PidConf[slot].tune_stable_cnt >= PidConf[slot].tune_stable_req ||
          (now - PidConf[slot].tune_step_start_tick) > 300000U) {
        /* Запоминаем T_start */
        PidConf[slot].tune_T_start = T;
        PidConf[slot].tune_stable_cnt = 0;
        PidConf[slot].tune_step_start_tick = now;
        PidConf[slot].tune_tau_sum = 0.0f;
        PidConf[slot].tune_tau_n = 0;

        /* Подаём шаг: PWM = pwm_start + step_delta */
        PidConf[slot].tune_step_pwm =
            (float)PidConf[slot].pwm_start + PidConf[slot].tune_step_delta;
        if (PidConf[slot].tune_step_pwm > (float)PidConf[slot].pwm_max)
          PidConf[slot].tune_step_pwm = (float)PidConf[slot].pwm_max;
        pid_set_pwm_f(slot, PidConf[slot].tune_step_pwm);

        PidConf[slot].tune_step_phase = 1;
        { char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), PidConf[slot].tune_T_start, 2);
          char s_pw[16]; fmt_float(s_pw, sizeof(s_pw), PidConf[slot].tune_step_pwm, 1);
          printf("[PID] Step test: phase 0->1, T_start=%s, PWM->%s%%\r\n",
               s_ts, s_pw); }
      }
      break;

    case 1: /* Фаза 1: шаг подан, ждём стабилизации */
    {
      /* Прогресс: 5..20% — по времени */
      float tau_est = PidConf[slot].tau > 1.0f ? PidConf[slot].tau : 60.0f;
      uint32_t elapsed = now - PidConf[slot].tune_step_start_tick;
      float time_pct = (float)elapsed / (10.0f * tau_est * 1000.0f);
      if (time_pct > 1.0f)
        time_pct = 1.0f;
      PidConf[slot].tune_progress = (uint8_t)(5.0f + time_pct * 15.0f);

      /* Накопление интеграла для расчёта tau (Метод площадей / Area Method) */
      PidConf[slot].tune_tau_sum += T;
      PidConf[slot].tune_tau_n++;

      /* Адаптивная стабилизация: минимум 2*tau_est, σ < порог, 60с подряд */
      if (elapsed < (uint32_t)(2.0f * tau_est * 1000.0f))
        break;

      if (sigma < PidConf[slot].tune_sigma_thr) {
        PidConf[slot].tune_stable_cnt++;
      } else {
        PidConf[slot].tune_stable_cnt = 0;
      }

      /* Таймаут 10*tau */
      bool timed_out = (elapsed > (uint32_t)(10.0f * tau_est * 1000.0f));

      if (PidConf[slot].tune_stable_cnt >= PidConf[slot].tune_stable_req || timed_out) {
        PidConf[slot].tune_T_end = T;

        /* Вычисляем K_gain и tau */
        float dT = PidConf[slot].tune_T_end - PidConf[slot].tune_T_start;
        float dPWM = PidConf[slot].tune_step_pwm - (float)PidConf[slot].pwm_start;

        if (fabsf(dPWM) < 1.0f)
          dPWM = 1.0f; /* защита от деления на 0 */
        PidConf[slot].K_gain = dT / dPWM;

        /* tau = расчёт методом площадей (Area Method) */
        /* Формула: tau = интеграл(T_end - T(t)) dt / (T_end - T_start) */
        if (PidConf[slot].tune_tau_n > 0) {
            float dt_sec = (float)elapsed / 1000.0f / (float)PidConf[slot].tune_tau_n;
            float area = 0.0f;
            /* Так как мы накопили сумму T: область = Сумма(T_end - T) * dt */
            area = (PidConf[slot].tune_T_end * PidConf[slot].tune_tau_n - PidConf[slot].tune_tau_sum) * dt_sec;
            if (fabsf(dT) > 0.1f) {
                PidConf[slot].tau = area / dT;
            } else {
                PidConf[slot].tau = 5.0f; /* Fallback если нет дельты */
            }
        } else {
            PidConf[slot].tau = 5.0f;
        }

        /* Ограничиваем tau разумными пределами */
        if (PidConf[slot].tau < 1.0f)
          PidConf[slot].tau = 1.0f;
        if (PidConf[slot].tau > 500.0f)
            PidConf[slot].tau = 500.0f;

        /* Валидация */
        if (fabsf(PidConf[slot].K_gain) < 0.001f || PidConf[slot].tau < 1.0f) {
          { char s_k[16]; fmt_float(s_k, sizeof(s_k), PidConf[slot].K_gain, 4);
            char s_tau[16]; fmt_float(s_tau, sizeof(s_tau), PidConf[slot].tau, 1);
            printf("[PID] Step test FAILED: K=%s tau=%s\r\n", s_k, s_tau); }
          PidConf[slot].tune_state = PID_TUNE_ERROR;
          PidConf[slot].tune_progress = 0;
          pid_set_pwm(slot, 0);
          return;
        }

        { char s_k[16];  fmt_float(s_k,  sizeof(s_k),  PidConf[slot].K_gain, 4);
          char s_tau[16]; fmt_float(s_tau, sizeof(s_tau), PidConf[slot].tau, 1);
          char s_ts[16];  fmt_float(s_ts,  sizeof(s_ts),  PidConf[slot].tune_T_start, 2);
          char s_te[16];  fmt_float(s_te,  sizeof(s_te),  PidConf[slot].tune_T_end, 2);
          printf(
            "[PID] Step test DONE: K=%s tau=%s T_start=%s T_end=%s\r\n",
            s_k, s_tau, s_ts, s_te); }

        /* Переход к бинарному поиску Bias */
        PidConf[slot].tune_state = PID_TUNE_BIAS;
        PidConf[slot].tune_phase_b = 0; /* фаза A */
        PidConf[slot].tune_iter = 0;
        PidConf[slot].tune_lo = 0.0f;
        PidConf[slot].tune_hi = (float)PidConf[slot].pwm_max;
        PidConf[slot].tune_stable_cnt = 0;
        PidConf[slot].tune_stab_start = now;
        PidConf[slot].tune_progress = 20;

        /* Устанавливаем первый mid */
        float mid = (PidConf[slot].tune_lo + PidConf[slot].tune_hi) / 2.0f;
        pid_set_pwm_f(slot, mid);
      }
      break;
    }
    default:
      PidConf[slot].tune_step_phase = 0;
      break;
    }
    return;
  }

  /* ═══════════════════════════════════════════════
   *  БИНАРНЫЙ ПОИСК BIAS (PID_TUNE_BIAS)
   * ═══════════════════════════════════════════════ */
  if (PidConf[slot].tune_state == PID_TUNE_BIAS) {
    float Tset = PidConf[slot].tmpset;
    float sigma = tune_calc_sigma(slot);
    float err = fabsf(T - Tset);

    /* Адаптивная стабилизация: минимум 2*tau */
    if ((now - PidConf[slot].tune_stab_start) <
        (uint32_t)(2.0f * PidConf[slot].tau * 1000.0f)) {
      return;
    }

    /* Счётчик стабильности */
    if (err < PidConf[slot].tune_err_thr && sigma < PidConf[slot].tune_sigma_thr) {
      PidConf[slot].tune_stable_cnt++;
    } else {
      PidConf[slot].tune_stable_cnt = 0;
    }

    /* Ждём 60 сек устойчивости */
    if (PidConf[slot].tune_stable_cnt < PidConf[slot].tune_stable_req) {
      /* Таймаут: 10*tau на одну итерацию */
      uint32_t iter_timeout = (uint32_t)(10.0f * PidConf[slot].tau * 1000.0f);
      if (iter_timeout < 120000U)
        iter_timeout = 120000U; /* минимум 2 мин */
      if ((now - PidConf[slot].tune_stab_start) < iter_timeout) {
        return; /* ещё ждём */
      }
      /* Таймаут — принимаем решение по текущей T */
      printf("[PID] Bias iter timeout, forcing decision\r\n");
    }
    PidConf[slot].tune_stable_cnt = 0;

    /* --- ДОСРОЧНЫЙ ВЫХОД ПО ТОЧНОСТИ --- */
    if (err < PidConf[slot].tune_err_thr && sigma < PidConf[slot].tune_sigma_thr &&
        (PidConf[slot].tune_hi - PidConf[slot].tune_lo) < 0.01f) {
      PidConf[slot].bias =
          (PidConf[slot].tune_lo + PidConf[slot].tune_hi) / 2.0f;
      { char s_b[16]; fmt_float(s_b, sizeof(s_b), PidConf[slot].bias, 3);
        printf("[PID] Bias CONVERGED early: bias=%s%%\r\n", s_b); }
      goto tune_done;
    }

    /* --- БИНАРНЫЙ ШАГ --- */
    {
      float mid = (PidConf[slot].tune_lo + PidConf[slot].tune_hi) / 2.0f;
      pid_set_pwm_f(slot, mid);

      if (T > Tset) {
        PidConf[slot].tune_hi = mid;
      } else {
        PidConf[slot].tune_lo = mid;
      }

      { char s_lo[16]; fmt_float(s_lo, sizeof(s_lo), PidConf[slot].tune_lo, 3);
        char s_hi[16]; fmt_float(s_hi, sizeof(s_hi), PidConf[slot].tune_hi, 3);
        char s_mid[16]; fmt_float(s_mid, sizeof(s_mid), mid, 3);
        char s_t[16];  fmt_float(s_t,  sizeof(s_t),  T, 2);
        char s_ts[16]; fmt_float(s_ts, sizeof(s_ts), Tset, 1);
        printf("[PID] Bias iter=%d phase=%c lo=%s hi=%s mid=%s T=%s "
             "Tset=%s\r\n",
             PidConf[slot].tune_iter, PidConf[slot].tune_phase_b ? 'B' : 'A',
             s_lo, s_hi, s_mid, s_t, s_ts); }
    }

    PidConf[slot].tune_iter++;
    PidConf[slot].tune_stab_start = now;

    /* --- РАСЧЁТ ПРОГРЕССА --- */
    if (!PidConf[slot].tune_phase_b) {
      /* Фаза A: 20..70% */
      float pct = (float)PidConf[slot].tune_iter / 12.0f;
      if (pct > 1.0f)
        pct = 1.0f;
      PidConf[slot].tune_progress = (uint8_t)(20.0f + pct * 50.0f);
    } else {
      /* Фаза B: 70..95% */
      float pct = (float)PidConf[slot].tune_iter / 10.0f;
      if (pct > 1.0f)
        pct = 1.0f;
      PidConf[slot].tune_progress = (uint8_t)(70.0f + pct * 25.0f);
    }

    /* --- ПЕРЕХОД МЕЖДУ ФАЗАМИ --- */
    int max_iter = PidConf[slot].tune_phase_b ? 10 : 12;
    if (PidConf[slot].tune_iter >= max_iter) {
      if (!PidConf[slot].tune_phase_b) {
        /* Фаза A → фаза B */
        float bias_rough =
            (PidConf[slot].tune_lo + PidConf[slot].tune_hi) / 2.0f;
        PidConf[slot].tune_lo = bias_rough - 1.0f;
        PidConf[slot].tune_hi = bias_rough + 1.0f;
        if (PidConf[slot].tune_lo < 0.0f)
          PidConf[slot].tune_lo = 0.0f;
        if (PidConf[slot].tune_hi > 100.0f)
          PidConf[slot].tune_hi = 100.0f;
        PidConf[slot].tune_iter = 0;
        PidConf[slot].tune_phase_b = 1;
        { char s_br[16]; fmt_float(s_br, sizeof(s_br), bias_rough, 3);
          char s_lo[16]; fmt_float(s_lo, sizeof(s_lo), PidConf[slot].tune_lo, 3);
          char s_hi[16]; fmt_float(s_hi, sizeof(s_hi), PidConf[slot].tune_hi, 3);
          printf("[PID] Bias phase A->B: rough=%s range=[%s,%s]\r\n",
               s_br, s_lo, s_hi); }
      } else {
        /* Фаза B завершена */
        PidConf[slot].bias =
            (PidConf[slot].tune_lo + PidConf[slot].tune_hi) / 2.0f;
        { char s_b[16]; fmt_float(s_b, sizeof(s_b), PidConf[slot].bias, 3);
          printf("[PID] Bias phase B DONE: bias=%s%%\r\n", s_b); }
        goto tune_done;
      }
    }
    return;

  tune_done:
    /* IMC расчёт коэффициентов */
    pid_compute_imc(slot);
    PidConf[slot].tune_state = PID_TUNE_DONE;
    PidConf[slot].tune_progress = 100;

    /* Применяем bias на PWM */
    pid_set_pwm_f(slot, PidConf[slot].bias);

    { char s_kp[16]; fmt_float(s_kp, sizeof(s_kp), PidConf[slot].Kp, 4);
      char s_ki[16]; fmt_float(s_ki, sizeof(s_ki), PidConf[slot].Ki, 4);
      char s_kd[16]; fmt_float(s_kd, sizeof(s_kd), PidConf[slot].Kd, 4);
      char s_b[16];  fmt_float(s_b,  sizeof(s_b),  PidConf[slot].bias, 2);
      printf("[PID] AutoTune COMPLETE slot=%d Kp=%s Ki=%s Kd=%s "
           "bias=%s%%\r\n",
           slot, s_kp, s_ki, s_kd, s_b); }

    /* Сохранение результатов на USB */
    uint8_t num = 6;
    xQueueSend(usbQueueHandle, &num, 0);
    return;
  }
}

/* ──── pid_compute_imc: расчёт коэффициентов по IMC-методу ──── */
void pid_compute_imc(int slot) {
  if (slot < 0 || slot >= PID_MAX_SLOTS)
    return;

  float tau = PidConf[slot].tau;
  float K = PidConf[slot].K_gain;
  float theta = tau * 0.1f; /* задержка транспортирования ~10% τ */

  /* lambda = lambda_factor * tau (из пресета, 0.2..1.0) */
  float lf = PidConf[slot].lambda_factor;
  if (lf < 0.1f || lf > 2.0f)
    lf = 0.5f; /* fallback */
  float lambda = lf * tau;

  /* Защита от деления на 0 */
  if (fabsf(K) < 0.0001f)
    K = 0.0001f;
  float denom = 2.0f * K * (lambda + theta);
  if (fabsf(denom) < 0.0001f)
    denom = 0.0001f;

  PidConf[slot].Kp = (2.0f * tau + theta) / denom;
  PidConf[slot].Ki = PidConf[slot].Kp / (tau + theta / 2.0f);
  PidConf[slot].Kd = PidConf[slot].Kp * tau * theta / (2.0f * tau + theta);

  { char s_tau[16]; fmt_float(s_tau, sizeof(s_tau), tau, 1);
    char s_k[16];   fmt_float(s_k,   sizeof(s_k),   K, 4);
    char s_lam[16]; fmt_float(s_lam, sizeof(s_lam), lambda, 1);
    char s_kp[16];  fmt_float(s_kp,  sizeof(s_kp),  PidConf[slot].Kp, 4);
    char s_ki[16];  fmt_float(s_ki,  sizeof(s_ki),  PidConf[slot].Ki, 6);
    char s_kd[16];  fmt_float(s_kd,  sizeof(s_kd),  PidConf[slot].Kd, 4);
    printf(
      "[PID] IMC: tau=%s K=%s lambda=%s => Kp=%s Ki=%s Kd=%s\r\n",
      s_tau, s_k, s_lam, s_kp, s_ki, s_kd); }
}

/* ──── handle_pid_tune_set: HTTP POST /api/pid/tune ──── */
/* Body: { "id": N, "action": "start"|"stop" } */
void handle_pid_tune_set(struct mg_connection *c, struct mg_http_message *hm) {
  char buf[256];
  if (hm->body.len >= sizeof(buf)) {
    mg_http_reply(c, 413, PID_POST_HDR,
                  "{\"error\":\"payload too large\"}");
    return;
  }
  memcpy(buf, hm->body.buf, hm->body.len);
  buf[hm->body.len] = '\0';

  struct mg_str body = mg_str_n(buf, strlen(buf));

  long id_val = mg_json_get_long(body, "$.id", -1);
  if (id_val < 0) {
    mg_http_reply(c, 400, PID_POST_HDR,
                  "{\"error\":\"missing id\"}");
    return;
  }

  int id = (int)id_val - 1;
  if (id < 0 || id >= PID_MAX_SLOTS) {
    mg_http_reply(c, 400, PID_POST_HDR,
                  "{\"error\":\"invalid id\"}");
    return;
  }

  const char *action = "start";
  char *action_str = mg_json_get_str(body, "$.action");
  if (action_str) {
    action = action_str;
  }

  if (strcmp(action, "stop") == 0) {
    pid_autotune_stop(id);
  } else {
    pid_autotune_start(id);
  }

  if (action_str) mg_free(action_str);

  if (my_DgnTaskHandle)
    xTaskNotifyGive(my_DgnTaskHandle);
  mg_http_reply(c, 200, PID_POST_HDR,
                "{\"status\":\"ok\"}");
}
/****************** End Zerg section **************************/

void calc_display_id(int parent_id, int zbee_slot, int trigger_index,
                     char *out, size_t out_size) {
    if (trigger_index < 0 || zbee_slot < 0) {
        snprintf(out, out_size, "%d", parent_id);
        return;
    }

    int prev_count = 0;
    for (int j = 0; j < NUMZBEE; j++) {
        if (j == trigger_index) break;
        if (ZigbeeConf[j].zbee_role == ZBEE_ROLE_TRIGGER &&
            ZigbeeConf[j].zbee_ieee[0] != '\0') {
            prev_count++;
        }
    }

    if (prev_count > 0) {
        snprintf(out, out_size, "%d.%d", parent_id, prev_count);
    } else {
        snprintf(out, out_size, "%d", parent_id);
    }
}

void calc_zigbee_display_id(int index, char *out, size_t out_size) {
    if (index < 0 || index >= NUMZBEE || ZigbeeConf[index].zbee_ieee[0] == '\0') {
        snprintf(out, out_size, "%d", ZbeeIdFromIdx((index >= 0 && index < NUMZBEE) ? index : 0));
        return;
    }

    /* 1. Если есть старый родитель с ep == 0, используем его для обратной совместимости */
    int parent_idx = -1;
    if (ZigbeeConf[index].ep > 0) {
        for (int p = 0; p < NUMZBEE; p++) {
            if (p == index) continue;
            if (ZigbeeConf[p].zbee_ieee[0] != '\0' &&
                strcasecmp(ZigbeeConf[p].zbee_ieee, ZigbeeConf[index].zbee_ieee) == 0 &&
                ZigbeeConf[p].ep == 0) {
                parent_idx = p;
                break;
            }
        }
    }

    if (parent_idx >= 0) {
        int sub_idx = 0;
        for (int s = 0; s < NUMZBEE; s++) {
            if (s == index) break;
            if (ZigbeeConf[s].zbee_ieee[0] != '\0' &&
                strcasecmp(ZigbeeConf[s].zbee_ieee, ZigbeeConf[index].zbee_ieee) == 0 &&
                ZigbeeConf[s].ep > 0) {
                sub_idx++;
            }
        }
        snprintf(out, out_size, "%d.%d", ZbeeIdFromIdx(parent_idx), sub_idx + 1);
        return;
    }

    /* 2. Иначе находим самый первый слот для данного IEEE (головной слот без паразитного ep=0) */
    int head_idx = -1;
    for (int p = 0; p < NUMZBEE; p++) {
        if (ZigbeeConf[p].zbee_ieee[0] != '\0' &&
            strcasecmp(ZigbeeConf[p].zbee_ieee, ZigbeeConf[index].zbee_ieee) == 0) {
            head_idx = p;
            break;
        }
    }

    if (head_idx >= 0 && head_idx != index) {
        int sub_idx = 1;
        for (int s = head_idx + 1; s < index; s++) {
            if (ZigbeeConf[s].zbee_ieee[0] != '\0' &&
                strcasecmp(ZigbeeConf[s].zbee_ieee, ZigbeeConf[index].zbee_ieee) == 0) {
                sub_idx++;
            }
        }
        snprintf(out, out_size, "%d.%d", ZbeeIdFromIdx(head_idx), sub_idx + 1);
    } else {
        snprintf(out, out_size, "%d", ZbeeIdFromIdx(index));
    }
}

/* Тип слота для /api/zigbee/get. Логика определения типа не менялась: вынесена из
   handle_zigbee_get, чтобы одна и та же функция работала и для фильтра ?type=,
   и для записи в ответе. icon_out может быть NULL. */
static const char *zbee_slot_type(int i, const char **icon_out) {
  const char *type = "unknown";
  const char *icon = "?";
  if (ZigbeeConf[i].zbee_ieee[0] != '\0') {
    if (zbee_probe_active_for(ZigbeeConf[i].zbee_ieee, ZigbeeConf[i].zbee_endpoint)) {
      type = "detecting"; icon = "*";
    } else if (zbee_is_pir(&ZigbeeConf[i])) {
      type = "pir"; icon = "P";
    } else if (ZigbeeConf[i].device_type_override == 1) {
      type = "socket"; icon = "!";
    } else if (ZigbeeConf[i].device_type_override == 2) {
      type = "dimmer"; icon = "%";
    } else if (ZigbeeConf[i].device_type_override == 3) {
      type = "dimmer"; icon = "%";
    } else if (ZigbeeConf[i].device_type_override == 4) {
      type = "color_lamp"; icon = "#";
    } else if (ZigbeeConf[i].cluster_flags & ZBEE_CL_COLOR) {
      type = "color_lamp"; icon = "#";
    } else if (ZigbeeConf[i].cluster_flags & ZBEE_CL_DIMMER) {
      type = "dimmer"; icon = "%";
    } else if (ZigbeeConf[i].cluster_flags & ZBEE_CL_ONOFF) {
      type = "socket"; icon = "!";
    } else if (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SENSOR) {
      /* Сенсор без override: температура/влажность и т.п. */
      type = "sensor"; icon = "S";
    }
  }
  if (icon_out) *icon_out = icon;
  return type;
}

/* true, если type входит в список filter через запятую ("dimmer,color_lamp") */
static bool zbee_type_match(const char *filter, const char *type) {
  size_t tl = strlen(type);
  const char *p = filter;
  while (*p) {
    const char *e = strchr(p, ',');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    if (n == tl && strncmp(p, type, tl) == 0) return true;
    if (!e) break;
    p = e + 1;
  }
  return false;
}

/* /api/zigbee/get?offset=0&limit=12&type=dimmer,color_lamp
   offset - порядковый номер среди подходящих записей (пустые слоты и записи, не прошедшие
            фильтр type, не считаются);
   limit  - максимум записей в одном ответе;
   type   - необязательный список типов через запятую (NULL или пустая строка - все).
   Размер одного ответа дополнительно ограничен по байтам (ZBEE_GET_BUDGET): ответ целиком
   укладывается в два блока MG_IO_SIZE (4096 байт), пик кучи при сборке около 6 КБ.
   В конце ответа поле "next": offset для продолжения или -1, если всё отдано. Клиент
   обязан идти по "next", иначе записи за границей страницы потеряются. */
#define ZBEE_GET_BUDGET  3400

void handle_zigbee_get(struct mg_connection *c, long offset_req, long limit_req,
                       const char *type_filter) {
  if (offset_req < 0) offset_req = 0;
  if (limit_req <= 0) limit_req = 30;

  const bool filtered = (type_filter != NULL && type_filter[0] != '\0');

  /* Считаем total (только записи с реальным IEEE-адресом и подходящие под фильтр) */
  long total = 0;
  for (int i = 0; i < NUMZBEE; i++) {
    if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;
    if (filtered && !zbee_type_match(type_filter, zbee_slot_type(i, NULL))) continue;
    total++;
  }

  mg_printf(c,
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/json\r\n"
    "Transfer-Encoding: chunked\r\n"
    "Cache-Control: no-cache\r\n"
    "ETag: \"%lu\"\r\n"
    "\r\n",
    (unsigned long)g_ver_zigbee);

  /* Считаем количество активных зондов */
  int probe_count = 0;
  for (int p = 0; p < ZBEE_PROBE_POOL_SIZE; p++) {
    if (s_zbee_probe_pool[p].pending) probe_count++;
  }

  mg_http_printf_chunk(c,
    "{\"lang\":\"%s\",\"ver\":%lu,\"total\":%ld,\"offset\":%ld,\"limit\":%ld,"
    "\"probe_pending\":%d,\"zigbee\":[",
    SetSettings.lang, (unsigned long)g_ver_zigbee,
    total, offset_req, limit_req, probe_count);

  long seen = 0;      /* подходящих записей пройдено (пропущено + выдано) */
  long emitted = 0;   /* выдано в этом ответе */
  long next = -1;
  int first = 1;
  static char clbuf[32];
  const size_t body_start = c->send.len;  /* бюджет считается от начала записей */

  for (int i = 0; i < NUMZBEE; i++) {
    if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;

    const char *icon = "?";
    const char *type = zbee_slot_type(i, &icon);
    if (filtered && !zbee_type_match(type_filter, type)) continue;
    if (seen < offset_req) { seen++; continue; }

/* Остановка по числу записей или по размеру ответа. Хотя бы одна запись
   выдаётся всегда, иначе клиент не продвинулся бы по "next". */
    if (emitted >= limit_req ||
        (emitted > 0 && (c->send.len - body_start) >= ZBEE_GET_BUDGET)) {
      next = seen;
      break;
    }

    clusters_flags_to_json(ZigbeeConf[i].cluster_flags, clbuf, sizeof(clbuf));

    char display_id[24];
    calc_zigbee_display_id(i, display_id, sizeof(display_id));

    /* Имя задаёт пользователь: кавычка или обратный слэш в нём ломали бы весь JSON.
       29 символов * 6 байт (\u00XX) + 1 = 175 байт, буфер с запасом. */
    char esc_label[184];
    json_escape_str(esc_label, ZigbeeConf[i].zbee_label, sizeof(esc_label));

    mg_http_printf_chunk(c,
      "%s{\"id\":%d,\"display_id\":\"%s\",\"ieee\":\"%s\",\"ep\":%d,\"clusters\":%s,"
      "\"type\":\"%s\",\"icon\":\"%s\","
      "\"onoff\":%d,\"brightness\":%d,\"color_hex\":\"%06X\",\"info\":\"%s\","
      "\"role\":%d,\"ep_onoff\":%d,\"ep_brightness\":%d,\"ep_color\":%d,\"override\":%d}",
      (first ? "" : ","),
      ZbeeIdFromIdx(i), display_id, ZigbeeConf[i].zbee_ieee, ZigbeeConf[i].zbee_endpoint,
      clbuf, type, icon,
      ZigbeeConf[i].onoff, ZigbeeConf[i].dvalue,
      ZigbeeConf[i].color_hex & 0xFFFFFF,
      esc_label,
      ZigbeeConf[i].zbee_role,
      ZigbeeConf[i].ep_onoff,
      ZigbeeConf[i].ep_brightness,
      ZigbeeConf[i].ep_color,
      ZigbeeConf[i].device_type_override);
    first = 0;
    seen++;
    emitted++;
  }

  mg_http_printf_chunk(c, "],\"next\":%ld}", next);
  mg_http_write_chunk(c, "", 0);
}

void handle_zigbee_set(struct mg_connection *c, struct mg_http_message *hm) {
  char body[512];
  snprintf(body, sizeof(body), "%.*s", (int)hm->body.len, hm->body.buf);
  struct mg_str json = mg_str(body);

  int id = (int)mg_json_get_long(json, "$.id", -1);
  if (IsZigbeePin(id)) id = ZbeeIdx(id);
  if (id >= 0 && id < NUMZBEE) {
    bool config_changed = false;  /* Только для полей, требующих записи на флешку */

    char *ieee = mg_json_get_str(json, "$.ieee");
    if (ieee) {
      if (zbee_is_valid_ieee(ieee)) {
        bool ieee_changed = (strcmp(ZigbeeConf[id].zbee_ieee, ieee) != 0);
        if (ieee_changed) config_changed = true;
        strncpy(ZigbeeConf[id].zbee_ieee, ieee, sizeof(ZigbeeConf[id].zbee_ieee) - 1);
        ZigbeeConf[id].zbee_ieee[sizeof(ZigbeeConf[id].zbee_ieee) - 1] = '\0';
        /* Нормализуем: padding + lowercase — иначе слот не совпадёт
         * с lowercase-IEEE из MQTT-топиков */
        zbee_validate_ieee(ZigbeeConf[id].zbee_ieee);
        for (int k = 0; k < 16; k++) {
          if (ZigbeeConf[id].zbee_ieee[k] >= 'A' && ZigbeeConf[id].zbee_ieee[k] <= 'F')
            ZigbeeConf[id].zbee_ieee[k] += 32;
        }

        if (ieee_changed && ZigbeeConf[id].zbee_ieee[0] != '\0') {
            /* Новый/изменённый IEEE — сбрасываем флаги и запускаем зонд */
            ZigbeeConf[id].cluster_flags = 0;
            if (z2m_enabled()) {
                ZigbeeConf[id].info[0] = '\0';
                z2m_request_resub();
            }
            SendZigbeeReadProbeAllEndpoints(ZigbeeConf[id].zbee_ieee);
        }
      }
      mg_free(ieee);
    }

    uint8_t new_ep = (uint8_t)mg_json_get_long(json, "$.ep", ZigbeeConf[id].zbee_endpoint);
    if (new_ep != ZigbeeConf[id].zbee_endpoint) config_changed = true;
    ZigbeeConf[id].zbee_endpoint = new_ep;
    ZigbeeConf[id].zbee_attribute = (uint16_t)mg_json_get_long(json, "$.attr", ZigbeeConf[id].zbee_attribute);

    uint8_t new_onoff = (uint8_t)mg_json_get_long(json, "$.onoff", ZigbeeConf[id].onoff);
    if (new_onoff != ZigbeeConf[id].onoff) config_changed = true;
    ZigbeeConf[id].onoff = new_onoff;

    char *clusters_str = mg_json_get_str(json, "$.clusters");
    if (clusters_str) {
      uint8_t new_flags = clusters_json_to_flags(clusters_str);
      if (new_flags != ZigbeeConf[id].cluster_flags) config_changed = true;
      ZigbeeConf[id].cluster_flags = new_flags;
      mg_free(clusters_str);
    }

    int new_override = (int)mg_json_get_long(json, "$.override", -1);
    if (new_override >= 0) {
        if (ZigbeeConf[id].device_type_override != (uint8_t)new_override) {
            config_changed = true;
            /* Появление/исчезновение PIR-строки на странице Security */
            if (new_override == 7 || ZigbeeConf[id].device_type_override == 7)
                mark_slice_dirty(&g_ver_security);
            ZigbeeConf[id].device_type_override = (uint8_t)new_override;
        }
    }

    /* Яркость и цвет — только MQTT-команда, БЕЗ записи на флешку */
    int new_brightness = (int)mg_json_get_long(json, "$.brightness", -1);
    int new_color_hex = (int)mg_json_get_long(json, "$.color_hex", -1);

    bool has_dimmer = (ZigbeeConf[id].cluster_flags & ZBEE_CL_DIMMER) ||
                      ZigbeeConf[id].device_type_override == 2 ||
                      ZigbeeConf[id].device_type_override == 3 ||
                      ZigbeeConf[id].device_type_override == 4;
    bool has_color = (ZigbeeConf[id].cluster_flags & ZBEE_CL_COLOR) ||
                     ZigbeeConf[id].device_type_override == 4;

    if (new_brightness >= 0 && ZigbeeConf[id].zbee_ieee[0] != '\0' && ZigbeeConf[id].onoff) {
      ZigbeeConf[id].dvalue = new_brightness;
      if (has_dimmer && zbee_slot_dp(&ZigbeeConf[id], ZBEE_CL_DIMMER) > 0) {
        char valbuf[12];
        snprintf(valbuf, sizeof(valbuf), "%d", new_brightness);
        SendZigbeeEPCommand(ZigbeeConf[id].zbee_ieee, ZigbeeConf[id].zbee_endpoint,
                              zbee_slot_dp(&ZigbeeConf[id], ZBEE_CL_DIMMER), valbuf);
      } else if (has_dimmer) {
        char valbuf[12];
        snprintf(valbuf, sizeof(valbuf), "%d", new_brightness);
        SendZigbeeCommand(ZigbeeConf[id].zbee_ieee, ZigbeeConf[id].zbee_endpoint,
                          8, 0x0004, valbuf); // 0x0004 Move to Level
      }
    }

    if (new_color_hex >= 0 && ZigbeeConf[id].zbee_ieee[0] != '\0' && ZigbeeConf[id].onoff) {
      ZigbeeConf[id].color_hex = (uint32_t)new_color_hex;
      if (has_color && zbee_slot_dp(&ZigbeeConf[id], ZBEE_CL_COLOR) > 0) {
        char valbuf[12];
        snprintf(valbuf, sizeof(valbuf), "%d", new_color_hex);
        SendZigbeeEPCommand(ZigbeeConf[id].zbee_ieee, ZigbeeConf[id].zbee_endpoint,
                              zbee_slot_dp(&ZigbeeConf[id], ZBEE_CL_COLOR), valbuf);
      } else if (has_color) {
        char valbuf[12];
        snprintf(valbuf, sizeof(valbuf), "#%06X", new_color_hex); // zHub format
        SendZigbeeCommand(ZigbeeConf[id].zbee_ieee, ZigbeeConf[id].zbee_endpoint,
                          768, 0x0007, valbuf); // 0x0007 Move to Color
      }
    }

    /* Label — требует записи на флешку */
    char *info = json_get_str_allow_empty(json, "$.info");
    if (info) {
      if (strcmp(ZigbeeConf[id].zbee_label, info) != 0) config_changed = true;
      strncpy(ZigbeeConf[id].zbee_label, info, sizeof(ZigbeeConf[id].zbee_label) - 1);
      ZigbeeConf[id].zbee_label[sizeof(ZigbeeConf[id].zbee_label) - 1] = '\0';
      mg_free(info);
    }

    LOG_Z2M("zbee: SET id=%d ieee='%s' ep=%d flags=0x%02X onoff=%d save=%d\r\n",
           id, ZigbeeConf[id].zbee_ieee, ZigbeeConf[id].zbee_endpoint,
           ZigbeeConf[id].cluster_flags, ZigbeeConf[id].onoff, config_changed);

    mark_slice_dirty(&g_ver_zigbee);
    mark_slice_dirty(&g_ver_select);

    /* Запись на флешку ТОЛЬКО при изменениях конфига, а не transient state */
    if (config_changed) {
      extern osMessageQueueId_t usbQueueHandle;
      uint32_t usbnum = 7;
      if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);
    }
    
    mg_http_reply(c, 200, "Content-Type: application/json\r\n", "{\"status\":true}");
  } else {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n", "{\"status\":false,\"message\":\"Invalid ID\"}");
  }
}

/* Master enable/disable zigbee-устройства — только onoff, без MQTT-команды */
void handle_zigbee_enable(struct mg_connection *c, struct mg_http_message *hm) {
  char body[256];
  snprintf(body, sizeof(body), "%.*s", (int)hm->body.len, hm->body.buf);
  struct mg_str json = mg_str(body);

  int id = (int)mg_json_get_long(json, "$.id", -1);
  if (IsZigbeePin(id)) id = ZbeeIdx(id);
  int onoff = (int)mg_json_get_long(json, "$.onoff", -1);

  if (id < 0 || id >= NUMZBEE || onoff < 0 || onoff > 1) {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"status\":false,\"message\":\"Invalid id or onoff\"}");
    return;
  }

  ZigbeeConf[id].onoff = (uint8_t)onoff;

  extern osMessageQueueId_t usbQueueHandle;
  uint32_t usbnum = 7;
  if (usbQueueHandle) xQueueSend(usbQueueHandle, &usbnum, 0);

  LOG_Z2M("zbee: ENABLE id=%d onoff=%d\r\n", id, onoff);
  mg_http_reply(c, 200, "Content-Type: application/json\r\n", "{\"status\":true}");
}

/* Физическое управление zigbee-устройством — MQTT-команда, без onoff */
void handle_zigbee_command(struct mg_connection *c, struct mg_http_message *hm) {
  char body[256];
  snprintf(body, sizeof(body), "%.*s", (int)hm->body.len, hm->body.buf);
  struct mg_str json = mg_str(body);

  int id = (int)mg_json_get_long(json, "$.id", -1);
  int onoff_cmd = (int)mg_json_get_long(json, "$.onoff", -1);
  char *trigger_str = mg_json_get_str(json, "$.trigger");

  /* id приходит логическим 90..289 */
  int zbee_idx = -1;
  if (IsZigbeePin(id)) {
    int slot_candidate = ZbeeIdx(id);
    if (slot_candidate >= 0 && slot_candidate < NUMZBEE &&
        ZigbeeConf[slot_candidate].zbee_ieee[0] != '\0') {
      zbee_idx = slot_candidate;
    }
  }

  if (zbee_idx < 0 || zbee_idx >= NUMZBEE) {
    mg_free(trigger_str);
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"status\":false,\"message\":\"Invalid id\"}");
    return;
  }

  /* Отправляем MQTT-команду только если мастер-включён */
  if (ZigbeeConf[zbee_idx].zbee_ieee[0] != '\0' && ZigbeeConf[zbee_idx].onoff) {
    LOG_Z2M("zbee: CMD s=%d role=%d ep=%d en=%d fl=%04X on=%d tr='%s'\r\n",
            zbee_idx, ZigbeeConf[zbee_idx].zbee_role,
            ZigbeeConf[zbee_idx].ep_onoff, ZigbeeConf[zbee_idx].onoff,
            (unsigned)ZigbeeConf[zbee_idx].cluster_flags, onoff_cmd,
            trigger_str ? trigger_str : "-");
    if (trigger_str && trigger_str[0]) {
      /* Триггер: отправляем payload на trigger topic */
      extern struct mg_connection * volatile s_conn;
      if (s_conn && !s_conn->is_closing) {
        char topic[128];
        snprintf(topic, sizeof(topic), "%s/trigger/%s",
                 get_rxzbtop(), ZigbeeConf[zbee_idx].zbee_ieee);
        struct mg_str pubt = mg_str(topic);
        struct mg_str data = mg_str(trigger_str);
        struct mg_mqtt_opts pub_opts;
        memset(&pub_opts, 0, sizeof(pub_opts));
        pub_opts.topic = pubt;
        pub_opts.message = data;
        pub_opts.qos = 0;
        pub_opts.retain = false;
        mg_mqtt_pub(s_conn, &pub_opts);
        LOG_Z2M("zbee: TRIGGER cmd %s -> %s\r\n", trigger_str, topic);
      }
    } else if (ZigbeeConf[zbee_idx].zbee_role == ZBEE_ROLE_SWITCH) {
      /* Слот-выключатель не исполнитель: каскад на привязанные выходы.
       * Та же семантика, что и в cmd_zigbee_exec для role==SWITCH. */
      ZigbeeConf[zbee_idx].state = (uint8_t)(onoff_cmd ? 1 : 0);
      processPins(id, ZigbeeConf[zbee_idx].state);
      LOG_Z2M("zbee: CMD s=%d SWITCH cascade=%d\r\n",
              zbee_idx, ZigbeeConf[zbee_idx].state);
    } else if (ZigbeeConf[zbee_idx].zbee_role == ZBEE_ROLE_TRIGGER) {
      /* Кнопка: выполняем sclick */
      LOG_Z2M("zbee: CMD s=%d TRIGGER sclick\r\n", zbee_idx);
      vbtn_execute(zbee_idx, 0);
    } else if (zbee_slot_dp(&ZigbeeConf[zbee_idx], ZBEE_CL_ONOFF) > 0) {
      /* multi-EP команда */
      char valbuf[8];
      snprintf(valbuf, sizeof(valbuf), "%d", onoff_cmd);
      SendZigbeeEPCommand(ZigbeeConf[zbee_idx].zbee_ieee, ZigbeeConf[zbee_idx].zbee_endpoint,
                            zbee_slot_dp(&ZigbeeConf[zbee_idx], ZBEE_CL_ONOFF), valbuf);
    } else {
      const char *cmd = onoff_cmd ? "ON" : "OFF";
      SendZigbeeCommand(ZigbeeConf[zbee_idx].zbee_ieee, ZigbeeConf[zbee_idx].zbee_endpoint,
                        6, ZBEE_ATTR_ONOFF, cmd);
    }
  } else {
    LOG_Z2M("zbee: CMD DROP s=%d on=%d\r\n", zbee_idx, onoff_cmd);
  }

  mg_free(trigger_str);
  mg_http_reply(c, 200, "Content-Type: application/json\r\n", "{\"status\":true}");
}

/* Пересканирование возможностей zigbee-устройства */
void handle_zigbee_rescan(struct mg_connection *c, struct mg_http_message *hm) {
  char body[256];
  snprintf(body, sizeof(body), "%.*s", (int)hm->body.len, hm->body.buf);
  struct mg_str json = mg_str(body);

  int id = (int)mg_json_get_long(json, "$.id", -1);
  if (IsZigbeePin(id)) id = ZbeeIdx(id);

  if (id < 0 || id >= NUMZBEE) {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"status\":false,\"message\":\"Invalid ID\"}");
    return;
  }

  if (ZigbeeConf[id].zbee_ieee[0] == '\0') {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"status\":false,\"message\":\"No IEEE address\"}");
    return;
  }

  /* Сбрасываем флаги и запускаем зонд; режим обучения стартует ТОЛЬКО из
   * открытого окна обучения (handle_zigbee_learn_start) */
  taskENTER_CRITICAL();
  ZigbeeConf[id].cluster_flags = 0;
  taskEXIT_CRITICAL();
  zbee_learn_finish(ZBEE_END_STOPPED);  /* гасим активную сессию (+отписка от учебных топиков) */
  SendZigbeeReadProbeAllEndpoints(ZigbeeConf[id].zbee_ieee);

  LOG_Z2M("zbee: RESCAN triggered for id=%d ieee='%s'\r\n", id, ZigbeeConf[id].zbee_ieee);

  mg_http_reply(c, 200, "Content-Type: application/json\r\n", "{\"status\":true}");
}
