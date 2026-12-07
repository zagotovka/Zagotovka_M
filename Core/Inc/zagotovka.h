/*
 * Zagotovka.h
 *
 *  Created on: Jul 15, 2024
 *      Author: denis
 */

#ifndef INC_ZAGOTOVKA_H_
#define INC_ZAGOTOVKA_H_

#include "db.h"
#include "ds18b20.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "mongoose.h" // For MQTT
#include "net.h"
#include "setings.h"
#include "ds18b20Config.h"
#include "main.h"

#include "FreeRTOS.h"
#include "queue.h"

#include "version_gen.h"
#define BUFFER_SIZE 10000 /* max Button = 9835 символов, это не точно! */
#define SECURITY_BODY_MAX 4096U /* max body для handle_security_set (heap) */
#define ENTER_CRITICAL() taskENTER_CRITICAL()
#define EXIT_CRITICAL()  taskEXIT_CRITICAL()

extern osMessageQueueId_t mqttQueueHandle;
extern osMessageQueueId_t usbQueueHandle;
extern uint8_t usbnum;
extern struct dbSettings SetSettings;

extern struct tm timez_copy;
extern struct dbPinsInfo PinsInfo[NUMPIN];
extern struct dbPinsConf PinsConf[NUMPIN];
extern struct dbCron dbCrontxt[NUMTASK];
extern struct dbSettings SetSettings;
extern const char *s_json_header;
extern struct dbPinToPin *PinsLinks;  /* выделяется в DTCM через dtcm_pinslinks (main) */
void processPins(uint16_t i, uint8_t action);

void log_headers(const char *headers);
/******************** Zerg section ****************************/
// Статическая проверка на этапе компиляции
#define STATIC_ASSERT(COND, MSG) typedef char static_assertion_##MSG[(COND) ? 1 : -1]
#define BACKUP_OFFSET (((sizeof(HTTPSsettings) + 3) / 4) * 4) // Округление вверх до кратного 4
/*
 * ВНИМАНИЕ (совместимость между поколениями прошивок):
 * Bank A и Bank B могут содержать РАЗНЫЕ версии прошивки сколько угодно
 * долго. Обе версии читают/пишут ОДНУ И ТУ ЖЕ структуру HTTPSsettings
 * в Flash-секторе 11. Если старый код (оставшийся в другом банке или
 * в непереприошенном bootloader) не знает о новых полях — он трактует
 * эти байты как соседние/padding и может затереть их при следующей записи.
 *
 * Правило: менять эту структуру ТОЛЬКО добавлением полей в конец,
 * синхронно и байт-в-байт одинаково в Core/Inc/zagotovka.h и
 * Bootloader/.../main.c. Не переставлять и не менять смысл существующих байт.
 */
typedef struct __attribute__((packed)) {
    uint32_t magic;          // Магическое значение для проверки валидности
    uint32_t crc;            // Контрольная сумма
    char domain[50];
    char tls_key[512];       // Private Key
    char tls_cert[1024];     // Public Key
    char tls_ca[1024];       // Secret Key
    char telegram_token[100];
    uint16_t port;
    uint32_t timeout;
    uint8_t retry_cnt;
    uint8_t connection_mode;
    uint8_t ota_state;       // 0=нет данных, 1=пробная загрузка, 2=запрошен ручной откат,
                             // 3=подтверждено, 4=автоматический откат (см. fw_meta.h)
    uint8_t version;         // Номер версии настроек (0-255, кольцо из 46 слотов)
    uint8_t ota_active_bank; // 0=Bank A (по умолчанию), 1=Bank B
    uint8_t ota_pending;     // 1=есть незавершённое обновление
    uint8_t ota_boot_retries; // счётчик перезапусков для OTA
    uint8_t ota_prev_active_bank;    // банк, активный ДО текущего OTA-цикла
    char    ota_bank_a_version[16];  // последняя подтверждённая версия в Bank A
    char    ota_bank_b_version[16];  // последняя подтверждённая версия в Bank B
    uint32_t ota_bank_a_size;        // размер образа Bank A (0 = записи нет, прошито напрямую)
    uint32_t ota_bank_a_crc;         // CRC32 образа Bank A
    uint32_t ota_bank_b_size;        // размер образа Bank B (0 = записи нет)
    uint32_t ota_bank_b_crc;         // CRC32 образа Bank B
} HTTPSsettings;

// Проверка, что размер структуры не превышает размер сектора (256 КБ)
STATIC_ASSERT(sizeof(HTTPSsettings) <= 256 * 1024, structure_size_exceeds_flash_sector);

// Проверка, что размер структуры кратен 4 байтам — write_flash_data() и
// HAL_FLASH_Program(..., FLASH_TYPEPROGRAM_WORD, ...) требуют этого строго.
// Структура packed, поэтому компилятор сам не добивает выравнивание —
// при добавлении/удалении полей проверяйте вручную (или см. padding[] ниже,
// если ассерт вдруг сработает — верните недостающие байты туда).
STATIC_ASSERT(sizeof(HTTPSsettings) % 4 == 0, structure_size_not_word_aligned);

// Определяем функции доступа к полям настроек
bool https_get_domain(char *domain, size_t max_len);
bool https_set_domain(const char *domain);

bool https_get_tls_key(char *key, size_t max_len);
bool https_set_tls_key(const char *key);

bool https_get_tls_cert(char *cert, size_t max_len);
bool https_set_tls_cert(const char *cert);

bool https_get_tls_ca(char *ca, size_t max_len);
bool https_set_tls_ca(const char *ca);

bool https_get_telegram_token(char *token, size_t max_len);
bool https_set_telegram_token(const char *token);

uint16_t https_get_port(void);
bool https_set_port(uint16_t port);

uint32_t https_get_timeout(void);
bool https_set_timeout(uint32_t timeout);

uint8_t https_get_retry_cnt(void);
bool https_set_retry_cnt(uint8_t retry_cnt);

uint8_t https_get_connection_mode(void);
bool https_set_connection_mode(uint8_t mode);

// Функции для работы с настройками целиком
bool is_settings_valid(const HTTPSsettings *settings);
bool initialize_https_settings(void);
bool reset_to_defaults(void);
bool backup_settings(void);
bool restore_from_backup(void);

const HTTPSsettings *get_valid_settings(void);
bool update_and_write_settings(HTTPSsettings *settings);
/****************** End Zerg section **************************/

/******************** moon ****************************/
typedef struct {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
} DateTime;
/******************** global_vars ****************************/
extern char s_url[70];
extern char s_pub_topic[64];
extern int s_qos;
extern struct mg_connection * volatile s_conn;

char* get_mqtt_url(void);
char* get_mqtt_topic(void);
const char* get_rxzbtop(void);
void set_mqtt_url(const char* url);
void set_mqtt_topic(const char* topic);

//void send_mqtt_message(struct mg_connection *conn, const char *topic, const char *msg);
void send_mqtt_message(struct mg_connection *conn, const char *topic, const char *msg);
/* Публикация в произвольный топик (без TX topic) с флагом retain: для HA Discovery и состояний */
void send_mqtt_raw(struct mg_connection *conn, const char *full_topic, const char *msg, bool retain);

typedef struct {
    OneWire_t OneWire;
    GPIO_TypeDef *OneWirePort;
    uint16_t OneWirePin;
    uint8_t owflag;
    uint8_t temp_cnt;
} onewire_config_t;
extern onewire_config_t *ow_conf;  /* выделяется в DTCM в zagotovka_dtcm_init() */

/****************** End global_vars **************************/
void parse_onoff_json(const char *json_string, struct dbPinsConf *PinsConf, int num_pins);
void handle_onoff_set(struct mg_connection *c, struct mg_http_message *hm);

void handle_pintopin_get(struct mg_connection *c);
bool handle_pintopin_get_ex(struct mg_connection *c, struct mg_http_message *hm);

void handle_select_get(struct mg_connection *c, long offset, long limit);
void handle_select_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_pins_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_sensors_get(struct mg_connection *c, struct mg_http_message *hm);

void parse_select_json(const char *json_string, struct dbPinsConf *PinsConf, uint8_t num_pins);

void handle_switch_get(struct mg_connection *c);
void handle_switch_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_get(struct mg_connection *c, long offset, long limit,
                       const char *type_filter);
void handle_zigbee_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_enable(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_command(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_rescan(struct mg_connection *c, struct mg_http_message *hm);
void SendZigbeeReadProbe(const char *ieee, uint8_t ep);
void SendZigbeeReadProbeAllEndpoints(const char *ieee);
void zbee_probe_check_timeout(void);
void zbee_learn_check_timeout(void);
bool zbee_learn_is_active_for(const char *ieee);
void handle_zigbee_learn_status(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_learn_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_learn_label(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_learn_start(struct mg_connection *c, struct mg_http_message *hm);
void handle_zigbee_learn_stop(struct mg_connection *c, struct mg_http_message *hm);
bool zbee_is_valid_ieee(const char *s);
void zbee_validate_ieee(char *ieee);

void calc_display_id(int parent_id, int zbee_slot, int trigger_index,
                     char *out, size_t out_size);
void calc_zigbee_display_id(int index, char *out, size_t out_size);

/* Helper: check if payload is a raw press/release word */
int is_raw_payload(const char *payload);

/* Cluster flags <-> JSON array conversion */
uint8_t clusters_json_to_flags(const char *json_str);
int clusters_flags_to_json(uint8_t flags, char *buf, size_t buflen);

/* Флаг «в PinsLinks нет свободных слотов» — выставляется в parse_*,
 * HTTP-хендлеры set отвечают 507 (см. handle_switch_set и др.) */
extern volatile bool g_pintopin_overflow;
extern volatile bool g_cond_error;
extern char g_cond_error_msg[128];
void set_cond_error(const char *msg);

void gen_switch_json(const struct dbPinsInfo *pins_info,
		const struct dbPinsConf *pins_conf, int num_pins, char *buffer,
		int buffer_size);
void parse_switch_json(char* json, struct dbPinsConf* PinsConf, const struct dbPinsInfo* PinsInfo, int count);

void handle_button_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_button_set(struct mg_connection *c, struct mg_http_message *hm);
void gen_button_json(const struct dbPinsInfo *pins_info, struct dbPinsConf *pins_conf, int num_pins, char *buffer, int buffer_size);
void parse_button_json(char* json, struct dbPinsConf* PinsConf,const struct dbPinsInfo* PinsInfo, int count);

void handle_encoder_get(struct mg_connection *c);
void handle_encoder_set(struct mg_connection *c, struct mg_http_message *hm);

void gen_encoder_json(const struct dbPinsInfo *pins_info, const struct dbPinsConf *pins_conf, uint8_t num_pins, char *buffer, int buffer_size, const struct dbPinToPin *PinsLinks, int num_pin_links);

void parse_encoder_json(const char* json, struct dbPinsConf* PinsConf, struct dbPinToPin* PinsLinks, struct dbPinsInfo* PinsInfo, uint8_t count);

/* ─── PID Controller ─── */
extern dbPidConf *PidConf;  /* выделяется в DTCM через dtcm_pid_conf */

void handle_pid_get(struct mg_connection *c);
void handle_pid_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_pidline_set(struct mg_connection *c, struct mg_http_message *hm);
void gen_pid_json(char *buffer, int buffer_size);
void parse_pid_json(const char *json);
void parse_pidline_json(char *json_string, struct dbSettings *settings);
float pid_read_temperature(int slot);
void pid_set_pwm(int slot, uint8_t duty);
void pid_autotune_tick(int slot);
void pid_autotune_start(int slot);
void pid_autotune_stop(int slot);
void pid_set_pwm_f(int slot, float duty);
void pid_compute_imc(int slot);
/* is_pin_in_autotune и все pwm_* ниже принимают ИНДЕКС пина (с нуля, как
 * PinsConf[idx]), а не логический ID (ID = индекс + 1). Исключение:
 * start_pwm_fade() в main.c принимает логический ID. */
bool is_pin_in_autotune(uint8_t pin_id);
/* PWM helpers: PWM без энкодера, рубильник On/Off, CH Polarity */
bool pwm_owned_by_pid(uint8_t pwm_id);
bool pwm_has_encoder_link(uint8_t pwm_id);
bool pwm_gate_open(uint8_t pwm_id);
void pwm_write_duty(uint8_t pwm_id);
void pwm_set_percent(uint8_t pwm_id, int percent);
void pwm_apply_polarity(uint8_t pwm_id);
void handle_pid_tune_set(struct mg_connection *c, struct mg_http_message *hm);

void parse_relay_json(char* json_string, struct dbPinsConf* PinsConf,const struct dbPinsInfo* PinsInfo, int count);

void parse_pwm_json(char* json_string, struct dbPinsConf* PinsConf,const struct dbPinsInfo* PinsInfo, int count);

void handle_timers_get(struct mg_connection *c, struct mg_http_message *hm);
void parse_numline_json(char* json_string, struct dbSettings* SetSettings);
void handle_numline_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_timers_set(struct mg_connection *c, struct mg_http_message *hm);
void gen_timer_json(const struct dbCron *dbCrontxt, int num_timers, char *buffer, int buffer_size);
void parse_timers_json(char* json_string, struct dbCron* dbCrontxt, int count);

void handle_mysett_get(struct mg_connection *c);
void handle_mysett_set(struct mg_connection *c, struct mg_http_message *hm);
void gen_mysett_json(const struct dbSettings *settings, char *buffer, int buffer_size);
void parse_mysett_json(char *json_string, struct dbSettings *settings);
void mysett_cache_reload(void);
void zagotovka_dtcm_init(void);

void handle_connection_del(struct mg_connection *c, struct mg_http_message *hm, struct dbPinToPin PinsLinks[NUMPINLINKS]);

void api_handler(struct mg_connection *c, struct mg_http_message *hm);

void gen_onewire_json(char *buffer, int buffer_size);
bool parse_onewire_json(const char* json_string, struct dbPinsConf *PinsConf);
//void parse_onewire_json(const char *json, struct dbPinsConf *pins_conf, Ds18b20Sensor_t *tempsens, struct dbPinsInfo *PinsInfo, uint8_t num_pins);
//void parse_ow_json(const char *json, const struct dbPinsConf *pins_conf, Ds18b20Sensor_t *ds18b20, struct dbPinsInfo *PinsInfo, uint8_t count);
void handle_sensor_set(struct mg_connection *c, struct mg_http_message *hm);
bool parse_sensor_json(const char* json_string);

void handle_onewire_get(struct mg_connection *c, struct mg_http_message *hm, uint32_t ver);
uint32_t onewire_cfg_ver(void);

//void handle_onewire_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_onewire_set(struct mg_connection *c, struct mg_http_message *hm);

void parse_stm32time(char *response, size_t response_size, const struct dbSettings *settings);

void handle_stm32time_get(struct mg_connection *c, struct mg_http_message *hm);

void handle_temp_get(struct mg_connection *c);

void handle_security_get(struct mg_connection *c);
int gen_security_json(const struct dbPinsInfo *pins_info, struct dbPinsConf *pins_conf, uint8_t num_pins, char *buffer, int buffer_size);
void handle_security_set(struct mg_connection *c, struct mg_http_message *hm);
void parse_sim800l_json(const char *buffer);

void mqtt_message_handler(const char* topic, const char* payload);
/* Подача синтетического события в разборщики Zigbee (используется адаптером Z2M) */
void zbee_rx_inject(const char *topic, const char *payload);
void SendZigbeeCommand(const char *zbee_ieee, uint8_t endpoint,
                       uint16_t cluster, uint8_t attribute,
                       const char *json_cmd);
void SendZigbeeEPCommand(const char *zbee_ieee, uint8_t endpoint,
                           uint16_t dp, const char *val);

void action_handler(uint16_t button_id, const char* action_str, const char* press_type);

/* ─── Разбор строки действий: общий обход для action_handler и пульта ───
 * Токен "id:action" | "id.sub:action", опц. "?cond". eval_cond=false —
 * только список целей (сборка /api/state/remote), без выполнения. */
typedef void (*action_tok_cb)(int id, int sub_idx, int action, void *ctx);
int action_str_walk(const char *action_str, action_tok_cb cb, void *ctx,
                    bool eval_cond);

/* ─── Пульт управления: общие функции команд (zagotovka.c), используются
 * api_handler и handle_remote_cmd в net.c. Возврат — HTTP-статус
 * 200/400/403/409/429/503 ─── */
int cmd_switch_exec(int id, int value);                 /* 0/1, 2 = toggle */
int cmd_button_exec(int id, int action);                /* 0=SC, 1=DC, 2=LP */
int cmd_pwm_exec(int id, int value);                    /* 0..100 % */
int cmd_zigbee_exec(int id, int on, int v, long color); /* -1 = не менять */

/* Единая шкала яркости Zigbee-слота (диапазон: Learning Mode / ручная
 * калибровка, иначе стандарт ZCL 1..254). Возврат zbee_dimmer_range:
 * 1 - диапазон задан, 0 - взят стандартный. */
int zbee_dimmer_range(const ZigbeeVirtualPin *z, int *lo, int *hi);
int zbee_dimmer_pct_to_raw(const ZigbeeVirtualPin *z, int pct);
int zbee_dimmer_raw_to_pct(const ZigbeeVirtualPin *z, int raw);

int cmd_pid_exec(int id, bool has_sp, double sp, bool has_on, int on);
int cmd_security_exec(int id, int on);
int remote_out_state(int id);        /* 1/0, -1 — id не найден */
uint32_t remote_state_hash(void);    /* FNV-хеш состояния для ETag */

void parse_monitoring_json(char *json, struct dbPinsConf *PinsConf, const struct dbPinsInfo *PinsInfo, uint8_t count);

double calculateSunriseOrSunset(int isSunrise);
void Check_SunriseSunset_Actions();
void printResults();

void init_ds18b20(OneWire_t *OneWire, GPIO_TypeDef *OneWirePort, uint16_t OneWirePin, uint8_t *owflag, uint8_t *temp_cnt, uint8_t pin_id, uint8_t pin_index);
void process_ds18b20(OneWire_t *OneWire, uint8_t owflag, uint8_t pin_index);
void print_all_sensors_data(void);

void DHT22_System_Init(void);
void DHT22_Init(uint8_t index, uint8_t id);
void Set_Pin_Output(GPIO_TypeDef* port, uint16_t pin);
void Set_Pin_Input(GPIO_TypeDef* port, uint16_t pin);
void delay(uint16_t time);
uint8_t DHT22_Start(uint8_t index);
uint8_t DHT22_Check_Response(GPIO_TypeDef* port, uint16_t pin);
uint8_t DHT22_Read(uint8_t index);
void process_dht22(uint8_t index);
void check_DHT22_limits(void);

void DWT_Init(void);// delay_micros()

char* pars_temp_sensors(char *buffer, int buffer_size);
/* process_actions() удалена — используй action_handler() */

double julianDate(int year, int month, int day, int hour, int minute, int second);
void trackFullMoon(void);
double calculateNextFullMoon(double jd);
double calculateJulianDate(DateTime dt);
void calculateMoonPhase(DateTime current, DateTime *next);

void checkPortClockStatus(GPIO_TypeDef* GPIO_Port);

void send_sms(int index);
void sms_alarm_request(int id);
void sms_alarm_poll(void);
int remote_onoff_set(int code, int id, int sub, char *label, size_t label_sz);
int remote_pwm_set(int id, int sub, int pct, char *label, size_t label_sz);

void publish_ds18b20_changes(struct mg_connection *conn);
void publish_dht22_changes(struct mg_connection *conn);
void publish_pwm_changes(struct mg_connection *conn);
void publish_sensor_batch(struct mg_connection *conn);
void send_mqtt_timer_batch(struct mg_connection *conn);
void check_ds18b20_changes(uint8_t pin_id, uint8_t sensor_id);
void check_dht22_changes(uint8_t sensor_id);

/* Rate-limited MQTT queue wrapper — max 20 events/sec, критичные события bypass */
void mqtt_queue_send_safe(uint8_t command, uint16_t deviceId,
                          uint8_t state, uint8_t reserved);

time_t initializeTime(void);
void init_offline_time(void);

/**************************************************************************/
// Прототипы функций для обработки API (https)
struct user *authenticate(struct mg_http_message *hm);
void handle_login(struct mg_connection *c, struct user *u);
void handle_logout(struct mg_connection *c);
void handle_debug(struct mg_connection *c, struct mg_http_message *hm);
void handle_stats_get(struct mg_connection *c);
void handle_events_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_logs_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_firmware_upload(struct mg_connection *c, struct mg_http_message *hm);
void handle_firmware_commit(struct mg_connection *c, struct mg_http_message *hm);
void handle_firmware_rollback(struct mg_connection *c, struct mg_http_message *hm);
void handle_firmware_switch_bank(struct mg_connection *c, struct mg_http_message *hm);
void handle_firmware_status(struct mg_connection *c);
void handle_device_reset(struct mg_connection *c, struct mg_http_message *hm);
void handle_select_get(struct mg_connection *c, long offset, long limit);
void handle_pintopin_get(struct mg_connection *c);
void handle_select_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_switch_get(struct mg_connection *c);
void handle_switch_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_onoff_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_button_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_button_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_encoder_get(struct mg_connection *c);
void handle_encoder_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_timers_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_numline_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_timers_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_mysett_get(struct mg_connection *c);
void handle_mysett_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_logfilter(struct mg_connection *c, struct mg_http_message *hm);
void handle_connection_del(struct mg_connection *c, struct mg_http_message *hm, struct dbPinToPin PinsLinks[NUMPINLINKS]);
void handle_stm32time_get(struct mg_connection *c, struct mg_http_message *hm);
void handle_temp_get(struct mg_connection *c);
void handle_security_get(struct mg_connection *c);
void handle_security_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_onewire_get(struct mg_connection *c, struct mg_http_message *hm, uint32_t ver);
void handle_sensor_set(struct mg_connection *c, struct mg_http_message *hm);
void handle_onewire_set(struct mg_connection *c, struct mg_http_message *hm);
void api_handler(struct mg_connection *c, struct mg_http_message *hm);

/* ─── State Slice version counters ─── */
extern volatile uint32_t g_ver_common;
extern volatile uint32_t g_ver_sensors;
extern volatile uint32_t g_ver_pid;
extern volatile uint32_t g_ver_encoder;
extern volatile uint32_t g_cron_gen;
extern volatile uint32_t g_ver_onewire;
extern volatile uint32_t g_ver_switch;
extern volatile uint32_t g_ver_button;
extern volatile uint32_t g_ver_security;
extern volatile uint32_t g_ver_pins;
extern volatile uint32_t g_ver_zigbee;
extern volatile uint32_t g_ver_select;
extern volatile uint32_t g_ver_timers;
extern volatile uint32_t g_ver_settings;

/* Флаги "строку Cron нужно разобрать заново" (читает и сбрасывает CronTask) */
extern volatile uint8_t g_cron_dirty[NUMTASK];

/* ─── USB-накопитель: состояние и несохранённые конфиги ───
 * Пишет состояние ТОЛЬКО ConfigTask (usb_state_set), читают веб (net.c),
 * светодиод ( usb_led_tick_100ms, из программного таймера 100 мс) и
 * StartConfigTask. Изменение состояния инвалидирует ETag /api/state/common,
 * чтобы веб-баннер дёрнулся сквозь 304. */
typedef enum {
  USB_ST_ABSENT = 0, /* нет при старте / нет в данный момент */
  USB_ST_OK    = 1,  /* норма: смонтирован, конфигурация загружена */
  USB_ST_LOST  = 2,  /* вынут после старта: RAM жив, копим несохранённое */
  USB_ST_FSERR = 3   /* подключён, но не читается (нет FAT / сбой чтения) */
} usb_state_t;

extern volatile uint8_t  g_usb_state;
extern volatile uint16_t g_usb_unsaved_mask; /* бит n = usbnum n ждёт записи на флешку */

void usb_state_set(usb_state_t st);
void usb_unsaved_add(uint8_t usbnum);
void usb_unsaved_clear(void);
void usb_led_tick_100ms(void);

/* ─── Mark slice dirty ─── */
void mark_slice_dirty(volatile uint32_t *ver);
void mark_slice_dirty_from_isr(volatile uint32_t *ver);
void etag_version_seed(void);

/* JSON string escaping (defined in net.c) */
const char *json_escape_str(char *dst, const char *src, size_t dst_sz);
void json_escape_send(struct mg_connection *c, const char *src);

/* Content-Length HTTP handlers from net.c (Keep-Alive polling) */
void handle_buttons(struct mg_connection *c, struct mg_http_message *hm);
void handle_switches(struct mg_connection *c);
void handle_encoders(struct mg_connection *c, struct mg_http_message *hm);

void gen_pintopin_json(struct dbPinToPin *PinsLinks, char *buffer, int buffer_size);

//void setup_mqtt(struct mg_mgr *mgr, struct mg_tcpip_if *mif);

struct mg_event {
    struct mg_connection *c;
    int ev;
    void *ev_data;
    // For copied event data
    struct mg_http_message http_message;
    struct mg_mqtt_message mqtt_message;
};

extern struct mg_event event; // Было в "worker_task"

typedef struct {
    struct mg_connection *c;          // Указатель на соединение
    int ev;                           // Тип события (например, MG_EV_HTTP_MSG)
    struct mg_http_message hm;        // Данные HTTP-сообщения
} HttpEvent;

typedef struct {
    struct mg_connection *c;          // Указатель на соединение
    int ev;                           // Тип события (например, MG_EV_HTTP_MSG, MG_EV_TLS_HS)
    struct mg_http_message hm;        // Данные HTTP-сообщения (для MG_EV_HTTP_MSG)
    char error_msg[256];              // Буфер для сообщения об ошибке (для MG_EV_ERROR)
} HttpsEvent;

typedef struct {
    struct mg_connection *c;          // Указатель на соединение
    int ev;                           // Тип события (например, MG_EV_MQTT_MSG)
    struct mg_mqtt_message mm;        // Данные MQTT-сообщения
    char error_msg[256];              // Буфер для сообщения об ошибке
    int connack_status;               // Статус подключения для MG_EV_MQTT_OPEN
} MqttEvent;

/**************************************************************************/

#endif /* INC_ZAGOTOVKA_H_ */
