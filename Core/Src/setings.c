/*
 * setings.c
 *
 *  Created on: 29 мая 2023 г.
 *      Author: anton
 */

#include "setings.h"

#include "db.h"
#include "ds18b20Config.h"
#include "fatfs.h"
#include "logger.h"
#include "main.h"
#include "mqtt_server.h"
#include "multi_button.h"
#include "usb_host.h"
#include "zagotovka.h"
#include "cond_eval.h" /* пул встроенных выражений условий */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "dtcm_alloc.h"

#include "FreeRTOS.h"
#include "cmsis_os2.h"
extern osThreadId_t my_DgnTaskHandle;

// char fsbuffer[35000] = { 0 };//50500/35500 Размер fsbuffer он должен быть
// достаточным для хранения всего JSON-файла для GetPinConfig().
char currentChar; // Альтерантива fsbuffer! Считываем файлы "settings.ini",
bool g_log_filter_from_file = false; // Флаг: log_filter_mask был прочитан из settings.ini
                  // "cron.ini"  посимвольно и каждый символ сохраняем в
                  // currentChar.
#define JSON_BUF_SIZE 256 // Для новой версии SetSetingsConfig()

extern osMessageQueueId_t mqttQueueHandle;
extern struct dbSettings SetSettings;
extern struct dbCron dbCrontxt[NUMTASK];
extern struct dbPinsInfo PinsInfo[NUMPIN];
extern struct dbPinsConf PinsConf[NUMPIN];
extern struct dbPinToPin *PinsLinks;  /* выделяется в DTCM через dtcm_pinslinks (main) */
extern struct Button *button;  /* выделяется в DTCM через dtcm_button (main) */
extern uint8_t mqttnum;
extern TIM_HandleTypeDef *htim;  /* выделяется в DTCM через dtcm_htim (main) */
extern ds18b20_pin_t ds18b20[MAX_DS18B20_P];
extern dht22_pin_t *dht22;  /* выделяется в DTCM через dtcm_dht22 (main) */

// Current state tracking
int pinindex = -1;       //  Current pin index
int sensidx = -1;        // Current sensor index
uint8_t typensor = 0;    // Current Type Sensor
static int temp_id = -1; // Временное хранение ID до определения типа
static bool g_idm_shift_overflow; // число не поместилось при миграции

/* ── Миграция старых ID (0..288) в новые (1..289) ──
 * Старая схема: физические 0..88, Zigbee 89..288. Новая: физические 1..89,
 * Zigbee 90..289. Поэтому любое старое непустое значение сдвигается на +1.
 * 0 в действиях/условиях означал PA0 и тоже становится 1. */
static int idm_shift_id(int v) {
  if (v >= 0 && v <= 288) return v + 1;
  return v;
}

/* Сдвинуть десятичное число в позиции num внутри буфера, последний байт
 * которого end (перед '\0'). Значение растёт максимум на 1 знак; если места
 * нет — число остаётся прежним, а g_idm_shift_overflow выставляется в true.
 * Правит строку на месте, без временных буферов.
 * Возвращает указатель за новым числом. */
static char *idm_shift_num_inplace(char *num, char *end) {
  char *p = num;
  long v = 0;
  while (p <= end && isdigit((unsigned char)*p)) {
    v = v * 10 + (*p - '0');
    p++;
  }
  if (p == num) return num; /* не число */
  long nv = idm_shift_id((int)v);
  int nd = 1;
  for (long t = nv; t >= 10; t /= 10) nd++;
  int od = (int)(p - num);
  size_t rest = strlen(p); /* хвост строки + '\0' */
  if (p + rest + (size_t)(nd - od) > end) {
    g_idm_shift_overflow = true;
    return p; /* не влезает — не трогаем */
  }
  memmove(num + nd, p, rest + 1);
  for (int i = nd - 1; i >= 0; i--) {
    num[i] = (char)('0' + (int)(nv % 10));
    nv /= 10;
  }
  return num + nd;
}

/* Сдвиг ID в выражениях условий: D/R/DV/RV/B/BH/BU/T/H<id>. C<n> не трогаем.
 * Правит строку на месте, без временных буферов. Останавливается на '\0' или
 * ',' (запятых внутри выражений условий не бывает). */
static void idm_shift_expr(char *s, size_t cap) {
  if (!s || !s[0] || cap == 0) return;
  char *end = s + cap - 1;
  char *p = s;
  while (*p && *p != ',' && p <= end) {
    char l = (char)tolower((unsigned char)*p);
    int prefix = 0;
    if (p[1] && p[2] && (l == 'd' || l == 'r') &&
        tolower((unsigned char)p[1]) == 'v' && isdigit((unsigned char)p[2]))
      prefix = 2;
    else if (p[1] && p[2] && l == 'b' &&
             (tolower((unsigned char)p[1]) == 'h' ||
              tolower((unsigned char)p[1]) == 'u') &&
             isdigit((unsigned char)p[2]))
      prefix = 2;
    else if (p[1] && (l == 'd' || l == 'r' || l == 'b' || l == 't' || l == 'h') &&
             isdigit((unsigned char)p[1]))
      prefix = 1;
    if (prefix) {
      p = idm_shift_num_inplace(p + prefix, end);
      continue;
    }
    if (l == 'c' && isdigit((unsigned char)p[1])) {
      /* Ссылка на библиотеку условий: номер не сдвигаем */
      p += 2;
      while (*p && isdigit((unsigned char)*p)) p++;
      continue;
    }
    p++;
  }
}

/* Сдвиг строки действий: "6:1,pwm:0,1,80,80?D1,93.1:2".
 * После "pwm:" сдвигается только первый параметр (ID); длительность/яркость
 * не трогаем. Условие после '?' обрабатывается отдельно.
 * Правит строку на месте, без временных буферов. */
static void idm_shift_action(char *s, size_t cap) {
  if (!s || !s[0] || cap == 0) return;
  char *end = s + cap - 1;
  char *p = s;
  int pwm_left = 0;
  while (*p && p <= end) {
    /* 1. Сдвинуть ведущий ID токена (или ID после "pwm:"). */
    if (pwm_left > 0) {
      pwm_left--;
    } else if (strncmp(p, "pwm:", 4) == 0 && isdigit((unsigned char)p[4])) {
      idm_shift_num_inplace(p + 4, end);
      pwm_left = 3;
    } else if (p[0] == 'p' && isdigit((unsigned char)p[1])) {
      /* Пауза "p<seconds>" — не ID */
    } else if (isdigit((unsigned char)p[0])) {
      idm_shift_num_inplace(p, end);
    }
    /* 2. Найти токен заново (после возможного роста) и сдвинуть условие. */
    char *tokend = p;
    while (*tokend && *tokend != ',') tokend++;
    char *cond = p;
    while (cond < tokend && *cond != '?') cond++;
    if (cond < tokend) {
      idm_shift_expr(cond + 1, (size_t)(end - cond));
      tokend = p;
      while (*tokend && *tokend != ',') tokend++;
    }
    p = tokend;
    if (*p == ',') p++;
  }
}

/* "offset/actions" для sunrise/sunset: offset (секунды) не сдвигаем. */
static void idm_shift_sunset(char *s, size_t cap) {
  if (!s || !s[0]) return;
  char *slash = strchr(s, '/');
  if (slash) idm_shift_action(slash + 1, cap - (size_t)(slash + 1 - s));
  else idm_shift_action(s, cap);
}

/* Применить сдвиг к копии поля и записать обратно только при полном успехе.
 * Если хотя бы одно число не поместилось, исходная строка не меняется. */
static bool idm_shift_atomic(char *s, size_t cap,
                             void (*shift)(char *, size_t),
                             const char *what, int row) {
  if (!s || !s[0] || cap == 0) return true;

  char tmp[255];
  if (cap > sizeof(tmp)) {
    printf("[MIGRATE] %s: field too large, IDs left unchanged\r\n", what);
    return false;
  }

  memcpy(tmp, s, cap);
  g_idm_shift_overflow = false;
  shift(tmp, cap);
  if (g_idm_shift_overflow) {
    if (row >= 0)
      printf("[MIGRATE] %s index %d: field too long, IDs left unchanged\r\n",
             what, row);
    else
      printf("[MIGRATE] %s: field too long, IDs left unchanged\r\n", what);
    return false;
  }

  memcpy(s, tmp, cap);
  return true;
}

/* pintopin.ini: (0,0) — пустая запись; одиночный 0 — это PA0. */
static int idm_shift_link_side(int v, int other) {
  if (v == 0) return (other == 0) ? 0 : 1;
  if (v >= 1 && v <= 288) return v + 1;
  return v;
}

static void idm_shift_pintopin(void) {
  if (!PinsLinks) return;
  for (int i = 0; i < NUMPINLINKS; i++) {
    int in = PinsLinks[i].idin;
    int out = PinsLinks[i].idout;
    if (in == 0 && out == 0) continue;
    PinsLinks[i].idin = (short)idm_shift_link_side(in, out);
    PinsLinks[i].idout = (short)idm_shift_link_side(out, in);
  }
}

static void idm_shift_pins_conf(void) {
  for (int i = 0; i < NUMPIN; i++) {
    uint8_t e = PinsConf[i].encoderb;
    if (e >= 1 && e <= NUMPIN - 1) PinsConf[i].encoderb = (uint8_t)(e + 1);
    uint16_t zb = PinsConf[i].zbee_bind_id;
    if (zb >= NUMPIN && zb <= NUMPIN + NUMZBEE - 1)
      PinsConf[i].zbee_bind_id = (uint16_t)(zb + 1);
    idm_shift_atomic(PinsConf[i].sclick, sizeof(PinsConf[i].sclick),
                     idm_shift_action, "pins.ini sclick", i);
    idm_shift_atomic(PinsConf[i].dclick, sizeof(PinsConf[i].dclick),
                     idm_shift_action, "pins.ini dclick", i);
    idm_shift_atomic(PinsConf[i].lpress, sizeof(PinsConf[i].lpress),
                     idm_shift_action, "pins.ini lpress", i);
  }
}

static void idm_shift_onewire(void) {
  for (int i = 0; i < MAX_DS18B20_P; i++) {
    if (ds18b20[i].typsensr != 1) continue;
    if (ds18b20[i].id >= 0 && ds18b20[i].id <= NUMPIN - 1)
      ds18b20[i].id = (uint8_t)(ds18b20[i].id + 1);
    for (int j = 0; j < ds18b20[i].numsens && j < MAX_DS18B20_PER_PIN; j++) {
      idm_shift_atomic(ds18b20[i].sensors[j].actup,
                       sizeof(ds18b20[i].sensors[j].actup),
                       idm_shift_action, "onewire.ini actup", i);
      idm_shift_atomic(ds18b20[i].sensors[j].actlow,
                       sizeof(ds18b20[i].sensors[j].actlow),
                       idm_shift_action, "onewire.ini actlow", i);
    }
  }
  if (dht22) {
    for (int i = 0; i < MAX_DHT22_P; i++) {
      if (dht22[i].typsensr != 2) continue;
      if (dht22[i].id >= 0 && dht22[i].id <= NUMPIN - 1)
        dht22[i].id = (uint8_t)(dht22[i].id + 1);
      idm_shift_atomic(dht22[i].actup, sizeof(dht22[i].actup),
                       idm_shift_action, "onewire.ini dht22 actup", i);
      idm_shift_atomic(dht22[i].actlow, sizeof(dht22[i].actlow),
                       idm_shift_action, "onewire.ini dht22 actlow", i);
      idm_shift_atomic(dht22[i].actuh, sizeof(dht22[i].actuh),
                       idm_shift_action, "onewire.ini dht22 actuh", i);
      idm_shift_atomic(dht22[i].actlh, sizeof(dht22[i].actlh),
                       idm_shift_action, "onewire.ini dht22 actlh", i);
    }
  }
}

static void idm_shift_cron(void) {
  for (int i = 0; i < NUMTASK; i++)
    idm_shift_atomic(dbCrontxt[i].activ, sizeof(dbCrontxt[i].activ),
                     idm_shift_action, "cron.ini activ", i);
}

static void idm_shift_settings(void) {
  idm_shift_atomic(SetSettings.srise_pins, sizeof(SetSettings.srise_pins),
                   idm_shift_sunset, "settings.ini srise_pins", -1);
  idm_shift_atomic(SetSettings.sset_pins, sizeof(SetSettings.sset_pins),
                   idm_shift_sunset, "settings.ini sset_pins", -1);
  for (int i = 0; i < NUMCOND; i++)
    idm_shift_atomic(SetSettings.conds[i], sizeof(SetSettings.conds[i]),
                     idm_shift_expr, "settings.ini cond", i);
}

static void idm_shift_pid(void) {
  for (int i = 0; i < PID_MAX_SLOTS; i++) {
    if (PidConf[i].pwm_pin_id >= 1 && PidConf[i].pwm_pin_id <= NUMPIN - 1)
      PidConf[i].pwm_pin_id = (uint8_t)(PidConf[i].pwm_pin_id + 1);
    if (PidConf[i].sensor_pin_id >= 1 &&
        PidConf[i].sensor_pin_id <= NUMPIN - 1)
      PidConf[i].sensor_pin_id = (uint8_t)(PidConf[i].sensor_pin_id + 1);
  }
}

static int g_pins_idver = 1;
static int g_cron_idver = 1;
static int g_ow_idver = 1;

// Функция включает тактирование на указанном порту.
// Обёртка над checkPortClockStatus() для обратной совместимости (char* → GPIO_TypeDef*).
int enablePort(char *portName) {
  static const struct { char letter; GPIO_TypeDef *port; } map[] = {
    {'A', GPIOA}, {'B', GPIOB}, {'C', GPIOC}, {'D', GPIOD},
    {'E', GPIOE}, {'F', GPIOF}, {'G', GPIOG}, {'H', GPIOH},
    {'I', GPIOI},
#ifdef GPIOJ
    {'J', GPIOJ},
#endif
#ifdef GPIOK
    {'K', GPIOK},
#endif
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    if (*portName == map[i].letter) {
      checkPortClockStatus(map[i].port);
      return 1;
    }
  }
  printf("Invalid port '%s'!\n", portName);
  return 0;
}

// Функция для проверки, включено ли тактирование порта
// void checkPortClockStatus(char *portName, int isClockEnabled) {
//    if (isClockEnabled) {
//        printf("port '%s' is ON!\n", portName);
//    } else {
//        printf("port '%s' is OFF!\n", portName);
//        enablePort(portName); // Подаем тактирование на не активный порт.
//        printf("port '%s' is ON!\n", portName);
//    }
//}
/*******************************************************************************************************************/

// Когда создаем новый "settings.ini" файл или когда сохраняем форму в файл
// "setings.ini"
static void writeField(FIL *file, char *buffer, const char *name, const char *format, ...) {
  va_list args;
  UINT bytesWritten;
  va_start(args, format);
  // Write field name
  snprintf(buffer, JSON_BUF_SIZE, "\"%s\":", name);
  f_write(file, buffer, strlen(buffer), &bytesWritten);
  // Write field value
  vsnprintf(buffer, JSON_BUF_SIZE, format, args);
  f_write(file, buffer, strlen(buffer), &bytesWritten);
  va_end(args);
  // Write comma
  f_write(file, ",", 1, &bytesWritten);
}

void SetSettingsConfig() {
  //    FRESULT fresult;
  UINT bytesWritten;
  char buffer[JSON_BUF_SIZE];

  if (f_open(&USBHFile, (const TCHAR *)"settings.ini",
             FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    return;
  }
  // Write opening bracket
  f_write(&USBHFile, "{", 1, &bytesWritten);
  writeField(&USBHFile, buffer, "idver", "%d", CONFIG_ID_VERSION);
  // Write string fields
  writeField(&USBHFile, buffer, "adm_name", "\"%s\"", SetSettings.adm_name);
  writeField(&USBHFile, buffer, "adm_pswd", "\"%s\"", SetSettings.adm_pswd);
  writeField(&USBHFile, buffer, "token", "\"%s\"", SetSettings.token);
  writeField(&USBHFile, buffer, "lang", "\"%s\"", SetSettings.lang);

  writeField(&USBHFile, buffer, "numline", "%d", SetSettings.numline);
  writeField(&USBHFile, buffer, "pidline", "%d", SetSettings.pidline);
  writeField(&USBHFile, buffer, "timezone", "%f", SetSettings.timezone);
  writeField(&USBHFile, buffer, "lat_de", "%f", SetSettings.lat_de);
  writeField(&USBHFile, buffer, "lon_de", "%f", SetSettings.lon_de);
  writeField(&USBHFile, buffer, "onsunrise", "%hd", SetSettings.onsunrise);
  writeField(&USBHFile, buffer, "onsunset", "%hd", SetSettings.onsunset);

  if (strlen(SetSettings.dlength) > 0 && strlen(SetSettings.dlength) <= 6) {
    writeField(&USBHFile, buffer, "dlength", "\"%s\"", SetSettings.dlength);
  } else {
    writeField(&USBHFile, buffer, "dlength", "\"n/a\"");
  }
  writeField(&USBHFile, buffer, "sunrise", "\"%s\"", SetSettings.sunrise);
  writeField(&USBHFile, buffer, "sunset", "\"%s\"", SetSettings.sunset);
  writeField(&USBHFile, buffer, "srise_pins", "\"%s\"", SetSettings.srise_pins);
  writeField(&USBHFile, buffer, "sset_pins", "\"%s\"", SetSettings.sset_pins);

  writeField(&USBHFile, buffer, "ip1_sntp0", "%d", SetSettings.ip1_sntp0);
  writeField(&USBHFile, buffer, "ip1_sntp1", "%d", SetSettings.ip1_sntp1);
  writeField(&USBHFile, buffer, "ip1_sntp2", "%d", SetSettings.ip1_sntp2);
  writeField(&USBHFile, buffer, "ip1_sntp3", "%d", SetSettings.ip1_sntp3);

  writeField(&USBHFile, buffer, "ip2_sntp0", "%d", SetSettings.ip2_sntp0);
  writeField(&USBHFile, buffer, "ip2_sntp1", "%d", SetSettings.ip2_sntp1);
  writeField(&USBHFile, buffer, "ip2_sntp2", "%d", SetSettings.ip2_sntp2);
  writeField(&USBHFile, buffer, "ip2_sntp3", "%d", SetSettings.ip2_sntp3);

  writeField(&USBHFile, buffer, "ip3_sntp0", "%d", SetSettings.ip3_sntp0);
  writeField(&USBHFile, buffer, "ip3_sntp1", "%d", SetSettings.ip3_sntp1);
  writeField(&USBHFile, buffer, "ip3_sntp2", "%d", SetSettings.ip3_sntp2);
  writeField(&USBHFile, buffer, "ip3_sntp3", "%d", SetSettings.ip3_sntp3);

  writeField(&USBHFile, buffer, "check_mqtt", "%d", SetSettings.check_mqtt);
  writeField(&USBHFile, buffer, "mqtt_prt", "%d", SetSettings.mqtt_prt);
  writeField(&USBHFile, buffer, "mqtt_clt", "\"%s\"", SetSettings.mqtt_clt);
  writeField(&USBHFile, buffer, "mqtt_usr", "\"%s\"", SetSettings.mqtt_usr);
  writeField(&USBHFile, buffer, "mqtt_pswd", "\"%s\"", SetSettings.mqtt_pswd);
  writeField(&USBHFile, buffer, "txmqttop", "\"%s\"", SetSettings.txmqttop);
  writeField(&USBHFile, buffer, "rxmqttop", "\"%s\"", SetSettings.rxmqttop);
  writeField(&USBHFile, buffer, "rxzbtop", "\"%s\"", SetSettings.rxzbtop);

  writeField(&USBHFile, buffer, "mqtt_hst", "\"%s\"", SetSettings.mqtt_hst);

  writeField(&USBHFile, buffer, "check_mqtt_srv", "%d", SetSettings.check_mqtt_srv);
  writeField(&USBHFile, buffer, "mqtt_srv_prt", "%d", SetSettings.mqtt_srv_prt);
  writeField(&USBHFile, buffer, "mqtt_srv_maxcli", "%d", SetSettings.mqtt_srv_maxcli);
  writeField(&USBHFile, buffer, "mqtt_srv_usr", "\"%s\"", SetSettings.mqtt_srv_usr);
  writeField(&USBHFile, buffer, "mqtt_srv_pswd", "\"%s\"", SetSettings.mqtt_srv_pswd);
  writeField(&USBHFile, buffer, "check_ha_disc", "%d", SetSettings.check_ha_disc);
  writeField(&USBHFile, buffer, "ha_prefix", "\"%s\"", SetSettings.ha_prefix);
  writeField(&USBHFile, buffer, "zb_mode", "%d", SetSettings.zb_mode);
  writeField(&USBHFile, buffer, "crd_en", "%d", SetSettings.crd_en);
  writeField(&USBHFile, buffer, "crd_type", "%d", SetSettings.crd_type);
  writeField(&USBHFile, buffer, "wd_en", "%d", SetSettings.wd_en);
  writeField(&USBHFile, buffer, "crd_port", "%d", SetSettings.crd_port);
  writeField(&USBHFile, buffer, "ha_port", "%d", SetSettings.ha_port);
  writeField(&USBHFile, buffer, "crd_host", "\"%s\"", SetSettings.crd_host);
  writeField(&USBHFile, buffer, "crd_adapter", "\"%s\"", SetSettings.crd_adapter);
  writeField(&USBHFile, buffer, "crd_serial", "\"%s\"", SetSettings.crd_serial);
  writeField(&USBHFile, buffer, "ha_host", "\"%s\"", SetSettings.ha_host);

  writeField(&USBHFile, buffer, "check_ip", "%d", SetSettings.check_ip);
  writeField(&USBHFile, buffer, "ip_addr0", "%d", SetSettings.ip_addr0);
  writeField(&USBHFile, buffer, "ip_addr1", "%d", SetSettings.ip_addr1);
  writeField(&USBHFile, buffer, "ip_addr2", "%d", SetSettings.ip_addr2);
  writeField(&USBHFile, buffer, "ip_addr3", "%d", SetSettings.ip_addr3);

  writeField(&USBHFile, buffer, "sb_mask0", "%d", SetSettings.sb_mask0);
  writeField(&USBHFile, buffer, "sb_mask1", "%d", SetSettings.sb_mask1);
  writeField(&USBHFile, buffer, "sb_mask2", "%d", SetSettings.sb_mask2);
  writeField(&USBHFile, buffer, "sb_mask3", "%d", SetSettings.sb_mask3);

  writeField(&USBHFile, buffer, "gateway0", "%d", SetSettings.gateway0);
  writeField(&USBHFile, buffer, "gateway1", "%d", SetSettings.gateway1);
  writeField(&USBHFile, buffer, "gateway2", "%d", SetSettings.gateway2);
  writeField(&USBHFile, buffer, "gateway3", "%d", SetSettings.gateway3);

  writeField(&USBHFile, buffer, "sim800l", "%d", SetSettings.sim800l);

  writeField(&USBHFile, buffer, "sec", "%d", SetSettings.sec);
  writeField(&USBHFile, buffer, "min", "%d", SetSettings.min);
  writeField(&USBHFile, buffer, "hour", "%d", SetSettings.hour);
  writeField(&USBHFile, buffer, "mday", "%d", SetSettings.mday);
  writeField(&USBHFile, buffer, "mon", "%d", SetSettings.mon);
  writeField(&USBHFile, buffer, "year", "%d", SetSettings.year);
  writeField(&USBHFile, buffer, "usehttps", "%d", SetSettings.usehttps);
  writeField(&USBHFile, buffer, "log_filter_mask", "%u", SetSettings.log_filter_mask);
  for (int ci = 0; ci < NUMCOND; ci++) {
    char cname[8];
    snprintf(cname, sizeof(cname), "cond%d", ci + 1);
    writeField(&USBHFile, buffer, cname, "\"%s\"", SetSettings.conds[ci]);
  }

  snprintf(buffer, JSON_BUF_SIZE, "\"tel\":\"%s\"", SetSettings.tel);
  //    printf("+++Real size of SetSettings: %u bytes & SetSettings.usehttps =
  //    %d\r\n", sizeof(struct dbSettings), SetSettings.usehttps);
  f_write(&USBHFile, buffer, strlen(buffer), &bytesWritten);
  // Write closing bracket
  f_write(&USBHFile, "}", 1, &bytesWritten);
  // Close file
  f_close(&USBHFile);
}
// Первый запуск если "settings.ini" не существует, создаем его и записываем
// данные.
/* Значения по умолчанию ТОЛЬКО в RAM (без обращения к диску). Вызывается
 * из деградированного режима (флешка отсутствует при старте / FSERR),
 * что бы веб-сервер и сеть имели рабочие логин, язык, время и сеть.
 * StartSettingsConfig() завершает запись файла этим же вызовом. */
void SetSettingsRamDefaults(void) {
  strcpy(SetSettings.lang, LANG);
  strcpy(SetSettings.adm_name, ADM_NAME);
  strcpy(SetSettings.adm_pswd, ADM_PASS);
  SetSettings.timezone = TIMEZONE;
  SetSettings.check_ip = CHECK_IP;
  SetSettings.check_mqtt = CHECK_MQTT;
  SetSettings.mqtt_prt = MQTT_PRT;
  SetSettings.check_ha_disc = CHECK_HA_DISC;
  strcpy(SetSettings.ha_prefix, HA_PREFIX);
  SetSettings.zb_mode = ZB_MODE;
  SetSettings.crd_port = CRD_PORT;
  SetSettings.ha_port = HA_PORT;
  SetSettings.check_mqtt_srv = CHECK_MQTT_SRV;
  SetSettings.mqtt_srv_prt = MQTT_SRV_PRT;
  SetSettings.mqtt_srv_maxcli = MQTT_SRV_MAXCLI;
  strcpy(SetSettings.mqtt_srv_usr, MQTT_SRV_USR);
  strcpy(SetSettings.mqtt_srv_pswd, MQTT_SRV_PSWD);
  SetSettings.usehttps = CHECK_USEHTTPS;
}

void StartSettingsConfig() {
  UINT bytesWritten;
  char buffer[JSON_BUF_SIZE];

  if (f_open(&USBHFile, (const TCHAR *)"settings.ini",
             FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    return;
  }

  // Write opening bracket
  f_write(&USBHFile, "{", 1, &bytesWritten);
  writeField(&USBHFile, buffer, "idver", "%d", CONFIG_ID_VERSION);

  // Write default string fields
  writeField(&USBHFile, buffer, "adm_name", "\"%s\"", ADM_NAME);
  writeField(&USBHFile, buffer, "adm_pswd", "\"%s\"", ADM_PASS);
  writeField(&USBHFile, buffer, "token", "\"\"");
  writeField(&USBHFile, buffer, "lang", "\"%s\"", LANG);

  // Write numeric fields
  writeField(&USBHFile, buffer, "timezone", "%d", TIMEZONE);
  writeField(&USBHFile, buffer, "lon_de", "%d", 0);
  writeField(&USBHFile, buffer, "lat_de", "%d", 0);

  // Write empty string fields
  writeField(&USBHFile, buffer, "sunrise", "\"\"");
  writeField(&USBHFile, buffer, "sunset", "\"\"");
  writeField(&USBHFile, buffer, "srise_pins", "\"\"");
  writeField(&USBHFile, buffer, "sset_pins", "\"\"");
  writeField(&USBHFile, buffer, "dlength", "\"\"");

  // Write additional boolean fields
  writeField(&USBHFile, buffer, "onsunrise", "%d", 0);
  writeField(&USBHFile, buffer, "onsunset", "%d", 0);

  // Write SNTP IP addresses
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 4; j++) {
      writeField(&USBHFile, buffer, "ip%d_sntp%d", "%d", i + 1, j, 0);
    }
  }

  // Write MQTT settings
  writeField(&USBHFile, buffer, "check_mqtt", "%d", CHECK_MQTT);
  writeField(&USBHFile, buffer, "mqtt_prt", "%d", MQTT_PRT);
  writeField(&USBHFile, buffer, "mqtt_qos", "%d", MQTT_QOS);
  writeField(&USBHFile, buffer, "mqtt_clt", "\"\"");
  writeField(&USBHFile, buffer, "mqtt_usr", "\"\"");
  writeField(&USBHFile, buffer, "mqtt_pswd", "\"\"");
  writeField(&USBHFile, buffer, "txmqttop", "\"%s\"", MQTT_TPC);
  writeField(&USBHFile, buffer, "rxmqttop", "\"\"");
  writeField(&USBHFile, buffer, "rxzbtop", "\"%s\"", RXZBTOP);

  writeField(&USBHFile, buffer, "mqtt_hst", "\"192.168.1.100\"");

  // Write MQTT Server settings
  writeField(&USBHFile, buffer, "check_mqtt_srv", "%d", CHECK_MQTT_SRV);
  writeField(&USBHFile, buffer, "mqtt_srv_prt", "%d", MQTT_SRV_PRT);
  writeField(&USBHFile, buffer, "mqtt_srv_maxcli", "%d", MQTT_SRV_MAXCLI);
  writeField(&USBHFile, buffer, "mqtt_srv_usr", "\"%s\"", MQTT_SRV_USR);
  writeField(&USBHFile, buffer, "mqtt_srv_pswd", "\"%s\"", MQTT_SRV_PSWD);
  writeField(&USBHFile, buffer, "check_ha_disc", "%d", CHECK_HA_DISC);
  writeField(&USBHFile, buffer, "ha_prefix", "\"%s\"", HA_PREFIX);
  writeField(&USBHFile, buffer, "zb_mode", "%d", ZB_MODE);
  writeField(&USBHFile, buffer, "crd_en", "%d", 0);
  writeField(&USBHFile, buffer, "crd_type", "%d", 0);
  writeField(&USBHFile, buffer, "wd_en", "%d", 0);
  writeField(&USBHFile, buffer, "crd_port", "%d", CRD_PORT);
  writeField(&USBHFile, buffer, "ha_port", "%d", HA_PORT);
  writeField(&USBHFile, buffer, "crd_host", "\"\"");
  writeField(&USBHFile, buffer, "crd_adapter", "\"\"");
  writeField(&USBHFile, buffer, "crd_serial", "\"\"");
  writeField(&USBHFile, buffer, "ha_host", "\"\"");

  // Write IP settings
  writeField(&USBHFile, buffer, "check_ip", "%d", CHECK_IP);

  //    // Write IP address
  //    writeField(&USBHFile, buffer, "ip_addr0", "%d", IP_ADDR0);
  //    writeField(&USBHFile, buffer, "ip_addr1", "%d", IP_ADDR1);
  //    writeField(&USBHFile, buffer, "ip_addr2", "%d", IP_ADDR2);
  //    writeField(&USBHFile, buffer, "ip_addr3", "%d", IP_ADDR3);
  //
  //    // Write subnet mask
  //    writeField(&USBHFile, buffer, "sb_mask0", "%d", SB_MASK0);
  //    writeField(&USBHFile, buffer, "sb_mask1", "%d", SB_MASK1);
  //    writeField(&USBHFile, buffer, "sb_mask2", "%d", SB_MASK2);
  //    writeField(&USBHFile, buffer, "sb_mask3", "%d", SB_MASK3);
  //
  //    // Write gateway
  //    writeField(&USBHFile, buffer, "gateway0", "%d", GATEWAY0);
  //    writeField(&USBHFile, buffer, "gateway1", "%d", GATEWAY1);
  //    writeField(&USBHFile, buffer, "gateway2", "%d", GATEWAY2);
  //    writeField(&USBHFile, buffer, "gateway3", "%d", GATEWAY3);

  // Write MAC address (last field, no comma needed for the last one)
  for (int i = 0; i < 5; i++) {
    writeField(&USBHFile, buffer, "macaddr%d", "%d", i, 0);
  }
  // Write default log filter mask (0x7FF = all categories enabled)
  writeField(&USBHFile, buffer, "log_filter_mask", "%d", 0x7FF);

  // Write the last MAC address field without comma
  snprintf(buffer, JSON_BUF_SIZE, "\"macaddr5\":%d", 0);
  f_write(&USBHFile, buffer, strlen(buffer), &bytesWritten);

  // Write closing bracket
  f_write(&USBHFile, "}", 1, &bytesWritten);

  // Close file
  f_close(&USBHFile);

  // Copy default values to SetSettings structure
  SetSettingsRamDefaults();
}
// Если "settings.ini" существует, открываем его...
void GetSettingsConfig() {
  FILINFO finfo;
  FRESULT fresult;
  UINT bytesRead;
  char key[64] = {0};
  char value[168] = {0}; /* >= длины srise_pins/sset_pins в UI (134) и условий */
  size_t keyPos = 0, valuePos = 0;
  bool inString = false;
  bool isKey = true;
  char *trimmed_key;
  char *end;
  short old_mqtt_hst0 = 0, old_mqtt_hst1 = 0, old_mqtt_hst2 = 0, old_mqtt_hst3 = 0; // for migration from old format
  //	bool startValue = false;
  //	printf("\r\n=== Starting GetSetingsConfig() ===\r\n");
  fresult = f_stat("settings.ini", &finfo);
  if (fresult != FR_OK) {
    printf("ERROR: settings.ini file not found!\r\n");
    return;
  }
  printf("settings.ini has size: %lu bytes\r\n", finfo.fsize);
  if (f_open(&USBHFile, "settings.ini", FA_READ) != FR_OK) {
    printf("ERROR: Cannot open settings.ini!\r\n");
    return;
  }
  //	printf("File opened successfully\r\n");
  memset(&SetSettings, 0, sizeof(SetSettings)); // обнуляем структуру
  int settings_idver = 1;
  // Дефолты ДО парсинга: если ключ отсутствует в старом settings.ini — остаются дефолты
  SetSettings.check_ha_disc = CHECK_HA_DISC;
  strcpy(SetSettings.ha_prefix, HA_PREFIX);
  SetSettings.zb_mode = ZB_MODE;
  SetSettings.crd_port = CRD_PORT;
  SetSettings.ha_port = HA_PORT;
  SetSettings.check_mqtt_srv = CHECK_MQTT_SRV;
  SetSettings.mqtt_srv_prt = MQTT_SRV_PRT;
  SetSettings.mqtt_srv_maxcli = MQTT_SRV_MAXCLI;
  strcpy(SetSettings.mqtt_srv_usr, MQTT_SRV_USR);
  strcpy(SetSettings.mqtt_srv_pswd, MQTT_SRV_PSWD);

  while ((fresult = f_read(&USBHFile, &currentChar, 1, &bytesRead)) == FR_OK &&
         bytesRead > 0) {
    if (currentChar == '"') {
      inString = !inString; // Переключаем состояние внутри строки
      if (!inString) {      // Выход из строки
        if (isKey) {
          key[keyPos] = '\0';
          isKey = false;
          valuePos = 0;
        } else {
          value[valuePos] = '\0';
          goto process_key_value;
        }
      }
      continue;
    }
    if (currentChar == ':' && !inString) {
      if (!isKey) { // Если это числовое значение
        valuePos = 0;
      }
      continue;
    }
    // Обработка числовых значений
    if (!inString && !isKey &&
        (currentChar == ',' || currentChar == '\n' || currentChar == '}')) {
      if (valuePos > 0) {
        value[valuePos] = '\0';
        goto process_key_value;
      }
      continue;
    }
    // Пропускаем пробельные символы вне строк
    if (!inString &&
        (currentChar == ' ' || currentChar == '\t' || currentChar == '\r')) {
      continue;
    }
    // Записываем символы
    if (inString ||
        (!inString && !isKey &&
         (isdigit(currentChar) || currentChar == '-' || currentChar == '.'))) {
      if (isKey) {
        if (keyPos < sizeof(key) - 1) key[keyPos++] = currentChar;
      } else {
        if (valuePos < sizeof(value) - 1) value[valuePos++] = currentChar;
      }
    }
    continue;

  process_key_value:
    // Очистка пробелов в начале и конце ключа
    trimmed_key = key;
    while (*trimmed_key == ' ')
      trimmed_key++;
    /* A2 fix: пустой ключ → strlen=0 → end уходит перед буфером → UB */
    if (*trimmed_key == '\0') {
      keyPos = 0;
      valuePos = 0;
      isKey = true;
      continue;
    }
    end = trimmed_key + strlen(trimmed_key) - 1;
    while (end > trimmed_key && *end == ' ')
      end--;
    *(end + 1) = '\0';
    // Обработка пары ключ-значение для строковых значений
    if (strcmp(key, "adm_name") == 0) {
      strncpy(SetSettings.adm_name, value, sizeof(SetSettings.adm_name) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "adm_pswd") == 0) {
      strncpy(SetSettings.adm_pswd, value, sizeof(SetSettings.adm_pswd) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "token") == 0) {
      strncpy(SetSettings.token, value, sizeof(SetSettings.token) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "lang") == 0) {
      strncpy(SetSettings.lang, value, sizeof(SetSettings.lang) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "dlength") == 0) {
      strncpy(SetSettings.dlength, value, sizeof(SetSettings.dlength) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sunrise") == 0) {
      strncpy(SetSettings.sunrise, value, sizeof(SetSettings.sunrise) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sunset") == 0) {
      strncpy(SetSettings.sunset, value, sizeof(SetSettings.sunset) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "srise_pins") == 0) {
      strncpy(SetSettings.srise_pins, value,
              sizeof(SetSettings.srise_pins) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sset_pins") == 0) {
      strncpy(SetSettings.sset_pins, value, sizeof(SetSettings.sset_pins) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "mqtt_clt") == 0) {
      strncpy(SetSettings.mqtt_clt, value, sizeof(SetSettings.mqtt_clt) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "mqtt_usr") == 0) {
      strncpy(SetSettings.mqtt_usr, value, sizeof(SetSettings.mqtt_usr) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "mqtt_pswd") == 0) {
      strncpy(SetSettings.mqtt_pswd, value, sizeof(SetSettings.mqtt_pswd) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "txmqttop") == 0) {
      strncpy(SetSettings.txmqttop, value, sizeof(SetSettings.txmqttop) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "rxmqttop") == 0) {
      strncpy(SetSettings.rxmqttop, value, sizeof(SetSettings.rxmqttop) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "rxzbtop") == 0) {
      strncpy(SetSettings.rxzbtop, value, sizeof(SetSettings.rxzbtop) - 1);
    } else if (strcmp(key, "mqtt_hst") == 0) {
      strncpy(SetSettings.mqtt_hst, value, sizeof(SetSettings.mqtt_hst) - 1);
    } else if (strcmp(key, "mqtt_srv_usr") == 0) {
      strncpy(SetSettings.mqtt_srv_usr, value, sizeof(SetSettings.mqtt_srv_usr) - 1);
    } else if (strcmp(key, "ha_prefix") == 0) {
      strncpy(SetSettings.ha_prefix, value, sizeof(SetSettings.ha_prefix) - 1);
    } else if (strcmp(key, "mqtt_srv_pswd") == 0) {
      strncpy(SetSettings.mqtt_srv_pswd, value, sizeof(SetSettings.mqtt_srv_pswd) - 1);
    } else if (strcmp(key, "crd_host") == 0 || strcmp(key, "slzb_host") == 0) {
      strncpy(SetSettings.crd_host, value, sizeof(SetSettings.crd_host) - 1);
    } else if (strcmp(key, "crd_adapter") == 0) {
      strncpy(SetSettings.crd_adapter, value, sizeof(SetSettings.crd_adapter) - 1);
    } else if (strcmp(key, "crd_serial") == 0) {
      strncpy(SetSettings.crd_serial, value, sizeof(SetSettings.crd_serial) - 1);
    } else if (strcmp(key, "ha_host") == 0) {
      strncpy(SetSettings.ha_host, value, sizeof(SetSettings.ha_host) - 1);
    } else if (strcmp(key, "tel") == 0) {
      strncpy(SetSettings.tel, value, sizeof(SetSettings.tel) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "fullmoon") == 0) {
      strncpy(SetSettings.fullmoon, value, sizeof(SetSettings.fullmoon) - 1);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    }
    // Обработка пары ключ-значение для числовых значений
    if (strcmp(key, "idver") == 0) {
      settings_idver = atoi(value);
    } else if (strcmp(key, "numline") == 0) {
      SetSettings.numline = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "pidline") == 0) {
      SetSettings.pidline = atoi(value);
    } else if (strcmp(key, "timezone") == 0) {
      SetSettings.timezone = atof(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "lat_de") == 0) {
      SetSettings.lat_de = atof(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "lon_de") == 0) {
      SetSettings.lon_de = atof(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "check_mqtt") == 0) {
      SetSettings.check_mqtt = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "mqtt_prt") == 0) {
      SetSettings.mqtt_prt = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "check_mqtt_srv") == 0) {
      SetSettings.check_mqtt_srv = atoi(value);
    } else if (strcmp(key, "mqtt_srv_prt") == 0) {
      SetSettings.mqtt_srv_prt = atoi(value);
    } else if (strcmp(key, "mqtt_srv_maxcli") == 0) {
      SetSettings.mqtt_srv_maxcli = (uint8_t)atoi(value);
    } else if (strcmp(key, "check_ha_disc") == 0) {
      SetSettings.check_ha_disc = (short)atoi(value);
    } else if (strcmp(key, "zb_mode") == 0) {
      SetSettings.zb_mode = (short)atoi(value);
    } else if (strcmp(key, "crd_en") == 0) {
      SetSettings.crd_en = (short)atoi(value);
    } else if (strcmp(key, "crd_type") == 0) {
      SetSettings.crd_type = (short)atoi(value);
    } else if (strcmp(key, "wd_en") == 0) {
      SetSettings.wd_en = (short)atoi(value);
    } else if (strcmp(key, "crd_port") == 0) {
      SetSettings.crd_port = atoi(value);
    } else if (strcmp(key, "ha_port") == 0) {
      SetSettings.ha_port = atoi(value);
    } else if (strcmp(key, "check_ip") == 0) {
      SetSettings.check_ip = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sim800l") == 0) {
      SetSettings.sim800l = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sec") == 0) {
      SetSettings.sec = atoi(value);
      //		    printf("Found key: %s, value: %s\r\n", key, value);
    } else if (strcmp(key, "min") == 0) {
      SetSettings.min = atoi(value);
      //		    printf("Found key: %s, value: %s\r\n", key, value);
    } else if (strcmp(key, "hour") == 0) {
      SetSettings.hour = atoi(value);
      //		    printf("Found key: %s, value: %s\r\n", key, value);
    } else if (strcmp(key, "mday") == 0) {
      SetSettings.mday = atoi(value);
      //		    printf("Found key: %s, value: %s\r\n", key, value);
    } else if (strcmp(key, "mon") == 0) {
      SetSettings.mon = atoi(value);
      //		    printf("Found key: %s, value: %s\r\n", key, value);
    } else if (strcmp(key, "year") == 0) {
      SetSettings.year = atoi(value);
      //		    printf("Found key: %s, value: %s\r\n", key, value);
    } else if (strcmp(key, "ip_addr0") == 0) {
      SetSettings.ip_addr0 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip_addr1") == 0) {
      SetSettings.ip_addr1 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip_addr2") == 0) {
      SetSettings.ip_addr2 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip_addr3") == 0) {
      SetSettings.ip_addr3 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sb_mask0") == 0) {
      SetSettings.sb_mask0 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sb_mask1") == 0) {
      SetSettings.sb_mask1 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sb_mask2") == 0) {
      SetSettings.sb_mask2 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "sb_mask3") == 0) {
      SetSettings.sb_mask3 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "gateway0") == 0) {
      SetSettings.gateway0 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "gateway1") == 0) {
      SetSettings.gateway1 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "gateway2") == 0) {
      SetSettings.gateway2 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "gateway3") == 0) {
      SetSettings.gateway3 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "mqtt_hst0") == 0) {
      old_mqtt_hst0 = atoi(value);
    } else if (strcmp(key, "mqtt_hst1") == 0) {
      old_mqtt_hst1 = atoi(value);
    } else if (strcmp(key, "mqtt_hst2") == 0) {
      old_mqtt_hst2 = atoi(value);
    } else if (strcmp(key, "mqtt_hst3") == 0) {
      old_mqtt_hst3 = atoi(value);
    } else if (strcmp(key, "onsunrise") == 0) {
      SetSettings.onsunrise = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "onsunset") == 0) {
      SetSettings.onsunset = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "monflg") == 0) {
      SetSettings.monflg = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip1_sntp0") == 0) {
      SetSettings.ip1_sntp0 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip1_sntp1") == 0) {
      SetSettings.ip1_sntp1 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip1_sntp2") == 0) {
      SetSettings.ip1_sntp2 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip1_sntp3") == 0) {
      SetSettings.ip1_sntp3 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip2_sntp0") == 0) {
      SetSettings.ip2_sntp0 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip2_sntp1") == 0) {
      SetSettings.ip2_sntp1 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip2_sntp2") == 0) {
      SetSettings.ip2_sntp2 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip2_sntp3") == 0) {
      SetSettings.ip2_sntp3 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip3_sntp0") == 0) {
      SetSettings.ip3_sntp0 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip3_sntp1") == 0) {
      SetSettings.ip3_sntp1 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip3_sntp2") == 0) {
      SetSettings.ip3_sntp2 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "ip3_sntp3") == 0) {
      SetSettings.ip3_sntp3 = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "usehttps") == 0) {
      SetSettings.usehttps = atoi(value);
      //			printf("Found key: %s, value: %s\r\n", key,
      // value);
    } else if (strcmp(key, "log_filter_mask") == 0) {
      SetSettings.log_filter_mask = strtoul(value, NULL, 10);
      g_log_filter_from_file = true; // Маска была явно прочитана из файла
    } else if (strncmp(key, "cond", 4) == 0 && key[4] >= '1' && key[4] <= '9' &&
               (key[5] == '\0' ||
                (key[5] >= '0' && key[5] <= '2' && key[6] == '\0'))) {
      /* Библиотека условий: cond1..cond12 (не более NUMCOND) */
      int ci = atoi(key + 4) - 1;
      if (ci >= 0 && ci < NUMCOND) {
        strncpy(SetSettings.conds[ci], value, sizeof(SetSettings.conds[ci]) - 1);
        SetSettings.conds[ci][sizeof(SetSettings.conds[ci]) - 1] = '\0';
      }
    }
    keyPos = 0;
    valuePos = 0;
    isKey = true;
    //		startValue = false;
  }

  // Migration from old mqtt_hst0..3 octet format to new mqtt_hst string
  if (SetSettings.mqtt_hst[0] == '\0' && old_mqtt_hst0 != 0) {
    snprintf(SetSettings.mqtt_hst, sizeof(SetSettings.mqtt_hst),
             "%d.%d.%d.%d", old_mqtt_hst0, old_mqtt_hst1,
             old_mqtt_hst2, old_mqtt_hst3);
    printf("MQTT host migrated from old format: %s\r\n", SetSettings.mqtt_hst);
  }

  if (fresult != FR_OK) {
    printf("ERROR: Read failed!\r\n");
  }

  f_close(&USBHFile);
  if (settings_idver < CONFIG_ID_VERSION) {
    idm_shift_settings();
    printf("[MIGRATE] settings.ini IDs shifted to v%d\r\n", CONFIG_ID_VERSION);
  }
  //	printf("File closed\r\n");
  //	printf("=== GetSetingsConfig() complete ===\r\n");
}

// Если файл "cron.ini" существует, открываем для чтения.
void GetCronConfig() {
  FILINFO finfo;
  FRESULT fresult;
  UINT bytesRead;
  char key[64] = {0};
  char value[256] = {0};
  size_t keyPos = 0, valuePos = 0;
  bool inString = false;
  bool isKey = true;
  char *trimmed_key;
  char *end;
  int currentIndex = 0;
  bool recordComplete = false;
  //    printf("Starting GetCronConfig()\r\n");
  fresult = f_stat("cron.ini", &finfo);
  if (fresult != FR_OK) {
    printf("ERROR: cron.ini file not found!\r\n");
    return;
  }
  //    printf("File size: %lu bytes\r\n", finfo.fsize);
  if (f_open(&USBHFile, "cron.ini", FA_READ) != FR_OK) {
    printf("ERROR: Cannot open cron.ini!\r\n");
    return;
  }
  //    printf("File opened successfully\r\n");
  memset(dbCrontxt, 0, sizeof(dbCrontxt));
  g_cron_idver = 1;
  //    printf("Memory cleared\r\n");

  while ((fresult = f_read(&USBHFile, &currentChar, 1, &bytesRead)) == FR_OK &&
         bytesRead > 0 && currentIndex < NUMTASK) {
    if (currentChar == '"') {
      inString = !inString;
      if (!inString) {
        if (isKey) {
          key[keyPos] = '\0';
          isKey = false;
          valuePos = 0;
        } else {
          value[valuePos] = '\0';
          goto process_key_value;
        }
      }
      continue;
    }
    if (currentChar == ':' && !inString) {
      if (!isKey) {
        valuePos = 0;
      }
      continue;
    }
    if (!inString && !isKey &&
        (currentChar == ',' || currentChar == '\n' || currentChar == '}' ||
         currentChar == ']')) {
      if (valuePos > 0) {
        value[valuePos] = '\0';
        goto process_key_value;
      }
      if (currentChar == '}') {
        recordComplete = true;
      }
      continue;
    }
    if (!inString &&
        (currentChar == ' ' || currentChar == '\t' || currentChar == '\r' ||
         currentChar == '{' || currentChar == '[')) {
      continue;
    }
    if (inString) {
      if (isKey && keyPos < sizeof(key) - 1) {
        key[keyPos++] = currentChar;
      } else if (!isKey && valuePos < sizeof(value) - 1) {
        value[valuePos++] = currentChar;
      }
    } else if (!inString && !isKey &&
               (isdigit(currentChar) || currentChar == '-' ||
                currentChar == '.')) {
      if (valuePos < sizeof(value) - 1) {
        value[valuePos++] = currentChar;
      }
    }
    continue;
  process_key_value:
    trimmed_key = key;
    while (*trimmed_key == ' ')
      trimmed_key++;
    /* A2 fix: пустой ключ → strlen=0 → end уходит перед буфером → UB */
    if (*trimmed_key == '\0') {
      keyPos = 0;
      valuePos = 0;
      isKey = true;
      continue;
    }
    end = trimmed_key + strlen(trimmed_key) - 1;
    while (end > trimmed_key && *end == ' ')
      end--;
    *(end + 1) = '\0';
    if (strcmp(trimmed_key, "idver") == 0) {
      g_cron_idver = atoi(value);
    } else if (strcmp(trimmed_key, "info") == 0) {
      strncpy(dbCrontxt[currentIndex].info, value,
              sizeof(dbCrontxt[currentIndex].info) - 1);
      recordComplete = true;
    } else if (strcmp(trimmed_key, "cron") == 0) {
      strncpy(dbCrontxt[currentIndex].cron, value,
              sizeof(dbCrontxt[currentIndex].cron) - 1);
    } else if (strcmp(trimmed_key, "activ") == 0) {
      strncpy(dbCrontxt[currentIndex].activ, value,
              sizeof(dbCrontxt[currentIndex].activ) - 1);
    } else if (strcmp(trimmed_key, "ptime") == 0) {
      dbCrontxt[currentIndex].ptime = atoi(value);
    } else if (strcmp(trimmed_key, "onoff") == 0) {
      dbCrontxt[currentIndex].onoff = atoi(value);
    }

    if (recordComplete && currentIndex == 0) {
      //            printf("\r\n=== First Record Content ===\r\n");
      //            printf("cron: '%s'\r\n", dbCrontxt[0].cron);
      //            printf("activ: '%s'\r\n", dbCrontxt[0].activ);
      //            printf("ptime: %lu\r\n", dbCrontxt[0].ptime);
      //            printf("info: '%s'\r\n", dbCrontxt[0].info);
      //            printf("onoff: %d\r\n", dbCrontxt[0].onoff);
      //            printf("=========================\r\n\r\n");
    }
    if (recordComplete) {
      currentIndex++;
      recordComplete = false;
    }
    keyPos = 0;
    valuePos = 0;
    isKey = true;
  }
  //    printf("Read finished with result: %d\r\n", fresult);
  if (fresult != FR_OK) {
    printf("ERROR: Read failed with code: %d\r\n", fresult);
  }
  //    printf("Processed %d records\r\n", currentIndex);
  f_close(&USBHFile);
  if (g_cron_idver < CONFIG_ID_VERSION) {
    idm_shift_cron();
    printf("[MIGRATE] cron.ini IDs shifted to v%d\r\n", CONFIG_ID_VERSION);
  }
  //    printf("File closed\r\n");
  {
    extern volatile uint8_t g_cron_dirty[NUMTASK];
    extern volatile uint32_t g_ver_timers;
    extern void mark_slice_dirty(volatile uint32_t *ver);
    memset((void *)g_cron_dirty, 1, sizeof(g_cron_dirty));
    mark_slice_dirty(&g_ver_timers);
  }
}

// Создаем всегда новый файл "cron.ini" и записываем данные
void SetCronConfig() {
  UINT bytesWritten;
  char buffer[JSON_BUF_SIZE];

  if (f_open(&USBHFile, (const TCHAR *)"cron.ini",
             FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    return;
  }
  f_write(&USBHFile, "[", 1, &bytesWritten); // Write opening bracket for array
  for (int i = 0; i < NUMTASK; i++) {
    f_write(&USBHFile, "{", 1,
            &bytesWritten); // Write opening bracket for object
    if (i == 0)
      writeField(&USBHFile, buffer, "idver", "%d", CONFIG_ID_VERSION);
    writeField(&USBHFile, buffer, "cron", "\"%s\"", dbCrontxt[i].cron);
    writeField(&USBHFile, buffer, "activ", "\"%s\"", dbCrontxt[i].activ);
    writeField(&USBHFile, buffer, "ptime", "%d", 0);
    writeField(&USBHFile, buffer, "onoff", "%d", dbCrontxt[i].onoff);
    f_write(&USBHFile, ",", 1, &bytesWritten);
    snprintf(buffer, JSON_BUF_SIZE, "\"info\":\"%s\"", dbCrontxt[i].info);
    f_write(&USBHFile, buffer, strlen(buffer), &bytesWritten);
    // Write closing bracket for object
    if (i < NUMTASK - 1) {
      f_write(&USBHFile, "},", 2,
              &bytesWritten); // Add comma if not last object
    } else {
      f_write(&USBHFile, "}", 1, &bytesWritten); // No comma for last object
    }
  }
  f_write(&USBHFile, "]", 1, &bytesWritten); // Write closing bracket for array
  f_close(&USBHFile);
}

static void zbee_sanitize_str(char *s, size_t max_len) {
    for (size_t i = 0; i < max_len && s[i] != '\0'; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\' || ch < 0x20) {
            s[i] = '_';
        }
    }
}

void GetPinConfig() {
  UINT bytesRead;
  char key[32] = {0};
  char value[168] = {0}; /* >= макс. строки действия (125) + запас */
  int keyIndex = 0;
  int valueIndex = 0;
  int currentPin = 0;
  bool inObject = false;
  bool inQuotes = false;
  bool readingValue = false;

  if (f_open(&USBHFile, "pins.ini", FA_READ) != FR_OK) {
    return;
  }
  g_pins_idver = 1;

  // Find first '['
  do {
    f_read(&USBHFile, &currentChar, 1, &bytesRead);
    if (bytesRead == 0) {
      f_close(&USBHFile);
      return;
    }
  } while (currentChar != '[');

  while (currentPin < NUMPIN) {
    f_read(&USBHFile, &currentChar, 1, &bytesRead);
    if (bytesRead == 0)
      break;

    // Handle object boundaries
    if (currentChar == '{') {
      inObject = true;
      continue;
    }
    if (currentChar == '}') {
      // Обработка последней пары ключ-значение для текущего пина
      if (keyIndex > 0 && valueIndex > 0) {
        key[keyIndex] = '\0';
        value[valueIndex] = '\0';

        // Remove quotes from key
        if (key[0] == '"') {
          memmove(key, key + 1, strlen(key));
          key[strlen(key) - 1] = '\0';
        }

        // Встроенная обработка пар ключ-значение
        if (strcmp(key, "idver") == 0)
          g_pins_idver = atoi(value);
        else if (strcmp(key, "topin") == 0) {
          PinsConf[currentPin].topin = atoi(value);
          //                    printf("Processing pin with topin=%d at index
          //                    %d\n", PinsConf[currentPin].topin, currentPin);
        } else if (strcmp(key, "pwm") == 0)
          PinsConf[currentPin].pwm = atoi(value);
        else if (strcmp(key, "on") == 0)
          PinsConf[currentPin].on = atoi(value);
        else if (strcmp(key, "istate") == 0)
          PinsConf[currentPin].istate = atoi(value);
        else if (strcmp(key, "pwmfl") == 0)
          PinsConf[currentPin].pwm_flags = (uint8_t)(atoi(value) & 0x03);
        else if (strcmp(key, "dvalue") == 0)
          PinsConf[currentPin].dvalue = atoi(value);
        else if (strcmp(key, "ponr") == 0)
          PinsConf[currentPin].ponr = atoi(value);
        else if (strcmp(key, "ptype") == 0)
          PinsConf[currentPin].ptype = atoi(value);
        else if (strcmp(key, "encoderb") == 0)
          PinsConf[currentPin].encoderb = atoi(value);
        else if (strcmp(key, "encbpin") == 0)
          strncpy(PinsConf[currentPin].encbpin, value + 1,
                  sizeof(PinsConf[currentPin].encbpin) - 1);
        else if (strcmp(key, "hinter") == 0)
          PinsConf[currentPin].hinter = atoi(value);
        else if (strcmp(key, "repeat") == 0)
          PinsConf[currentPin].repeat = atoi(value);
        else if (strcmp(key, "rinter") == 0)
          PinsConf[currentPin].rinter = atoi(value);
        else if (strcmp(key, "dcinter") == 0)
          PinsConf[currentPin].dcinter = atoi(value);
        else if (strcmp(key, "sclick") == 0)
          strncpy(PinsConf[currentPin].sclick, value,
                  sizeof(PinsConf[currentPin].sclick) - 1);
        else if (strcmp(key, "dclick") == 0)
          strncpy(PinsConf[currentPin].dclick, value,
                  sizeof(PinsConf[currentPin].dclick) - 1);
        else if (strcmp(key, "lpress") == 0)
          strncpy(PinsConf[currentPin].lpress, value,
                  sizeof(PinsConf[currentPin].lpress) - 1);
        else if (strcmp(key, "pclick") == 0)
          PinsConf[currentPin].pclick = atoi(value);
        else if (strcmp(key, "info") == 0)
          strncpy(PinsConf[currentPin].info, value,
                  sizeof(PinsConf[currentPin].info) - 1);
        else if (strcmp(key, "onoff") == 0)
          PinsConf[currentPin].onoff = atoi(value);
        else if (strcmp(key, "event") == 0)
          PinsConf[currentPin].event = atoi(value);
        else if (strcmp(key, "act") == 0)
          PinsConf[currentPin].act = atoi(value);
        else if (strcmp(key, "parametr") == 0)
          PinsConf[currentPin].parametr = atoi(value);
        else if (strcmp(key, "timeout") == 0)
          PinsConf[currentPin].timeout = atoi(value);
        else if (strcmp(key, "send_sms") == 0) {
          if (strlen(value) >= sizeof(PinsConf[currentPin].send_sms)) {
            printf("WARNING: send_sms value too long!\n");
          }
          strncpy(PinsConf[currentPin].send_sms, value,
                  sizeof(PinsConf[currentPin].send_sms) - 1);
          PinsConf[currentPin]
              .send_sms[sizeof(PinsConf[currentPin].send_sms) - 1] = '\0';
        }
        else if (strcmp(key, "zbee_ieee") == 0) {
            strncpy(PinsConf[currentPin].zbee_ieee, value,
                    sizeof(PinsConf[currentPin].zbee_ieee) - 1);
            zbee_sanitize_str(PinsConf[currentPin].zbee_ieee,
                              sizeof(PinsConf[currentPin].zbee_ieee));
        }
        else if (strcmp(key, "zbee_endpoint") == 0)
            PinsConf[currentPin].zbee_endpoint = (uint8_t)atoi(value);
        else if (strcmp(key, "zbee_cluster") == 0)
            PinsConf[currentPin].zbee_cluster = (uint16_t)strtol(value, NULL, 16);
        else if (strcmp(key, "zbee_attribute") == 0)
            PinsConf[currentPin].zbee_attribute = (uint16_t)strtol(value, NULL, 16);
        else if (strcmp(key, "zbee_label") == 0) {
            strncpy(PinsConf[currentPin].zbee_label, value,
                    sizeof(PinsConf[currentPin].zbee_label) - 1);
            zbee_sanitize_str(PinsConf[currentPin].zbee_label,
                              sizeof(PinsConf[currentPin].zbee_label));
        }
        else if (strcmp(key, "zbee_bind_id") == 0)
            PinsConf[currentPin].zbee_bind_id = (uint16_t)atoi(value);
      }
      //            printf("Finished processing pin at index %d\n", currentPin);
      inObject = false;
      currentPin++;
      keyIndex = 0;
      valueIndex = 0;
      readingValue = false;
      memset(key, 0, sizeof(key));
      memset(value, 0, sizeof(value));
      continue;
    }

    // Skip whitespace outside of quotes
    if (!inQuotes && (currentChar == ' ' || currentChar == '\t' ||
                      currentChar == '\n' || currentChar == '\r')) {
      continue;
    }

    // Handle quotes
    if (currentChar == '"') {
      inQuotes = !inQuotes;
      continue;
    }

    // Handle key-value separator
    if (currentChar == ':' && !inQuotes) {
      readingValue = true;
      continue;
    }

    // Handle end of value
    if (currentChar == ',' && !inQuotes) {
      // Process the key-value pair
      if (keyIndex > 0 && valueIndex > 0) {
        key[keyIndex] = '\0';
        value[valueIndex] = '\0';

        // Remove quotes from key
        if (key[0] == '"') {
          memmove(key, key + 1, strlen(key));
          key[strlen(key) - 1] = '\0';
        }

        // Встроенная обработка пар ключ-значение
        if (strcmp(key, "idver") == 0)
          g_pins_idver = atoi(value);
        else if (strcmp(key, "topin") == 0) {
          PinsConf[currentPin].topin = atoi(value);
          //                    printf("Processing pin with topin=%d at index
          //                    %d\n", PinsConf[currentPin].topin, currentPin);
        } else if (strcmp(key, "pwm") == 0)
          PinsConf[currentPin].pwm = atoi(value);
        else if (strcmp(key, "on") == 0)
          PinsConf[currentPin].on = atoi(value);
        else if (strcmp(key, "istate") == 0)
          PinsConf[currentPin].istate = atoi(value);
        else if (strcmp(key, "pwmfl") == 0)
          PinsConf[currentPin].pwm_flags = (uint8_t)(atoi(value) & 0x03);
        else if (strcmp(key, "dvalue") == 0)
          PinsConf[currentPin].dvalue = atoi(value);
        else if (strcmp(key, "ponr") == 0)
          PinsConf[currentPin].ponr = atoi(value);
        else if (strcmp(key, "ptype") == 0)
          PinsConf[currentPin].ptype = atoi(value);
        else if (strcmp(key, "encoderb") == 0)
          PinsConf[currentPin].encoderb = atoi(value);
        else if (strcmp(key, "encbpin") == 0)
          strncpy(PinsConf[currentPin].encbpin, value + 1,
                  sizeof(PinsConf[currentPin].encbpin) - 1);
        else if (strcmp(key, "hinter") == 0)
          PinsConf[currentPin].hinter = atoi(value);
        else if (strcmp(key, "repeat") == 0)
          PinsConf[currentPin].repeat = atoi(value);
        else if (strcmp(key, "rinter") == 0)
          PinsConf[currentPin].rinter = atoi(value);
        else if (strcmp(key, "dcinter") == 0)
          PinsConf[currentPin].dcinter = atoi(value);
        else if (strcmp(key, "sclick") == 0)
          strncpy(PinsConf[currentPin].sclick, value,
                  sizeof(PinsConf[currentPin].sclick) - 1);
        else if (strcmp(key, "dclick") == 0)
          strncpy(PinsConf[currentPin].dclick, value,
                  sizeof(PinsConf[currentPin].dclick) - 1);
        else if (strcmp(key, "lpress") == 0)
          strncpy(PinsConf[currentPin].lpress, value,
                  sizeof(PinsConf[currentPin].lpress) - 1);
        else if (strcmp(key, "pclick") == 0)
          PinsConf[currentPin].pclick = atoi(value);
        else if (strcmp(key, "info") == 0)
          strncpy(PinsConf[currentPin].info, value,
                  sizeof(PinsConf[currentPin].info) - 1);
        else if (strcmp(key, "onoff") == 0)
          PinsConf[currentPin].onoff = atoi(value);
        else if (strcmp(key, "event") == 0)
          PinsConf[currentPin].event = atoi(value);
        else if (strcmp(key, "act") == 0)
          PinsConf[currentPin].act = atoi(value);
        else if (strcmp(key, "parametr") == 0)
          PinsConf[currentPin].parametr = atoi(value);
        else if (strcmp(key, "timeout") == 0)
          PinsConf[currentPin].timeout = atoi(value);
        else if (strcmp(key, "send_sms") == 0) {
          if (strlen(value) >= sizeof(PinsConf[currentPin].send_sms)) {
            printf("WARNING: send_sms value too long!\n");
          }
          strncpy(PinsConf[currentPin].send_sms, value,
                  sizeof(PinsConf[currentPin].send_sms) - 1);
          PinsConf[currentPin]
              .send_sms[sizeof(PinsConf[currentPin].send_sms) - 1] = '\0';
        }
        else if (strcmp(key, "zbee_ieee") == 0) {
            strncpy(PinsConf[currentPin].zbee_ieee, value,
                    sizeof(PinsConf[currentPin].zbee_ieee) - 1);
            zbee_sanitize_str(PinsConf[currentPin].zbee_ieee,
                              sizeof(PinsConf[currentPin].zbee_ieee));
        }
        else if (strcmp(key, "zbee_endpoint") == 0)
            PinsConf[currentPin].zbee_endpoint = (uint8_t)atoi(value);
        else if (strcmp(key, "zbee_cluster") == 0)
            PinsConf[currentPin].zbee_cluster = (uint16_t)strtol(value, NULL, 16);
        else if (strcmp(key, "zbee_attribute") == 0)
            PinsConf[currentPin].zbee_attribute = (uint16_t)strtol(value, NULL, 16);
        else if (strcmp(key, "zbee_label") == 0) {
            strncpy(PinsConf[currentPin].zbee_label, value,
                    sizeof(PinsConf[currentPin].zbee_label) - 1);
            zbee_sanitize_str(PinsConf[currentPin].zbee_label,
                              sizeof(PinsConf[currentPin].zbee_label));
        }
      }
      keyIndex = 0;
      valueIndex = 0;
      readingValue = false;
      memset(key, 0, sizeof(key));
      memset(value, 0, sizeof(value));
      continue;
    }

    // Store character in appropriate buffer
    if (inObject) {
      if (!readingValue && keyIndex < sizeof(key) - 1) {
        key[keyIndex++] = currentChar;
      } else if (readingValue && valueIndex < sizeof(value) - 1) {
        value[valueIndex++] = currentChar;
      }
    }
  }
  f_close(&USBHFile);
  if (g_pins_idver < CONFIG_ID_VERSION) {
    idm_shift_pins_conf();
    printf("[MIGRATE] pins.ini IDs shifted to v%d\r\n", CONFIG_ID_VERSION);
  }
}

void SetPinConfig() {
  FRESULT fresult;
  UINT Byteswritten = 0;
  char buffer[JSON_BUF_SIZE]; // Было 256!

  fresult = f_open(&USBHFile, "pins.ini", FA_CREATE_ALWAYS | FA_WRITE);
  if (fresult != FR_OK) {
    printf("Failed to open file: %d\n", fresult);
    return;
  }
  fresult = f_write(&USBHFile, "[", 1, &Byteswritten);
  if (fresult != FR_OK) {
    printf("Failed to write '[': %d\n", fresult);
    f_close(&USBHFile);
    return;
  }
  for (int i = 0; i < NUMPIN; i++) {
    // Начало объекта пина
    fresult = f_write(&USBHFile, "{", 1, &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write '{': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    if (i == 0) {
      snprintf(buffer, sizeof(buffer), "\"idver\":%d,", CONFIG_ID_VERSION);
      f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    }
    snprintf(buffer, sizeof(buffer), "\"topin\":%d", PinsConf[i].topin);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'topin': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"pwm\":%d", PinsConf[i].pwm);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'pwm': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"on\":%d", PinsConf[i].on);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'on': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"istate\":%d", PinsConf[i].istate);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'istate': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"pwmfl\":%d", PinsConf[i].pwm_flags);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'pwmfl': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"dvalue\":%d", PinsConf[i].dvalue);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'dvalue': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"ponr\":%d", PinsConf[i].ponr);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'ponr': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"ptype\":%d", PinsConf[i].ptype);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'ptype': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"encoderb\":%d", PinsConf[i].encoderb);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'encoderb': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"encbpin\":\"%s\"",
             PinsConf[i].encbpin);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'encbpin': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"hinter\":%d", PinsConf[i].hinter);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'hinter': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"repeat\":%d", PinsConf[i].repeat);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'repeat': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"rinter\":%d", PinsConf[i].rinter);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'rinter': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"dcinter\":%d", PinsConf[i].dcinter);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'dcinter': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"pclick\":%d", PinsConf[i].pclick);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'pclick': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"sclick\":\"%s\"", PinsConf[i].sclick);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'sclick': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"dclick\":\"%s\"", PinsConf[i].dclick);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'dclick': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"lpress\":\"%s\"", PinsConf[i].lpress);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'lpress': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"info\":\"%s\"", PinsConf[i].info);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'info': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"onoff\":%d", PinsConf[i].onoff);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'onoff': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"event\":%d", PinsConf[i].event);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'event': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"act\":%d", PinsConf[i].act);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'act': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"parametr\":%d", PinsConf[i].parametr);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'parametr': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"timeout\":%d", PinsConf[i].timeout);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'timeout': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"send_sms\":\"%s\"",
             PinsConf[i].send_sms);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'send_sms': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"zbee_ieee\":\"%s\"", PinsConf[i].zbee_ieee);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'zbee_ieee': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"zbee_endpoint\":%d", PinsConf[i].zbee_endpoint);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'zbee_endpoint': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"zbee_cluster\":\"%04X\"", PinsConf[i].zbee_cluster);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'zbee_cluster': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"zbee_attribute\":\"%04X\"", PinsConf[i].zbee_attribute);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'zbee_attribute': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"zbee_label\":\"%s\"", PinsConf[i].zbee_label);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'zbee_label': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    snprintf(buffer, sizeof(buffer), ",\"zbee_bind_id\":%d", PinsConf[i].zbee_bind_id);
    fresult = f_write(&USBHFile, buffer, strlen(buffer), &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write 'zbee_bind_id': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    fresult = f_write(&USBHFile, "}", 1, &Byteswritten);
    if (fresult != FR_OK) {
      printf("Failed to write '}': %d\n", fresult);
      f_close(&USBHFile);
      return;
    }
    // Добавляем запятую если это не последний пин
    if (i < NUMPIN - 1) {
      fresult = f_write(&USBHFile, ",", 1, &Byteswritten);
      if (fresult != FR_OK) {
        printf("Failed to write ',': %d\n", fresult);
        f_close(&USBHFile);
        return;
      }
    }
  }
  fresult = f_write(&USBHFile, "]", 1, &Byteswritten);
  if (fresult != FR_OK) {
    printf("Failed to write ']': %d\n", fresult);
    f_close(&USBHFile);
    return;
  }
  f_close(&USBHFile);
  // MQTT уведомление
  if (SetSettings.check_mqtt) {
    mqtt_queue_send_safe(1, 0, 0, 0);
  }
  mark_slice_dirty(&g_ver_button);
  mark_slice_dirty(&g_ver_switch);
  mark_slice_dirty(&g_ver_encoder);
  mark_slice_dirty(&g_ver_security);
  mark_slice_dirty(&g_ver_pins);
}

void GetPinToPin() {
  FILINFO finfo;
  FRESULT fresult;
  UINT bytesRead;

  fresult = f_stat("pintopin.ini", &finfo);
  if (fresult != FR_OK) {
    LOG_SYSTEM("[USB] pintopin.ini not found");
    return;
  }
  if (finfo.fsize == 0) {
    LOG_SYSTEM("[USB] pintopin.ini is empty");
    return;
  }
  if (f_open(&USBHFile, "pintopin.ini", FA_READ) != FR_OK) {
    LOG_SYSTEM("[USB] Cannot open pintopin.ini");
    return;
  }

  char *buf = pvPortMalloc(finfo.fsize + 1);
  if (!buf) {
    LOG_SYSTEM("[USB] Out of memory reading pintopin.ini");
    f_close(&USBHFile);
    return;
  }
  LOG_SYSTEM("[USB] pintopin.ini size=%lu heap=%u",
               (unsigned long)finfo.fsize, (unsigned)xPortGetFreeHeapSize());

  fresult = f_read(&USBHFile, buf, finfo.fsize, &bytesRead);
  f_close(&USBHFile);

  if (fresult != FR_OK || bytesRead == 0) {
    LOG_SYSTEM("[USB] Failed to read pintopin.ini");
    vPortFree(buf);
    return;
  }
  buf[bytesRead] = '\0';

  memset(PinsLinks, 0, sizeof(struct dbPinToPin) * NUMPINLINKS);

  struct mg_str arr = mg_str_n(buf, strlen(buf));

  int i = 0;
  int loaded = 0;
  int idver = 1;
  bool first_elem = true;
  size_t pos = 0;
  struct mg_str key, elem;
  while (i < NUMPINLINKS && (pos = mg_json_next(arr, pos, &key, &elem)) > 0) {
	  if (first_elem) {
	    idver = (int)mg_json_get_long(elem, "$.idver", 1);
	    first_elem = false;
	    if (mg_json_get(elem, "$.idver", NULL) >= 0) continue;   /* служебный заголовок, не связь */
	  }
    long idin = mg_json_get_long(elem, "$.idin", 0);
    long idout = mg_json_get_long(elem, "$.idout", 0);
    PinsLinks[i].idin = (short)idin;
    PinsLinks[i].idout = (short)idout;
    {
      long cv = mg_json_get_long(elem, "$.cond", 0);
      PinsLinks[i].cond = (uint8_t)((cv < 0 || cv > COND_POOL_TOTAL) ? (COND_POOL_TOTAL + 1) : cv);
    }
    char *pins = mg_json_get_str(elem, "$.pins");
    if (pins) {
      strncpy(PinsLinks[i].pins, pins, sizeof(PinsLinks[i].pins) - 1);
      PinsLinks[i].pins[sizeof(PinsLinks[i].pins) - 1] = '\0';
      mg_free(pins);
    }
    if (idin != 0 || idout != 0) loaded++;
    i++;
  }
  vPortFree(buf);
  if (idver < CONFIG_ID_VERSION) {
    idm_shift_pintopin();
    LOG_SYSTEM("[USB] pintopin.ini IDs shifted to v%d", CONFIG_ID_VERSION);
  }
  LOG_SYSTEM("[USB] GetPinToPin: loaded %d entries (%d total)", loaded, i);
  if(my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
}

// Записываем данные в файл "pintopin.ini", создавая его если его нет.
void SetPinToPin() {
  UINT bytesWritten;
  FRESULT fres;
  char buffer[JSON_BUF_SIZE];
  int saved_count = 0;

  if (f_open(&USBHFile, (const TCHAR *)"pintopin.ini",
             FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    LOG_SYSTEM("[USB] SetPinToPin open failed");
    return;
  }
  fres = f_write(&USBHFile, "[", 1, &bytesWritten);
  if (fres != FR_OK || bytesWritten != 1) {
    LOG_SYSTEM("[USB] SetPinToPin write '[' failed");
    f_close(&USBHFile);
    return;
  }
  {
    int len = snprintf(buffer, JSON_BUF_SIZE, "{\"idver\":%d}", CONFIG_ID_VERSION);
    fres = f_write(&USBHFile, buffer, len, &bytesWritten);
    if (fres != FR_OK || (int)bytesWritten != len) {
      LOG_SYSTEM("[USB] SetPinToPin write idver failed");
      f_close(&USBHFile);
      return;
    }
    saved_count = 1;
  }
  for (int i = 0; i < NUMPINLINKS; i++) {
    if (PinsLinks[i].idin == 0 && PinsLinks[i].idout == 0)
      continue;
    if (saved_count > 0) {
      fres = f_write(&USBHFile, ",", 1, &bytesWritten);
      if (fres != FR_OK) { LOG_SYSTEM("[USB] SetPinToPin write ',' failed"); break; }
    }
    int len = snprintf(buffer, JSON_BUF_SIZE,
                       "{\"idin\":%d,\"idout\":%d,\"pins\":\"%s\",\"cond\":%d}",
                       PinsLinks[i].idin, PinsLinks[i].idout, PinsLinks[i].pins,
                       PinsLinks[i].cond);
    fres = f_write(&USBHFile, buffer, len, &bytesWritten);
    if (fres != FR_OK || (int)bytesWritten != len) { LOG_SYSTEM("[USB] SetPinToPin write entry[%d] failed", i); break; }
    saved_count++;
  }
  fres = f_write(&USBHFile, "]", 1, &bytesWritten);
  if (fres != FR_OK) LOG_SYSTEM("[USB] SetPinToPin write ']' failed");

  f_sync(&USBHFile);
  f_close(&USBHFile);
  LOG_SYSTEM("[USB] SetPinToPin: saved %d entries", saved_count);
  mark_slice_dirty(&g_ver_switch);
  mark_slice_dirty(&g_ver_encoder);
  mark_slice_dirty(&g_ver_pins);
}

void InitPin() {
  int i = 0;
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  //	static bool portEnabled[7] = { false }; // массив для портов A-G,
  // инициализирован нулями
  SetSettings.monflg = 0;

  // Проверяем настройки SIM800L
  if (SetSettings.sim800l == 0) {
    HAL_UART_DeInit(&huart2);       // Отключаем USART2
    __HAL_RCC_USART2_CLK_DISABLE(); // Отключаем тактирование USART2
    // Просто сбрасываем пины в дефолтное состояние
    HAL_GPIO_DeInit(GPIOA, GPIO_PIN_3); // PA3
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_5); // PD5
  }

  /* Power On State: восстановить dvalue/onoff PWM и onoff энкодеров по режиму
   * (OFF / ON / LAST) ДО настройки таймеров. PinsLinks уже загружены. */
  ponr_boot_prepare();


  for (i = 0; i < NUMPIN; i++) {
    // для Multi button
    PinsConf[i].act = 0;
    // initialization DEVICE & ONEWIRE
    if (PinsConf[i].topin == 2 || PinsConf[i].topin == 4) {
      checkPortClockStatus(PinsInfo[i].gpio_name);
      // сбрасываем биты для данного пина
      HAL_GPIO_DeInit(PinsInfo[i].gpio_name, PinsInfo[i].hal_pin);
      /* Начальный уровень выхода по режиму Power On State. Уровень задаётся ДО
       * перевода пина в режим выхода, чтобы не было короткого импульса.
       * OFF и SWITCH стартуют с низкого уровня (SWITCH уточнит StartInputTask),
       * ON - высокий, LAST - из laststate.ini. ONEWIRE всегда стартует с RESET. */
      GPIO_PinState lvl0 = GPIO_PIN_RESET;
      if (PinsConf[i].topin == 2) {
        uint8_t pm = ponr_eff_pin(i);
        if (pm == PONR_ON || (pm == PONR_LAST && ponr_last_get(i))) {
          lvl0 = GPIO_PIN_SET;
        }
      }
      HAL_GPIO_WritePin(PinsInfo[i].gpio_name, PinsInfo[i].hal_pin, lvl0);
      // инициализация пина OUTPUT
      GPIO_InitStruct.Pin = PinsInfo[i].hal_pin;  // вывод
      GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP; // режим – выход
      GPIO_InitStruct.Pull = GPIO_NOPULL;
      GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW; //
      HAL_GPIO_Init(PinsInfo[i].gpio_name, &GPIO_InitStruct);
    }
    // initialization EncoderA & EncoderB
    else if (PinsConf[i].topin == 8 || PinsConf[i].topin == 9) {
      checkPortClockStatus(PinsInfo[i].gpio_name);
      // сбрасываем биты для данного пина
      HAL_GPIO_DeInit(PinsInfo[i].gpio_name, PinsInfo[i].hal_pin);

      GPIO_InitStruct.Pin = PinsInfo[i].hal_pin; // вход
      GPIO_InitStruct.Mode =
          GPIO_MODE_INPUT; // устанавливаем режим работы порта на вход
      GPIO_InitStruct.Pull =
          GPIO_PULLUP; // ПРЕДОТВРАЩАЕМ НАВОДКИ ("ШУМ") НА ВИСЯЩИХ ПИНАХ!
      HAL_GPIO_Init(PinsInfo[i].gpio_name, &GPIO_InitStruct); // инициализируем
    }
    // initialization BUTTON & SWITCH
    else if (PinsConf[i].topin == 1 || PinsConf[i].topin == 3) {
      checkPortClockStatus(PinsInfo[i].gpio_name);
      // сбрасываем биты для данного пина
      HAL_GPIO_DeInit(PinsInfo[i].gpio_name, PinsInfo[i].hal_pin);
      // инициализация пина  INPUT
      GPIO_InitStruct.Pin = PinsInfo[i].hal_pin; // вход
      GPIO_InitStruct.Mode =
          GPIO_MODE_INPUT; // устанавливаем режим работы порта на вход
      if (PinsConf[i].ptype == 1) {
        GPIO_InitStruct.Pull = GPIO_PULLUP;
      } else if (PinsConf[i].ptype == 2) {
        GPIO_InitStruct.Pull = GPIO_PULLDOWN;
      } else if (PinsConf[i].ptype == 0) {
        GPIO_InitStruct.Pull = GPIO_NOPULL;
      } else {
        GPIO_InitStruct.Pull = GPIO_NOPULL;
      }
      GPIO_InitStruct.Speed =
          GPIO_SPEED_FREQ_HIGH; // устанавливаем максимальную скорость порта
      HAL_GPIO_Init(PinsInfo[i].gpio_name,
                    &GPIO_InitStruct); // инициализируем порт B
    }
    // initialization PWM
    else if (PinsConf[i].topin == 5) {
      // Защита от NULL: если у пина нет таймера - пропускаем
      if (PinsInfo[i].tim == NULL) {
        printf("PWM ERROR: pin %d (%s) has no timer assigned! Skipping.\r\n",
               PinIdFromIdx(i), PinsInfo[i].pins);
        PinsConf[i].topin = 0;
        continue;
      }
      if (PinsInfo[i].tim == TIM1) {
        __HAL_RCC_TIM1_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM2) {
        __HAL_RCC_TIM2_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM3) {
        __HAL_RCC_TIM3_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM4) {
        __HAL_RCC_TIM4_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM5) {
        __HAL_RCC_TIM5_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM7) {
        __HAL_RCC_TIM7_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM8) {
        __HAL_RCC_TIM8_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM9) {
        __HAL_RCC_TIM9_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM10) {
        __HAL_RCC_TIM10_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM11) {
        __HAL_RCC_TIM11_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM12) {
        __HAL_RCC_TIM12_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM13) {
        __HAL_RCC_TIM13_CLK_ENABLE();
      } else if (PinsInfo[i].tim == TIM14) {
        __HAL_RCC_TIM14_CLK_ENABLE();
      }
      // RCC->APB2ENR |= (1 << 0);
      TIM_MasterConfigTypeDef sMasterConfig = {0};
      TIM_OC_InitTypeDef sConfigOC = {0};
      TIM_BreakDeadTimeConfigTypeDef sBreakDeadTimeConfig = {0};
      /* USER CODE BEGIN TIM1_Init 1 */
      /* USER CODE END TIM1_Init 1 */
      uint64_t timer_clk_mhz;
      if (PinsInfo[i].tim == TIM1 || PinsInfo[i].tim == TIM8 ||
          PinsInfo[i].tim == TIM9 || PinsInfo[i].tim == TIM10 ||
          PinsInfo[i].tim == TIM11) {
        timer_clk_mhz = 216000000ULL * 1000ULL; // APB2 таймеры: 216 MHz
      } else {
        timer_clk_mhz = 108000000ULL * 1000ULL; // APB1 таймеры: 108 MHz
      }
      /* Частота 0 = пользователь очистил поле: пин без частоты, выход всегда
       * в неактивном уровне (pulse = 0). Таймер поднимается только для
       * безопасности обращений к htim[i]; pwm и pwmmax в PinsConf остаются 0. */
      bool no_freq = (PinsConf[i].pwm == 0);
      uint32_t target_freq = (uint32_t)PinsConf[i].pwm;
      if (no_freq) {
        target_freq = 10000000;
        for (uint8_t jj = 0; jj < NUMPIN; jj++) {
          if (jj != i && PinsConf[jj].topin == 5 &&
              PinsInfo[jj].tim == PinsInfo[i].tim && PinsConf[jj].pwm != 0 &&
              (uint64_t)PinsConf[jj].pwm <= timer_clk_mhz) {
            target_freq = (uint32_t)PinsConf[jj].pwm;
            break;
          }
        }
      } else if ((uint64_t)target_freq > timer_clk_mhz) {
        target_freq = 10000000;
        PinsConf[i].pwm = (int)target_freq;
      }

      // Защита от переполнения: используем uint64 в знаменателе
      uint32_t prescaler = 0;
      uint32_t period = (uint32_t)((timer_clk_mhz / (uint64_t)target_freq) - 1);
      while (period > 65535) {
        prescaler++;
        period = (uint32_t)((timer_clk_mhz /
                             ((uint64_t)target_freq * (prescaler + 1))) -
                            1);
      }
      PinsConf[i].pwmmax = no_freq ? 0 : (int)period;

      htim[i].Instance = PinsInfo[i].tim;
      htim[i].Init.Prescaler = prescaler;
      htim[i].Init.CounterMode = TIM_COUNTERMODE_UP;
      htim[i].Init.Period = period;
      htim[i].Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
      htim[i].Init.RepetitionCounter = 0;
      htim[i].Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
      if (HAL_TIM_PWM_Init(&htim[i]) != HAL_OK) {
        Error_Handler();
      }
      sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
      sMasterConfig.MasterOutputTrigger2 = TIM_TRGO2_RESET;
      sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
      if (HAL_TIMEx_MasterConfigSynchronization(&htim[i], &sMasterConfig) !=
          HAL_OK) {
        Error_Handler();
      }
      sConfigOC.OCMode = TIM_OCMODE_PWM1;
      // dvalue хранится как ПРОЦЕНТ 0-100. Пересчитываем в шаги таймера:
      if (PinsConf[i].dvalue < 0)
        PinsConf[i].dvalue = 0;
      if (PinsConf[i].dvalue > 100)
        PinsConf[i].dvalue = 100;
      uint32_t pulse =
          (uint32_t)((uint64_t)PinsConf[i].dvalue * period / 100ULL);
      /* Рубильник с учётом энкодера: pwm_gate_open() смотрит и onoff
       * энкодера, и onoff самой PWM-строки (бит PWMF_SWITCH). */
      if (!pwm_gate_open((uint8_t)i))
        pulse = 0;
      /* Power On State: OFF - старт с нулевой скважностью, ON - со значением
       * dvalue (и включённым рубильником), LAST - как сохранено (поведение по
       * умолчанию для старых конфигураций). */
      {
        uint8_t pm = ponr_eff_pin(i);
        if (pm == PONR_OFF) {
          pulse = 0;
          if (PinsConf[i].pwm_flags & PWMF_SWITCH) PinsConf[i].onoff = 0;
        } else if (pm == PONR_ON) {
          pulse = (uint32_t)((uint64_t)PinsConf[i].dvalue * period / 100ULL);
          if (PinsConf[i].pwm_flags & PWMF_SWITCH) PinsConf[i].onoff = 1;
        }
      }
      if (no_freq)
        pulse = 0; /* пин без частоты: выход всегда в неактивном уровне */
      sConfigOC.Pulse = pulse;
      /* CH Polarity из сохранённого бита: Inverted = активный уровень LOW.
       * ConfigChannel выполняется до включения GPIO AF и Start, поэтому
       * первый импульс уже имеет правильную полярность. */
      {
        bool pol_inv = (PinsConf[i].pwm_flags & PWMF_INVERT) != 0;
        sConfigOC.OCPolarity = pol_inv ? TIM_OCPOLARITY_LOW : TIM_OCPOLARITY_HIGH;
        /* Idle (только TIM1/TIM8): неактивный уровень, согласованный с полярностью */
        sConfigOC.OCIdleState = pol_inv ? TIM_OCIDLESTATE_SET : TIM_OCIDLESTATE_RESET;
      }
      sConfigOC.OCNPolarity = TIM_OCNPOLARITY_HIGH;
      sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
      sConfigOC.OCNIdleState = TIM_OCNIDLESTATE_RESET;
      if (HAL_TIM_PWM_ConfigChannel(&htim[i], &sConfigOC,
                                    PinsInfo[i].tim_channel) != HAL_OK) {
        Error_Handler();
      }
      // TIM1 и TIM8 — продвинутые таймеры (Advanced Control).
      // Им ОБЯЗАТЕЛЬНО нужен MOE (Main Output Enable) бит через AutomaticOutput
      // = ENABLE, иначе выходной сигнал будет заблокирован, независимо от
      // остальных настроек!
      if (PinsInfo[i].tim == TIM1 || PinsInfo[i].tim == TIM8) {
        sBreakDeadTimeConfig.OffStateRunMode = TIM_OSSR_DISABLE;
        sBreakDeadTimeConfig.OffStateIDLEMode = TIM_OSSI_DISABLE;
        sBreakDeadTimeConfig.LockLevel = TIM_LOCKLEVEL_OFF;
        sBreakDeadTimeConfig.DeadTime = 0;
        sBreakDeadTimeConfig.BreakState = TIM_BREAK_DISABLE;
        sBreakDeadTimeConfig.BreakPolarity = TIM_BREAKPOLARITY_HIGH;
        sBreakDeadTimeConfig.BreakFilter = 0;
        sBreakDeadTimeConfig.Break2State = TIM_BREAK2_DISABLE;
        sBreakDeadTimeConfig.Break2Polarity = TIM_BREAK2POLARITY_HIGH;
        sBreakDeadTimeConfig.Break2Filter = 0;
        sBreakDeadTimeConfig.AutomaticOutput =
            TIM_AUTOMATICOUTPUT_ENABLE; // <<< MOE!
        if (HAL_TIMEx_ConfigBreakDeadTime(&htim[i], &sBreakDeadTimeConfig) !=
            HAL_OK) {
          Error_Handler();
        }
      }
      /* USER CODE BEGIN TIM1_Init 2 */
      /* USER CODE END TIM1_Init 2 */
      GPIO_InitStruct.Pin = PinsInfo[i].hal_pin;
      // GPIO_InitStruct.Pin = GPIO_PIN_9;
      GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
      GPIO_InitStruct.Pull = GPIO_NOPULL;
      GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
      GPIO_InitStruct.Alternate = PinsInfo[i].af;
      // HAL_GPIO_Init(GPIOE, &GPIO_InitStruct);
      HAL_GPIO_Init(PinsInfo[i].gpio_name, &GPIO_InitStruct);
      // HAL_TIM_MspPostInit(&htim[i]);
      HAL_TIM_PWM_Start(&htim[i], PinsInfo[i].tim_channel);
      // === ДИАГНОСТИКА PWM ===
//      printf("\r\n=== PWM INIT [%d] %s ===\r\n", i, PinsInfo[i].pins);
//      printf("  Tim addr : 0x%08lX\r\n", (unsigned long)PinsInfo[i].tim);
//      printf("  Target   : %lu mHz\r\n", (unsigned long)PinsConf[i].pwm);
//      printf("  Period   : %lu  (ARR register)\r\n", (unsigned long)period);
//      printf("  Prescaler: %lu  (PSC register)\r\n", (unsigned long)prescaler);
//      printf("  dvalue   : %d%%  ->  pulse=%lu steps\r\n", PinsConf[i].dvalue, (unsigned long)pulse);
//      printf("  TIM->CR1  : 0x%04lX  (EN=%lu)\r\n", (unsigned long)PinsInfo[i].tim->CR1, (unsigned long)(PinsInfo[i].tim->CR1 & TIM_CR1_CEN));
//      printf("  TIM->CCER : 0x%04lX  <<< Channel Enable!\r\n", (unsigned long)PinsInfo[i].tim->CCER);
//      printf("  TIM->ARR  : %lu\r\n", (unsigned long)PinsInfo[i].tim->ARR);
//      printf("  TIM->PSC : %lu\r\n", (unsigned long)PinsInfo[i].tim->PSC);
//      if (PinsInfo[i].tim_channel == TIM_CHANNEL_1)
//        printf("  TIM->CCR1: %lu\r\n", (unsigned long)PinsInfo[i].tim->CCR1);
//      else if (PinsInfo[i].tim_channel == TIM_CHANNEL_2)
//        printf("  TIM->CCR2: %lu\r\n", (unsigned long)PinsInfo[i].tim->CCR2);
//      else if (PinsInfo[i].tim_channel == TIM_CHANNEL_3)
//        printf("  TIM->CCR3: %lu\r\n", (unsigned long)PinsInfo[i].tim->CCR3);
//      else if (PinsInfo[i].tim_channel == TIM_CHANNEL_4)
//        printf("  TIM->CCR4: %lu\r\n", (unsigned long)PinsInfo[i].tim->CCR4);
//      if (PinsInfo[i].tim == TIM1 || PinsInfo[i].tim == TIM8)
//        printf("  TIM->BDTR: 0x%08lX  (MOE=%lu) <<< must be 1!\r\n",
//               (unsigned long)PinsInfo[i].tim->BDTR,
//               (unsigned long)((PinsInfo[i].tim->BDTR >> 15) & 1));
//      printf("================================\r\n\r\n");
    }
    /********************* Security ****************************/
    else if (PinsConf[i].topin == 10) { // Security
      checkPortClockStatus(PinsInfo[i].gpio_name);
      if (SetSettings.sim800l == 1 &&
          (i == 1 || i == 36)) { // Пропускаем PA3 и PD5 (UART2), если SIM800L включен
        SetSettings.monflg++;
        PinsConf[i].topin = 0; // Что бы не отображались в таблице 'Security'!
        continue;              // Пропускаем
      }
      // Сбрасываем биты для данного пина
      HAL_GPIO_DeInit(PinsInfo[i].gpio_name, PinsInfo[i].hal_pin);

      GPIO_InitStruct.Pin = PinsInfo[i].hal_pin;   // GPIO_PIN_x
      GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW; // Скорость
      GPIO_InitStruct.Pull = GPIO_NOPULL;          // Подтяжка
      switch (PinsConf[i].ptype) {
      case 0: /* PIR: датчик движения.
               * Подключение: выход PIR -> пин.
               * Покой: 0, движение: 1. */
        GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
        GPIO_InitStruct.Pull = GPIO_PULLDOWN;
        break;
      case 1: /* Normal open: нормально открытый геркон.
               * Подключение: 3.3V -> геркон -> пин.
               * Магнит рядом: контакты замкнуты, на пине 1.
               * Магнита нет: контакты разомкнуты, на пине 0. */
        GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
        GPIO_InitStruct.Pull = GPIO_PULLDOWN;
        break;
      case 2: /* Normal close: нормально закрытый геркон.
               * Подключение: 3.3V -> геркон -> пин.
               * Магнит рядом: контакты разомкнуты, на пине 0.
               * Магнита нет: контакты замкнуты, на пине 1. */
        GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
        GPIO_InitStruct.Pull = GPIO_PULLDOWN;
        break;
      }
      /* Инициализация порта */
      HAL_GPIO_Init(PinsInfo[i].gpio_name, &GPIO_InitStruct);


      /* Начальное состояние берётся с реального пина, а не задаётся
       * заранее. Иначе первое сравнение в StartSecurityTask даёт ложное
       * срабатывание после каждой перезагрузки (и ложное SMS). */
      {
        uint8_t real = (uint8_t)HAL_GPIO_ReadPin(PinsInfo[i].gpio_name,
                                                 PinsInfo[i].hal_pin);
        PinsConf[i].state = real;
        PinsConf[i].prvstate = real;
      }
      /******************************************************************************************/
    }
  }
}

static inline bool is_action_set(const char *action) {
  return action && action[0] != '\0' && strcmp(action, "None") != 0;
}

void InitMultibutton(void) {
  for (uint8_t i = 0; i < NUMPIN; i++) {
    if (PinsConf[i].ptype != 1 && PinsConf[i].ptype != 2) continue;

    uint8_t active_level = (PinsConf[i].ptype == 2) ? 1 : 0;
    button_init(&button[i], read_button_level, active_level, i);
    button[i].short_ticks = (uint16_t)(PinsConf[i].dcinter
                                           ? PinsConf[i].dcinter / TICKS_INTERVAL
                                           : SHORT_TICKS);

    button_attach(&button[i], PRESS_DOWN, (BtnCallback)button_event_handler);
    button_attach(&button[i], PRESS_UP, (BtnCallback)button_event_handler);
    button_attach(&button[i], SINGLE_CLICK, (BtnCallback)button_event_handler);
    button_attach(&button[i], PRESS_REPEAT, (BtnCallback)button_event_handler);

    if (is_action_set(PinsConf[i].dclick)) {
      button_attach(&button[i], DOUBLE_CLICK, (BtnCallback)button_event_handler);
    }
    if (is_action_set(PinsConf[i].lpress)) {
      button_attach(&button[i], LONG_PRESS_START, (BtnCallback)button_event_handler);
      button_attach(&button[i], LONG_PRESS_HOLD, (BtnCallback)button_event_handler);
    }

    button_start(&button[i]);
    PinsConf[i].act = 1;
  }
}

/***************************** OneWire ************************************/
void ProcessKeyValuePair(const char *key, const char *value, int nestLevel) {
  static int ds18b20_count = 0;
  static int dht22_count = 0;
  static bool expecting_id = false; // Новый флаг для отслеживания ожидания id
  static char temp_pin[16] = {0};
  //	printf("DEBUG: Processing - Key: %s, Value: %s, NestLevel: %d\n", key,
  // value, nestLevel);	printf("DEBUG: Current state - temp_id: %d,
  // typensor: %d, pinindex: %d\n", temp_id, typensor, pinindex);
  if (nestLevel == 1 && strcmp(key, "idver") == 0) {
    g_ow_idver = atoi(value);
    return;
  }
  if (nestLevel == 2) {
    // Если встречаем ключ "pins" и значение "id", готовимся к приему id
    if (strcmp(key, "pins") == 0 && strcmp(value, "id") == 0) {
      expecting_id = true;
      return;
    }
    // Если ожидаем id и получаем его через ключ "pins"
    if (expecting_id && strcmp(key, "pins") == 0) {
      temp_id = atoi(value);
      expecting_id = false; // Сбрасываем флаг
      temp_pin[0] = '\0'; // Сброс temp_pin для нового объекта
      //			printf("DEBUG: Found new ID through pins: %d\n",
      // temp_id);
      return;
    }
    // Существующая обработка id (оставляем для обратной совместимости)
    if (strcmp(key, "id") == 0) {
      temp_id = atoi(value);
      temp_pin[0] = '\0'; // Сброс temp_pin для нового объекта
      //			printf("DEBUG: Found new ID: %d\n", temp_id);
      return;
    }
    if (strcmp(key, "pin") == 0) {
      strncpy(temp_pin, value, sizeof(temp_pin) - 1);
      return;
    }
    if (strcmp(key, "typsensr") == 0) {
      typensor = atoi(value);
      //			printf("DEBUG: Found sensor type: %d for ID:
      //%d\n", typensor, temp_id);
      if (typensor == 1 && ds18b20_count < MAX_DS18B20_P) {
        pinindex = ds18b20_count;
        ds18b20[pinindex].id = temp_id;
        ds18b20[pinindex].typsensr = typensor;
        if (temp_pin[0] != '\0') strncpy(ds18b20[pinindex].pin, temp_pin, sizeof(ds18b20[pinindex].pin) - 1);
        sensidx = 0;
        ds18b20_count++;
        //				printf("New DS18B20 pin found! ID: %d,
        // Index: %d\n", temp_id, pinindex);
      } else if (typensor == 2 && dht22_count < MAX_DHT22_P) {
        printf("DEBUG: Processing DHT22 - Count before: %d\n", dht22_count);
        pinindex = dht22_count;
        dht22[pinindex].id = temp_id;
        dht22[pinindex].typsensr = typensor;
        if (temp_pin[0] != '\0') strncpy(dht22[pinindex].pin, temp_pin, sizeof(dht22[pinindex].pin) - 1);
        sensidx = 1;
        dht22_count++;
        //				printf("New DHT22 pin found! ID: %d,
        // Index: %d\n", temp_id, pinindex);
      } else {
        printf("DEBUG: ERROR - typsensr found but no valid ID or maximum "
               "devices reached!\n");
      }
    } else if (strcmp(key, "numsens") == 0) {
      if (typensor == 1 && pinindex >= 0) {
        ds18b20[pinindex].numsens = atoi(value);
        //				printf("DS18B20 sensors count set to: %d
        // at index %d\n", ds18b20[pinindex].numsens, pinindex);
      } else if (typensor == 2 && pinindex >= 0) {
        dht22[pinindex].numsens = atoi(value);
        //				printf("DHT22 sensors count set to: %d
        // at index %d\n", dht22[pinindex].numsens, pinindex);
      }
    } else if (strcmp(key, "onoff") == 0) {
      if (typensor == 1 && pinindex >= 0) {
        ds18b20[pinindex].onoff = atoi(value);
        //				printf("DS18B20 onoff set to: %d at
        // index %d\n", ds18b20[pinindex].onoff, pinindex);
      } else if (typensor == 2 && pinindex >= 0) {
        dht22[pinindex].onoff = atoi(value);
        //				printf("DHT22 onoff set to: %d at index
        //%d\n", dht22[pinindex].onoff, pinindex);
      }
    }
  } else if (nestLevel == 3) {
    //		printf("DEBUG: Processing sensor data - ID: %d, Type: %d,
    // PinIndex: %d, SensIdx: %d\n", temp_id, typensor, pinindex, sensidx);
    if (typensor == 1 && pinindex >= 0) {
      if (strcmp(key, "s_number") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          for (int i = 0; i < 8; i++) {
            char hexByte[3] = {value[i * 2], value[i * 2 + 1], '\0'};
            uint8_t byte = strtol(hexByte, NULL, 16);
            ds18b20[pinindex].sensors[sensidx].addr[i] = byte;
            //						printf("Byte %d:
            // 0x%02X\n", i, byte);
          }
          //					printf("Address saved for pin %d
          // sensor %d\n", pinindex, sensidx);
        }
      } else if (strcmp(key, "t") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          ds18b20[pinindex].sensors[sensidx].temp = (float)atof(value);
          //					printf("Temperature saved: %.2f
          // for pin %d sensor %d\n", ds18b20[pinindex].sensors[sensidx].temp,
          // pinindex, sensidx);
        }
      } else if (strcmp(key, "valid") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          ds18b20[pinindex].sensors[sensidx].valid =
              (strcmp(value, "true") == 0);
          //					printf("Valid flag saved: %d for
          // pin %d sensor %d\n", ds18b20[pinindex].sensors[sensidx].valid,
          // pinindex, sensidx);
        }
      } else if (strcmp(key, "ut") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          ds18b20[pinindex].sensors[sensidx].upt = (float)atof(value);
          //					printf("Upper temperature saved:
          //%.2f for pin %d sensor %d\n",
          // ds18b20[pinindex].sensors[sensidx].upt, pinindex, sensidx);
        }
      } else if (strcmp(key, "lt") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          ds18b20[pinindex].sensors[sensidx].lowt = (float)atof(value);
          //					printf("Lower temperature saved:
          //%.2f for pin %d sensor %d\n",
          // ds18b20[pinindex].sensors[sensidx].lowt, pinindex, sensidx);
        }
      } else if (strcmp(key, "action_ut") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          strncpy(ds18b20[pinindex].sensors[sensidx].actup, value,
                  sizeof(ds18b20[pinindex].sensors[sensidx].actup) - 1);
          //					printf("Upper action saved: %s
          // for pin %d sensor %d\n", value, pinindex, sensidx);
        }
      } else if (strcmp(key, "action_lt") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          strncpy(ds18b20[pinindex].sensors[sensidx].actlow, value,
                  sizeof(ds18b20[pinindex].sensors[sensidx].actlow) - 1);
          //					printf("Lower action saved: %s
          // for pin %d sensor %d\n", value, pinindex, sensidx);
        }
      } else if (strcmp(key, "info") == 0) {
        if (sensidx < ds18b20[pinindex].numsens) {
          strncpy(ds18b20[pinindex].sensors[sensidx].info, value,
                  sizeof(ds18b20[pinindex].sensors[sensidx].info) - 1);
          //					printf("Info saved for pin %d
          // sensor %d\n", pinindex, sensidx);
          sensidx++; // Увеличиваем sensidx после обработки всех свойств сенсора
        }
      }
    } else if (typensor == 2 && pinindex >= 0) {
      if (strcmp(key, "t") == 0) {
        dht22[pinindex].temp = (float)atof(value);
        //				printf("DHT22 temperature saved:
        //%.2f\n", dht22[pinindex].temp);
      } else if (strcmp(key, "valid") == 0) {
        dht22[pinindex].valid = (strcmp(value, "true") == 0);
        //				printf("DHT22 valid flag saved: %d\n",
        // dht22[pinindex].valid);
      } else if (strcmp(key, "humidity") == 0) {
        dht22[pinindex].humid = (float)atof(value);
        //				printf("DHT22 humidity saved: %.2f\n",
        // dht22[pinindex].humid);
      } else if (strcmp(key, "ut") == 0) {
        dht22[pinindex].upt = (float)atof(value);
        //				printf("DHT22 upper temperature saved:
        //%.2f\n", dht22[pinindex].upt);
      } else if (strcmp(key, "lt") == 0) {
        dht22[pinindex].lowt = (float)atof(value);
        //				printf("DHT22 lower temperature saved:
        //%.2f\n", dht22[pinindex].lowt);
      } else if (strcmp(key, "upphumid") == 0) {
        dht22[pinindex].uph = (float)atof(value);
        //				printf("DHT22 upper humidity saved:
        //%.2f\n", dht22[pinindex].uph);
      } else if (strcmp(key, "humlolim") == 0) {
        dht22[pinindex].lowh = (float)atof(value);
        //				printf("DHT22 lower humidity saved:
        //%.2f\n", dht22[pinindex].lowh);
      } else if (strcmp(key, "action_ut") == 0) {
        strncpy(dht22[pinindex].actup, value,
                sizeof(dht22[pinindex].actup) - 1);
        //				printf("DHT22 upper temperature action
        // saved: %s\n", dht22[pinindex].actup);
      } else if (strcmp(key, "action_lt") == 0) {
        strncpy(dht22[pinindex].actlow, value,
                sizeof(dht22[pinindex].actlow) - 1);
        //				printf("DHT22 lower temperature action
        // saved: %s\n", dht22[pinindex].actlow);
      } else if (strcmp(key, "actuphum") == 0) {
        strncpy(dht22[pinindex].actuh, value,
                sizeof(dht22[pinindex].actuh) - 1);
        //				printf("DHT22 upper humidity action
        // saved: %s\n", dht22[pinindex].actuh);
      } else if (strcmp(key, "actlowhum") == 0) {
        strncpy(dht22[pinindex].actlh, value,
                sizeof(dht22[pinindex].actlh) - 1);
        //				printf("DHT22 lower humidity action
        // saved: %s\n", dht22[pinindex].actlh);
      } else if (strcmp(key, "info") == 0) {
        strncpy(dht22[pinindex].info, value, sizeof(dht22[pinindex].info) - 1);
        //				printf("DHT22 info saved: %s\n",
        // dht22[pinindex].info);
      }
    }
  }
}

void GetOneWireConfig() {
  FILINFO finfo;
  FRESULT fresult;
  UINT bytesRead;
  char key[64] = {0};
  char value[JSON_BUF_SIZE] = {0};
  size_t keyPos = 0, valuePos = 0;
  bool inString = false;
  bool isKey = true;
  //	char currentChar;
  int nestLevel = 0;

  //	printf("\r\n=== Starting GetOneWireConfig() ===\r\n");

  fresult = f_stat("onewire.ini", &finfo);
  if (fresult != FR_OK) {
    printf("ERROR: onewire.ini file not found!\r\n");
    return;
  }
  printf("onewire.ini has size: %lu bytes\r\n", finfo.fsize);
  if (f_open(&USBHFile, "onewire.ini", FA_READ) != FR_OK) {
    printf("ERROR: Cannot open onewire.ini!\r\n");
    return;
  }
  memset(ds18b20, 0, sizeof(ds18b20_pin_t) * MAX_DS18B20_P);
  memset(dht22, 0, sizeof(dht22_pin_t) * MAX_DHT22_P);
  temp_id = -1;
  typensor = 0;
  pinindex = -1;
  sensidx = 0;
  g_ow_idver = 1;
  while ((fresult = f_read(&USBHFile, &currentChar, 1, &bytesRead)) == FR_OK &&
         bytesRead > 0) {
    if (!inString &&
        (currentChar == ' ' || currentChar == '\t' || currentChar == '\r')) {
      continue;
    }
    if (currentChar == '"') {
      inString = !inString;
      if (!inString) {
        if (isKey) {
          key[keyPos] = '\0';
          isKey = false;
        } else {
          value[valuePos] = '\0';
          ProcessKeyValuePair(key, value, nestLevel);
          // Сбрасываем value после обработки
          valuePos = 0;
        }
      }
      continue;
    }
    if (!inString) {
      if (currentChar == '{') {
        nestLevel++;
        continue;
      }
      if (currentChar == '}') {
        // Process any remaining key-value pair before decreasing nest level
        if (valuePos > 0 && !isKey) {
          value[valuePos] = '\0';
          ProcessKeyValuePair(key, value, nestLevel);
          valuePos = 0;
        }
        nestLevel--;
        if (nestLevel == 1) {
          temp_id = -1; // Only reset temp_id when leaving an object
          pinindex = -1;
        }
        continue;
      }
      if (currentChar == '[' || currentChar == ']') {
        continue;
      }
      if (currentChar == ':') {
        isKey = false;
        valuePos = 0;
        continue;
      }
      if (currentChar == ',' || currentChar == '\n') {
        if (valuePos > 0 && !isKey) {
          value[valuePos] = '\0';
          ProcessKeyValuePair(key, value, nestLevel);
        }
        isKey = true;
        keyPos = 0;
        valuePos = 0;
        continue;
      }
    }
    // Save characters for key or value
    if (inString ||
        (!inString && !isKey &&
         (isdigit(currentChar) || currentChar == '-' || currentChar == '.' ||
          currentChar == 'f' || currentChar == 't'))) {
      if (isKey) {
        if (keyPos < sizeof(key) - 1) {
          key[keyPos++] = currentChar;
        }
      } else {
        if (valuePos < sizeof(value) - 1) {
          value[valuePos++] = currentChar;
        }
      }
    }
  }
  f_close(&USBHFile);
  if (g_ow_idver < CONFIG_ID_VERSION) {
    idm_shift_onewire();
    printf("[MIGRATE] onewire.ini IDs shifted to v%d\r\n", CONFIG_ID_VERSION);
  }
  //	printf("=== Finished GetOneWireConfig() ===\r\n");
}
/***********************************************************************************************/
void SetOneWireConfig() {
  FRESULT fresult;
  UINT byteswritten;
  const uint8_t CHUNK_SIZE =
      1; // Обработка по одному сенсору за раз для экономии памяти
  char *buf = (char *)dtcm_settings_a;
  bool first_pin = true;
  int len = 0;

  //    printf("Starting chunked SetOneWireConfig\n");

  // Open file
  fresult = f_open(&USBHFile, (const TCHAR *)"onewire.ini",
                   FA_CREATE_ALWAYS | FA_WRITE);
  if (fresult != FR_OK) {
    printf("Error: Could not open onewire.ini for writing\n");
    return;
  }
  // Start the root object and write language
  char start_obj[64];
  int start_len = snprintf(start_obj, sizeof(start_obj),
                           "{\"idver\":%d,\"lang\":\"", CONFIG_ID_VERSION);
  if (start_len <= 0 || start_len >= (int)sizeof(start_obj))
    goto cleanup;
  fresult = f_write(&USBHFile, start_obj, (UINT)start_len, &byteswritten);
  if (fresult != FR_OK)
    goto cleanup;
  fresult = f_write(&USBHFile, SetSettings.lang, strlen(SetSettings.lang),
                    &byteswritten);
  if (fresult != FR_OK)
    goto cleanup;
  // Start pins array
  const char *pins_start = "\",\"pins\":[";
  fresult = f_write(&USBHFile, pins_start, strlen(pins_start), &byteswritten);
  if (fresult != FR_OK)
    goto cleanup;
  // Process DS18B20 sensors
  for (int i = 0; i < MAX_DS18B20_P; i++) {
    // Проверяем, что сенсор активен и имеет правильный тип
    if (ds18b20[i].typsensr != 1 || ds18b20[i].numsens == 0)
      continue;
    // Add comma if not first pin
    if (!first_pin) {
      fresult = f_write(&USBHFile, ",", 1, &byteswritten);
      if (fresult != FR_OK)
        goto cleanup;
    }
    first_pin = false;
    len = snprintf(buf, DTCM_BUF_SETTINGS_A,
        "{\"id\":%d,\"pin\":\"%s\",\"typsensr\":1,\"numsens\":%d,\"onoff\":%d",
        ds18b20[i].id, ds18b20[i].pin, ds18b20[i].numsens, ds18b20[i].onoff);
    if (len <= 0 || len >= (int)DTCM_BUF_SETTINGS_A) continue;

    fresult = f_write(&USBHFile, buf, (UINT)len, &byteswritten);
    if (fresult != FR_OK)
      goto cleanup;
    // Start sensors array
    fresult = f_write(&USBHFile, ",\"sensors\":[", strlen(",\"sensors\":["),
                      &byteswritten);
    if (fresult != FR_OK)
      goto cleanup;
    // Process sensors in chunks
    bool first_sensor = true;
    for (int chunk_start = 0; chunk_start < ds18b20[i].numsens;
         chunk_start += CHUNK_SIZE) {
      int chunk_end = chunk_start + CHUNK_SIZE;
      if (chunk_end > ds18b20[i].numsens)
        chunk_end = ds18b20[i].numsens;
      //            printf("Processing DS18B20 sensors %d to %d for pin %s\n",
      //            chunk_start, chunk_end-1, ds18b20[i].pin);
      for (int j = chunk_start; j < chunk_end; j++) {
        if (!first_sensor) {
          fresult = f_write(&USBHFile, ",", 1, &byteswritten);
          if (fresult != FR_OK)
            goto cleanup;
        }
        first_sensor = false;
        char sensor_addr_str[17];
        for (int k = 0; k < 8; k++) {
          sprintf(sensor_addr_str + (k * 2), "%02X",
                  ds18b20[i].sensors[j].addr[k]);
        }
        len = snprintf(buf, DTCM_BUF_SETTINGS_A,
            "{\"s_number\":\"%s\",\"t\":0.00,\"valid\":false,"
            "\"ut\":%.2f,\"lt\":%.2f,"
            "\"action_ut\":\"%s\",\"action_lt\":\"%s\",\"info\":\"%s\"}",
            sensor_addr_str, ds18b20[i].sensors[j].upt, ds18b20[i].sensors[j].lowt,
            ds18b20[i].sensors[j].actup, ds18b20[i].sensors[j].actlow,
            ds18b20[i].sensors[j].info);
        if (len <= 0 || len >= (int)DTCM_BUF_SETTINGS_A) continue;

        fresult = f_write(&USBHFile, buf, (UINT)len, &byteswritten);
        if (fresult != FR_OK)
          goto cleanup;
      }
    }
    // Close sensors array and pin object
    fresult = f_write(&USBHFile, "]}", strlen("]}"), &byteswritten);
    if (fresult != FR_OK)
      goto cleanup;
  }
  // Process DHT22 sensors in chunks
  for (int chunk_start = 0; chunk_start < MAX_DHT22_P;
       chunk_start += CHUNK_SIZE) {
    int chunk_end = chunk_start + CHUNK_SIZE;
    if (chunk_end > MAX_DHT22_P)
      chunk_end = MAX_DHT22_P;
    //        printf("Processing DHT22 sensors %d to %d\n", chunk_start,
    //        chunk_end-1);
    for (int j = chunk_start; j < chunk_end; j++) {
      if (dht22[j].typsensr != 2 || dht22[j].onoff == 0)
        continue;
      //            printf("Processing DHT22 sensor on pin %s\n", dht22[j].pin);
      // Add comma if not first pin
      if (!first_pin) {
        fresult = f_write(&USBHFile, ",", 1, &byteswritten);
        if (fresult != FR_OK)
          goto cleanup;
      }
      first_pin = false;
      // Create pin object
      len = snprintf(buf, DTCM_BUF_SETTINGS_A,
          "{\"id\":%d,\"pin\":\"%s\",\"typsensr\":2,\"numsens\":1,\"onoff\":%d",
          dht22[j].id, dht22[j].pin, dht22[j].onoff);
      if (len <= 0 || len >= (int)DTCM_BUF_SETTINGS_A) continue;

      fresult = f_write(&USBHFile, buf, (UINT)len, &byteswritten);
      if (fresult != FR_OK)
        goto cleanup;
      // Start sensors array
      fresult = f_write(&USBHFile, ",\"sensors\":[", strlen(",\"sensors\":["),
                        &byteswritten);
      if (fresult != FR_OK)
        goto cleanup;
      // Create DHT22 sensor object
      len = snprintf(buf, DTCM_BUF_SETTINGS_A,
          "{\"s_number\":\"DHT22\",\"t\":0.00,\"humidity\":0.00,\"valid\":false,"
          "\"ut\":%.2f,\"lt\":%.2f,"
          "\"action_ut\":\"%s\",\"action_lt\":\"%s\","
          "\"upphumid\":%.2f,\"humlolim\":%.2f,"
          "\"actuphum\":\"%s\",\"actlowhum\":\"%s\",\"info\":\"%s\"}",
          dht22[j].upt, dht22[j].lowt,
          dht22[j].actup, dht22[j].actlow,
          dht22[j].uph, dht22[j].lowh,
          dht22[j].actuh, dht22[j].actlh, dht22[j].info);
      if (len <= 0 || len >= (int)DTCM_BUF_SETTINGS_A) goto cleanup;

      fresult = f_write(&USBHFile, buf, (UINT)len, &byteswritten);
      if (fresult != FR_OK)
        goto cleanup;
      // Close sensors array and pin object
      fresult = f_write(&USBHFile, "]}", strlen("]}"), &byteswritten);
      if (fresult != FR_OK)
        goto cleanup;
    }
  }
  // Close pins array and root object
  const char *end_json = "]}";
  fresult = f_write(&USBHFile, end_json, strlen(end_json), &byteswritten);
cleanup:
  if (fresult != FR_OK) {
    printf("Error: Failed to write to onewire.ini (error: %d)\n", fresult);
  }
  f_close(&USBHFile);
  mark_slice_dirty(&g_ver_sensors);
  mark_slice_dirty(&g_ver_onewire);
  mark_slice_dirty(&g_ver_pins);
}
/***********************************************************************************************/

/************ Встроенный пул выражений условий (cond.ini) ************/

/* Слоты пула восстанавливаются в cond_pool через cond_intern(): дедупликация
 * та же, что и при записи из веба, поэтому повторная загрузка не размножает
 * одинаковые выражения. */
void GetCondPool() {
  FILINFO finfo;
  FRESULT fresult;

  cond_pool_clear();
  /* Ссылки из pintopin.ini/pid.ini ещё не загружены — GC обязан молчать,
   * иначе только что прочитанные выражения выглядели бы неиспользуемыми. */
  cond_pool_freeze(true);

  fresult = f_stat("cond.ini", &finfo);
  if (fresult != FR_OK) {
    LOG_SYSTEM("[USB] cond.ini not found");
    cond_pool_freeze(false);
    return;
  }
  if (finfo.fsize == 0) {
    LOG_SYSTEM("[USB] cond.ini is empty");
    cond_pool_freeze(false);
    return;
  }
  if (f_open(&USBHFile, "cond.ini", FA_READ) != FR_OK) {
    LOG_SYSTEM("[USB] Cannot open cond.ini");
    cond_pool_freeze(false);
    return;
  }

  char *buf = pvPortMalloc(finfo.fsize + 1);
  if (!buf) {
    LOG_SYSTEM("[USB] Out of memory reading cond.ini");
    f_close(&USBHFile);
    cond_pool_freeze(false);
    return;
  }

  UINT bytesRead;
  fresult = f_read(&USBHFile, buf, finfo.fsize, &bytesRead);
  f_close(&USBHFile);
  if (fresult != FR_OK || bytesRead == 0) {
    vPortFree(buf);
    cond_pool_freeze(false);
    return;
  }
  buf[bytesRead] = '\0';

  struct mg_str body = mg_str_n(buf, strlen(buf));
  int loaded = 0;
  int skipped = 0;
  int idver = 1;
  uint64_t shifted = 0; /* слоты пула, уже сдвинутые при миграции */
  bool first_elem = true;
  size_t pos = 0;
  struct mg_str key, elem;
  while ((pos = mg_json_next(body, pos, &key, &elem)) > 0) {
    if (first_elem) {
      idver = (int)mg_json_get_long(elem, "$.idver", 1);
      first_elem = false;
    }
    char *expr = mg_json_get_str(elem, "$.e");
    if (!expr) continue;
    uint8_t idx = cond_intern(expr);
    mg_free(expr);
    if (idx == COND_IDX_INVALID) {
      skipped++;
      continue;
    }
    if (idver < CONFIG_ID_VERSION && idx != COND_IDX_NONE &&
        !(shifted & (1ULL << idx))) {
      /* Сдвигаем ID в слоте пула (char[COND_LEN]) атомарно: при переполнении
       * слот не меняется. Маска не даёт сдвинуть слот дважды, если несколько
       * записей свернулись в него дедупликацией. */
      char *slot = (char *)cond_text(idx);
      if (slot)
        idm_shift_atomic(slot, COND_LEN, idm_shift_expr, "cond.ini expr", -1);
      shifted |= 1ULL << idx;
    }
    loaded++;
  }
  vPortFree(buf);
  cond_pool_freeze(false);
  LOG_SYSTEM("[USB] GetCondPool: loaded %d expressions (%d slots of %d, %d "
            "skipped)", loaded, cond_pool_used(), cond_pool_capacity(), skipped);
  if (my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
}

void SetCondPool() {
  UINT byteswritten;
  FRESULT fres;
  char buffer[JSON_BUF_SIZE];
  int saved = 0;

  if (f_open(&USBHFile, (const TCHAR *)"cond.ini",
             FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    LOG_SYSTEM("[USB] SetCondPool open failed");
    return;
  }
  fres = f_write(&USBHFile, "[", 1, &byteswritten);
  if (fres != FR_OK || byteswritten != 1) {
    LOG_SYSTEM("[USB] SetCondPool write '[' failed");
    f_close(&USBHFile);
    return;
  }
  {
    int len = snprintf(buffer, JSON_BUF_SIZE, "{\"idver\":%d}",
                       CONFIG_ID_VERSION);
    fres = f_write(&USBHFile, buffer, (UINT)len, &byteswritten);
    if (fres != FR_OK || (int)byteswritten != len) {
      LOG_SYSTEM("[USB] SetCondPool write idver failed");
      f_close(&USBHFile);
      return;
    }
  }

  for (int i = 1; i <= COND_POOL_TOTAL; i++) {
    const char *e = cond_text((uint8_t)i);
    if (e[0] == '\0') continue;
    char esc[2 * COND_LEN + 8];
    json_escape_str(esc, e, sizeof(esc));
    int len = snprintf(buffer, JSON_BUF_SIZE, "%s{\"i\":%d,\"e\":\"%s\"}",
                       ",", i, esc);
    if (len <= 0 || len >= JSON_BUF_SIZE) continue;
    fres = f_write(&USBHFile, buffer, (UINT)len, &byteswritten);
    if (fres != FR_OK || (int)byteswritten != len) {
      LOG_SYSTEM("[USB] SetCondPool write entry[%d] failed", i);
      break;
    }
    saved++;
  }
  fres = f_write(&USBHFile, "]", 1, &byteswritten);
  if (fres != FR_OK) LOG_SYSTEM("[USB] SetCondPool write ']' failed");

  f_sync(&USBHFile);
  f_close(&USBHFile);
  LOG_SYSTEM("[USB] SetCondPool: saved %d expressions", saved);
}

/***********************************************************************************************/

/************************** PID Config *********************************/
void GetPidConfig() {
  FILINFO finfo;
  FRESULT fresult;

  fresult = f_stat("pid.ini", &finfo);
  if (fresult != FR_OK) {
    printf("pid.ini not found, using defaults\r\n");
    return;
  }
  printf("pid.ini has size: %lu bytes\r\n", finfo.fsize);
  if (f_open(&USBHFile, "pid.ini", FA_READ) != FR_OK) {
    printf("ERROR: Cannot open pid.ini!\r\n");
    return;
  }

  char *buf = pvPortMalloc(finfo.fsize + 1);
  if (!buf) {
    printf("ERROR: Out of memory reading pid.ini\r\n");
    f_close(&USBHFile);
    return;
  }
  printf("heap: free=%u min=%u (pid alloc %lu)\r\n",
         (unsigned)xPortGetFreeHeapSize(), (unsigned)xPortGetMinimumEverFreeHeapSize(), (unsigned long)(finfo.fsize + 1));

  UINT bytesRead;
  fresult = f_read(&USBHFile, buf, finfo.fsize, &bytesRead);
  f_close(&USBHFile);
  if (fresult != FR_OK || bytesRead == 0) {
    vPortFree(buf);
    return;
  }
  buf[bytesRead] = '\0';

  /* Парсим JSON */
  struct mg_str body = mg_str_n(buf, strlen(buf));
  int pid_idver = (int)mg_json_get_long(body, "$.idver", 1);

  int arr_ofs = mg_json_get(body, "$.pid", NULL);
  if (arr_ofs < 0) {
    vPortFree(buf);
    if(my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  struct mg_str arr = mg_str_n(body.buf + arr_ofs, body.len - (size_t)arr_ofs);

  memset(PidConf, 0, sizeof(dbPidConf) * PID_MAX_SLOTS);

  int idx = 0;
  size_t pos = 0;
  struct mg_str key, elem;
  while (idx < PID_MAX_SLOTS && (pos = mg_json_next(arr, pos, &key, &elem)) > 0) {
    PidConf[idx].pwm_pin_id = (uint8_t)mg_json_get_long(elem, "$.pwm_pin_id", 0);
    PidConf[idx].selsens = (PidSensorType_e)mg_json_get_long(elem, "$.selsens", 0);
    PidConf[idx].sensor_pin_id = (uint8_t)mg_json_get_long(elem, "$.sensor_pin_id", 0);

    char *sernum = mg_json_get_str(elem, "$.sernum");
    if (sernum) {
      strncpy(PidConf[idx].sernum, sernum, sizeof(PidConf[idx].sernum) - 1);
      mg_free(sernum);
    }

    PidConf[idx].sensor_sub_idx = (uint8_t)mg_json_get_long(elem, "$.sensor_sub_idx", 0);
    PidConf[idx].preset = (uint8_t)mg_json_get_long(elem, "$.preset", 0);

    { double d;
      if (mg_json_get_num(elem, "$.tmpset", &d)) PidConf[idx].tmpset = (float)d;
      if (mg_json_get_num(elem, "$.Kp", &d)) PidConf[idx].Kp = (float)d;
      if (mg_json_get_num(elem, "$.Ki", &d)) PidConf[idx].Ki = (float)d;
      if (mg_json_get_num(elem, "$.Kd", &d)) PidConf[idx].Kd = (float)d;
      if (mg_json_get_num(elem, "$.bias", &d)) PidConf[idx].bias = (float)d;
      if (mg_json_get_num(elem, "$.lambda_factor", &d)) PidConf[idx].lambda_factor = (float)d;
      if (mg_json_get_num(elem, "$.temp_max", &d)) PidConf[idx].temp_max = (float)d;
      if (mg_json_get_num(elem, "$.temp_min", &d)) PidConf[idx].temp_min = (float)d;
      if (mg_json_get_num(elem, "$.tau", &d)) PidConf[idx].tau = (float)d;
      if (mg_json_get_num(elem, "$.K_gain", &d)) PidConf[idx].K_gain = (float)d;
    }

    PidConf[idx].Ts_ms = (uint16_t)mg_json_get_long(elem, "$.Ts_ms", 0);
    PidConf[idx].pwm_start = (uint8_t)mg_json_get_long(elem, "$.pwm_start", 0);
    PidConf[idx].pwm_max = (uint8_t)mg_json_get_long(elem, "$.pwm_max", 0);
    PidConf[idx].pause_sec = (uint16_t)mg_json_get_long(elem, "$.pause_sec", 0);

    char *info = mg_json_get_str(elem, "$.info");
    if (info) {
      strncpy(PidConf[idx].info, info, sizeof(PidConf[idx].info) - 1);
      mg_free(info);
    }

    PidConf[idx].onoff = (uint8_t)mg_json_get_long(elem, "$.onoff", 0);
    {
      long cv = mg_json_get_long(elem, "$.cond", 0);
      PidConf[idx].cond = (uint8_t)((cv < 0 || cv > COND_POOL_TOTAL) ? (COND_POOL_TOTAL + 1) : cv);
    }

    idx++;
  }
  vPortFree(buf);
  if (pid_idver < CONFIG_ID_VERSION) {
    idm_shift_pid();
    printf("[MIGRATE] pid.ini IDs shifted to v%d\r\n", CONFIG_ID_VERSION);
  }
  if(my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
  printf("[PID] Loaded %d slots from pid.ini\r\n", idx);
}


void SetPidConfig() {
  FRESULT fresult;
  UINT byteswritten;
  char *buf = (char *)dtcm_settings_b;
  int len = 0;

  fresult = f_open(&USBHFile, (const TCHAR *)"pid.ini",
                   FA_CREATE_ALWAYS | FA_WRITE);
  if (fresult != FR_OK) {
    printf("Error: Could not open pid.ini for writing\n");
    return;
  }

  /* Заголовок JSON */
  char start[64];
  int start_len = snprintf(start, sizeof(start),
                           "{\"idver\":%d,\"pid\":[", CONFIG_ID_VERSION);
  if (start_len <= 0 || start_len >= (int)sizeof(start))
    goto cleanup;
  fresult = f_write(&USBHFile, start, (UINT)start_len, &byteswritten);
  if (fresult != FR_OK) goto cleanup;

  bool first = true;
  for (int i = 0; i < PID_MAX_SLOTS; i++) {
    /* Сохраняем только слоты с данными (pwm_pin_id назначен или onoff) */
    if (PidConf[i].pwm_pin_id == 0 && PidConf[i].onoff == 0 &&
        PidConf[i].selsens == PID_SENS_NONE && PidConf[i].preset == 0) continue;

    if (!first) {
      fresult = f_write(&USBHFile, ",", 1, &byteswritten);
      if (fresult != FR_OK) goto cleanup;
    }
    first = false;

    len = snprintf(buf, DTCM_BUF_SETTINGS_B,
        "{\"pwm_pin_id\":%d,\"selsens\":%d,\"sensor_pin_id\":%d,"
        "\"sernum\":\"%s\",\"sensor_sub_idx\":%d,\"preset\":%d,"
        "\"tmpset\":%.2f,\"Kp\":%.4f,\"Ki\":%.6f,\"Kd\":%.4f,\"bias\":%.4f,"
        "\"Ts_ms\":%d,\"lambda_factor\":%.2f,"
        "\"pwm_start\":%d,\"pwm_max\":%d,"
        "\"temp_max\":%.2f,\"temp_min\":%.2f,\"pause_sec\":%d,"
        "\"tau\":%.2f,\"K_gain\":%.4f,"
        "\"info\":\"%s\",\"onoff\":%d,\"cond\":%d}",
        PidConf[i].pwm_pin_id, (int)PidConf[i].selsens, PidConf[i].sensor_pin_id,
        PidConf[i].sernum, PidConf[i].sensor_sub_idx, PidConf[i].preset,
        PidConf[i].tmpset, PidConf[i].Kp, PidConf[i].Ki, PidConf[i].Kd, PidConf[i].bias,
        PidConf[i].Ts_ms, PidConf[i].lambda_factor,
        PidConf[i].pwm_start, PidConf[i].pwm_max,
        PidConf[i].temp_max, PidConf[i].temp_min, PidConf[i].pause_sec,
        PidConf[i].tau, PidConf[i].K_gain,
        PidConf[i].info, PidConf[i].onoff, PidConf[i].cond);
    if (len <= 0 || len >= (int)DTCM_BUF_SETTINGS_B) continue;

    fresult = f_write(&USBHFile, buf, (UINT)len, &byteswritten);
    if (fresult != FR_OK) goto cleanup;
  }

  /* Закрываем массив и объект */
  const char *end = "]}";
  fresult = f_write(&USBHFile, end, strlen(end), &byteswritten);

cleanup:
  if (fresult != FR_OK) {
    printf("Error: Failed to write pid.ini (error: %d)\n", fresult);
  }
  mark_slice_dirty(&g_ver_pid);
  f_close(&USBHFile);
  printf("[PID] Config saved to pid.ini\r\n");
}
/***********************************************************************************************/

/************************** Zigbee Config *********************************/

bool zbee_is_valid_ieee(const char *s) {
  if (strlen(s) != 16) return false;
  for (int i = 0; i < 16; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return true;
}

void zbee_validate_ieee(char *ieee) {
  for (int i = 0; i < 16; i++) {
    if (ieee[i] == '\0') {
      while (i < 16) { ieee[i] = '0'; i++; }
      ieee[16] = '\0';
      break;
    }
    if ((ieee[i] < '0' || ieee[i] > '9') && (ieee[i] < 'A' || ieee[i] > 'F') && (ieee[i] < 'a' || ieee[i] > 'f')) {
      ieee[i] = '0';
    }
  }
}

void GetZigbeeConfig(void) {
  FILINFO finfo;
  FRESULT fresult;

  fresult = f_stat("zigbee.ini", &finfo);
  if (fresult != FR_OK) {
    printf("zigbee.ini not found, using defaults\r\n");
    return;
  }
  printf("zigbee.ini has size: %lu bytes\r\n", finfo.fsize);
  if (f_open(&USBHFile, "zigbee.ini", FA_READ) != FR_OK) {
    printf("ERROR: Cannot open zigbee.ini!\r\n");
    return;
  }

  char *buf = pvPortMalloc(finfo.fsize + 1);
  if (!buf) {
    printf("ERROR: Out of memory reading zigbee.ini\r\n");
    f_close(&USBHFile);
    return;
  }

  UINT bytesRead;
  fresult = f_read(&USBHFile, buf, finfo.fsize, &bytesRead);
  f_close(&USBHFile);
  if (fresult != FR_OK || bytesRead == 0) {
    vPortFree(buf);
    return;
  }
  buf[bytesRead] = '\0';

  /* Парсим JSON */
  struct mg_str body = mg_str_n(buf, strlen(buf));
  int zb_idver = (int)mg_json_get_long(body, "$.idver", 1);

  int arr_ofs = mg_json_get(body, "$.zigbee", NULL);
  if (arr_ofs < 0) {
    vPortFree(buf);
    if(my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
    return;
  }
  struct mg_str arr = mg_str_n(body.buf + arr_ofs, body.len - (size_t)arr_ofs);

  memset(ZigbeeConf, 0, sizeof(ZigbeeVirtualPin) * NUMZBEE);
  for (int i = 0; i < NUMZBEE; i++) {
    ZigbeeConf[i].action_pool_idx = ACTION_POOL_IDX_NONE;
  }

  int idx = 0;
  size_t pos = 0;
  struct mg_str key, elem;
  while (idx < NUMZBEE && (pos = mg_json_next(arr, pos, &key, &elem)) > 0) {
    char *ieee = mg_json_get_str(elem, "$.ieee");
    if (ieee) {
      strncpy(ZigbeeConf[idx].zbee_ieee, ieee, sizeof(ZigbeeConf[idx].zbee_ieee) - 1);
      zbee_validate_ieee(ZigbeeConf[idx].zbee_ieee);
      /* Нормализуем к нижнему регистру */
      for (int k = 0; k < 16; k++) {
        if (ZigbeeConf[idx].zbee_ieee[k] >= 'A' && ZigbeeConf[idx].zbee_ieee[k] <= 'F')
          ZigbeeConf[idx].zbee_ieee[k] += 32;
      }
      mg_free(ieee);
    }
    
    char *label = mg_json_get_str(elem, "$.label");
    if (label) {
      strncpy(ZigbeeConf[idx].zbee_label, label, sizeof(ZigbeeConf[idx].zbee_label) - 1);
      mg_free(label);
    }

    char *info = mg_json_get_str(elem, "$.info");
    if (info) {
      strncpy(ZigbeeConf[idx].info, info, sizeof(ZigbeeConf[idx].info) - 1);
      mg_free(info);
    }

    ZigbeeConf[idx].zbee_endpoint = (uint8_t)mg_json_get_long(elem, "$.endpoint",
        (int)mg_json_get_long(elem, "$.ep", 1));
    /* Читаем clusters как сырой JSON-массив [6,8,768] — mg_json_get_str не работает с массивами */
    {
      int cl_len = 0;
      int cl_off = mg_json_get(elem, "$.clusters", &cl_len);
      if (cl_off >= 0 && cl_len > 0 && cl_len < 64) {
        char cl_raw[64];
        memcpy(cl_raw, elem.buf + cl_off, cl_len);
        cl_raw[cl_len] = '\0';
        ZigbeeConf[idx].cluster_flags = clusters_json_to_flags(cl_raw);
      } else {
        ZigbeeConf[idx].cluster_flags = ZBEE_CL_ONOFF;
      }
    }
    ZigbeeConf[idx].zbee_attribute = (uint16_t)mg_json_get_long(elem, "$.attr", 0);
    ZigbeeConf[idx].onoff = (uint8_t)mg_json_get_long(elem, "$.onoff", 1);
    ZigbeeConf[idx].dvalue = (int)mg_json_get_long(elem, "$.dvalue", 0);
    ZigbeeConf[idx].color_hex = (uint32_t)mg_json_get_long(elem, "$.color_hex", 0xFFAA00);
    ZigbeeConf[idx].state = (uint8_t)mg_json_get_long(elem, "$.state", 0);
    /* topin всегда 11 для Zigbee устройств */
    ZigbeeConf[idx].topin = 11;
    ZigbeeConf[idx].ep = (uint16_t)mg_json_get_long(elem, "$.ep", 0);
    ZigbeeConf[idx].ep_onoff = (uint16_t)mg_json_get_long(elem, "$.ep_onoff", 0);
    ZigbeeConf[idx].ep_brightness = (uint16_t)mg_json_get_long(elem, "$.ep_brightness", 0);
    ZigbeeConf[idx].ep_color = (uint16_t)mg_json_get_long(elem, "$.ep_color", 0);
    ZigbeeConf[idx].zbee_role = (uint8_t)mg_json_get_long(elem, "$.role", 0);

    /* Читаем sclick/dclick/lpress для кнопок через пул */
    char *sclick = mg_json_get_str(elem, "$.sclick");
    char *dclick = mg_json_get_str(elem, "$.dclick");
    char *lpress = mg_json_get_str(elem, "$.lpress");
    if (ZigbeeConf[idx].zbee_role == ZBEE_ROLE_TRIGGER || (sclick && sclick[0]) || (dclick && dclick[0]) || (lpress && lpress[0])) {
      if (ZigbeeConf[idx].action_pool_idx == ACTION_POOL_IDX_NONE) {
        ZigbeeConf[idx].action_pool_idx = zbee_action_alloc();
      }
      uint8_t aidx = ZigbeeConf[idx].action_pool_idx;
      if (aidx < NUMACTIONPOOL) {
        if (sclick) {
          strncpy(ZigbeeActionPoolArr[aidx].sclick, sclick, sizeof(ZigbeeActionPoolArr[aidx].sclick) - 1);
          ZigbeeActionPoolArr[aidx].sclick[sizeof(ZigbeeActionPoolArr[aidx].sclick) - 1] = '\0';
          if (zb_idver < CONFIG_ID_VERSION)
            idm_shift_atomic(ZigbeeActionPoolArr[aidx].sclick,
                             sizeof(ZigbeeActionPoolArr[aidx].sclick),
                             idm_shift_action, "zigbee.ini sclick", idx);
        }
        if (dclick) {
          strncpy(ZigbeeActionPoolArr[aidx].dclick, dclick, sizeof(ZigbeeActionPoolArr[aidx].dclick) - 1);
          ZigbeeActionPoolArr[aidx].dclick[sizeof(ZigbeeActionPoolArr[aidx].dclick) - 1] = '\0';
          if (zb_idver < CONFIG_ID_VERSION)
            idm_shift_atomic(ZigbeeActionPoolArr[aidx].dclick,
                             sizeof(ZigbeeActionPoolArr[aidx].dclick),
                             idm_shift_action, "zigbee.ini dclick", idx);
        }
        if (lpress) {
          strncpy(ZigbeeActionPoolArr[aidx].lpress, lpress, sizeof(ZigbeeActionPoolArr[aidx].lpress) - 1);
          ZigbeeActionPoolArr[aidx].lpress[sizeof(ZigbeeActionPoolArr[aidx].lpress) - 1] = '\0';
          if (zb_idver < CONFIG_ID_VERSION)
            idm_shift_atomic(ZigbeeActionPoolArr[aidx].lpress,
                             sizeof(ZigbeeActionPoolArr[aidx].lpress),
                             idm_shift_action, "zigbee.ini lpress", idx);
        }
      }
    }
    if (sclick) mg_free(sclick);
    if (dclick) mg_free(dclick);
    if (lpress) mg_free(lpress);

    ZigbeeConf[idx].vbtn_mode = (uint8_t)mg_json_get_long(elem, "$.vbtn_mode", 0);

    char *pt_single = mg_json_get_str(elem, "$.pt_single");
    if (pt_single) {
      strncpy(ZigbeeConf[idx].pt_single, pt_single, sizeof(ZigbeeConf[idx].pt_single) - 1);
      mg_free(pt_single);
    }

    char *pt_double = mg_json_get_str(elem, "$.pt_double");
    if (pt_double) {
      if (ZigbeeConf[idx].zbee_role != ZBEE_ROLE_SWITCH)
        strncpy(ZigbeeConf[idx].pt_double, pt_double, sizeof(ZigbeeConf[idx].pt_double) - 1);
      mg_free(pt_double);
    }

    char *pt_long = mg_json_get_str(elem, "$.pt_long");
    if (pt_long) {
      if (ZigbeeConf[idx].zbee_role != ZBEE_ROLE_SWITCH)
        strncpy(ZigbeeConf[idx].pt_long, pt_long, sizeof(ZigbeeConf[idx].pt_long) - 1);
      mg_free(pt_long);
    }

    /* switch_payload_on/off — payload'ы ON/OFF для Zigbee-выключателя (Switch).
     * Раньше не читались из zigbee.ini: после ребута оба поля оставались
     * пустыми ("" после общего memset(ZigbeeConf, 0, ...) выше), из-за чего
     * mqtt_zigbee_trigger_handler() переставал распознавать явный OFF-payload
     * и переключатель "вырождался" в тумблер только по ON-payload —
     * логика менялась по сравнению с состоянием сразу после обучения. */
    char *switch_payload_on = mg_json_get_str(elem, "$.switch_payload_on");
    if (switch_payload_on) {
      if (ZigbeeConf[idx].zbee_role == ZBEE_ROLE_SWITCH)
        strncpy(ZigbeeConf[idx].switch_payload_on, switch_payload_on,
                sizeof(ZigbeeConf[idx].switch_payload_on) - 1);
      mg_free(switch_payload_on);
    }

    char *switch_payload_off = mg_json_get_str(elem, "$.switch_payload_off");
    if (switch_payload_off) {
      if (ZigbeeConf[idx].zbee_role == ZBEE_ROLE_SWITCH)
        strncpy(ZigbeeConf[idx].switch_payload_off, switch_payload_off,
                sizeof(ZigbeeConf[idx].switch_payload_off) - 1);
      mg_free(switch_payload_off);
    }

    /* Читаем dimmer поля */
    ZigbeeConf[idx].dimmer_min = (uint16_t)mg_json_get_long(elem, "$.dimmer_min", 0);
    ZigbeeConf[idx].dimmer_max = (uint16_t)mg_json_get_long(elem, "$.dimmer_max", 0);
    ZigbeeConf[idx].dimmer_cluster = (uint16_t)mg_json_get_long(elem, "$.dimmer_cluster", 0x0008);
    ZigbeeConf[idx].dimmer_attr = (uint8_t)mg_json_get_long(elem, "$.dimmer_attr", 0);
    ZigbeeConf[idx].device_type_override = (uint8_t)mg_json_get_long(elem, "$.override", 0);
    ZigbeeConf[idx].sec_send_sms = (uint8_t)mg_json_get_long(elem, "$.sec_sms", 0);
    /* Power On State: в старых zigbee.ini ключа нет, 0 трактуется как NONE */
    ZigbeeConf[idx].ponr = (uint8_t)mg_json_get_long(elem, "$.ponr", PONR_LEGACY);

    idx++;
  }

  vPortFree(buf);
  if (zb_idver < CONFIG_ID_VERSION)
    printf("[MIGRATE] zigbee.ini IDs shifted to v%d\r\n", CONFIG_ID_VERSION);
  if(my_DgnTaskHandle) xTaskNotifyGive(my_DgnTaskHandle);
  printf("[ZIGBEE] Loaded %d slots from zigbee.ini\r\n", idx);
  /* Сохранённые payload-строки приводим к текущей таблице алиасов
   * (конфиги, обученные до введения алиасов, хранят полные имена) */
  zbee_alias_migrate_stored();
}

void SetZigbeeConfig(void) {
  FRESULT fresult;
  UINT byteswritten;
  char *buf = (char *)dtcm_settings_c;
  int len = 0;

  fresult = f_open(&USBHFile, (const TCHAR *)"zigbee.ini",
                   FA_CREATE_ALWAYS | FA_WRITE);
  if (fresult != FR_OK) {
    printf("Error: Could not open zigbee.ini for writing\n");
    return;
  }

  char start[64];
  int start_len = snprintf(start, sizeof(start),
                           "{\"idver\":%d,\"zigbee\":[", CONFIG_ID_VERSION);
  if (start_len <= 0 || start_len >= (int)sizeof(start)) goto cleanup;
  fresult = f_write(&USBHFile, start, (UINT)start_len, &byteswritten);
  if (fresult != FR_OK) goto cleanup;

  bool first = true;
  static char clbuf[32];
  for (int i = 0; i < NUMZBEE; i++) {
    // Сохраняем только валидные записи с IEEE-адресом
    if (ZigbeeConf[i].zbee_ieee[0] == '\0') continue;

    if (!first) {
      fresult = f_write(&USBHFile, ",", 1, &byteswritten);
      if (fresult != FR_OK) goto cleanup;
    }
    first = false;

    clusters_flags_to_json(ZigbeeConf[i].cluster_flags, clbuf, sizeof(clbuf));
    len = snprintf(buf, DTCM_BUF_SETTINGS_C,
        "{\"ieee\":\"%s\",\"endpoint\":%d,\"clusters\":%s,\"attr\":%d,"
        "\"label\":\"%s\",\"onoff\":%d,\"dvalue\":%d,\"color_hex\":%u,"
        "\"state\":%d,\"topin\":%d,\"info\":\"%s\","
        "\"ep\":%d,\"ep_onoff\":%d,\"ep_brightness\":%d,\"ep_color\":%d,"
        "\"role\":%d,"
        "\"sclick\":\"%s\",\"dclick\":\"%s\",\"lpress\":\"%s\","
        "\"vbtn_mode\":%d,"
        "\"pt_single\":\"%s\",\"pt_double\":\"%s\",\"pt_long\":\"%s\","
        "\"switch_payload_on\":\"%s\",\"switch_payload_off\":\"%s\","
        "\"dimmer_min\":%d,\"dimmer_max\":%d,\"dimmer_cluster\":%d,\"dimmer_attr\":%d,"
        "\"override\":%d,\"sec_sms\":%d,\"ponr\":%d}",
        ZigbeeConf[i].zbee_ieee, ZigbeeConf[i].zbee_endpoint, clbuf,
        ZigbeeConf[i].zbee_attribute, ZigbeeConf[i].zbee_label, ZigbeeConf[i].onoff,
        ZigbeeConf[i].dvalue, (unsigned)ZigbeeConf[i].color_hex,
        ZigbeeConf[i].state, ZigbeeConf[i].topin, ZigbeeConf[i].info,
        ZigbeeConf[i].ep, ZigbeeConf[i].ep_onoff,
        ZigbeeConf[i].ep_brightness, ZigbeeConf[i].ep_color,
        ZigbeeConf[i].zbee_role,
        zbee_action_sclick(i), zbee_action_dclick(i), zbee_action_lpress(i),
        ZigbeeConf[i].vbtn_mode,
        ZigbeeConf[i].pt_single,
        (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH) ? "" : ZigbeeConf[i].pt_double,
        (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH) ? "" : ZigbeeConf[i].pt_long,
        (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH) ? ZigbeeConf[i].switch_payload_on : "",
        (ZigbeeConf[i].zbee_role == ZBEE_ROLE_SWITCH) ? ZigbeeConf[i].switch_payload_off : "",
        ZigbeeConf[i].dimmer_min, ZigbeeConf[i].dimmer_max,
        ZigbeeConf[i].dimmer_cluster, ZigbeeConf[i].dimmer_attr,
        ZigbeeConf[i].device_type_override,
        ZigbeeConf[i].sec_send_sms, ZigbeeConf[i].ponr);
    if (len <= 0 || len >= (int)DTCM_BUF_SETTINGS_C) continue;

    fresult = f_write(&USBHFile, buf, (UINT)len, &byteswritten);
    if (fresult != FR_OK) goto cleanup;
  }

  const char *end = "]}";
  fresult = f_write(&USBHFile, end, strlen(end), &byteswritten);

cleanup:
  if (fresult != FR_OK) {
    printf("Error: Failed to write zigbee.ini (error: %d)\n", fresult);
  }
  extern volatile uint32_t g_ver_zigbee;
  extern volatile uint32_t g_ver_select;
  extern volatile uint32_t g_ver_button;
  mark_slice_dirty(&g_ver_zigbee);
  mark_slice_dirty(&g_ver_select);
  mark_slice_dirty(&g_ver_button);
  f_close(&USBHFile);
  printf("[ZIGBEE] Config saved to zigbee.ini\r\n");
}
/***********************************************************************************************/

/*********************** Power On State (ponr) ***********************
 * Режим начального состояния выходов после перезагрузки (как PowerOnState в
 * Tasmota). Значения PONR_* - в db.h.
 *
 * Хранение:
 *  - режим: поле ponr в pins.ini (физические пины) и zigbee.ini (Zigbee);
 *  - "последнее состояние": маленькая запись (битовые карты Device и Zigbee,
 *    dvalue/onoff PWM и onoff энкодеров) в двух файлах на USB-флешке:
 *    laststate.ini и laststate2.ini. Пишутся по очереди, у каждой записи есть
 *    номер и CRC32; при старте берётся самая новая валидная. Недописанный
 *    файл при потере питания предыдущую копию не портит.
 *  - Политика записи: 1,5 с тишины после изменения, не чаще раза в 10 с, при
 *    непрерывных изменениях (fade, энкодер) не реже раза в 30 с. Изменение
 *    не теряется: флаг остаётся, пока состояние не записано.
 *  - Перед плановым reset (mg_device_reset) состояние дописывается принудительно.
 *  - Zerg_Flash (0x081E0000, сектор 23 Bank 2) НЕ используется для этого:
 *    он целиком занят 46 слотами HTTPSsettings и разделён с загрузчиком.
 */
extern osMessageQueueId_t outputQueueHandle;
extern volatile bool mqtt_connected_reported;


volatile uint8_t g_ponr_boot_pass = 0;


#define PONR_PIN_BYTES   ((NUMPIN + 7) / 8)
#define PONR_ZBEE_BYTES  ((NUMZBEE + 7) / 8)


#define PONR_FILE_A        "last.ini"
#define PONR_FILE_B        "last2.ini"
#define PONR_FILE_BUF      (2 * (PONR_PIN_BYTES + PONR_ZBEE_BYTES + 2 * NUMPIN) + 192)


#define PONR_QUIET_MS      1500u   /* тишина после последнего изменения */
#define PONR_MIN_GAP_MS    10000u  /* минимум между двумя записями на флешку */
#define PONR_MAX_WAIT_MS   30000u  /* потолок ожидания при непрерывных изменениях */
#define PONR_FLUSH_WAIT_MS 1500u   /* сколько ждать запись перед плановым reset */


static uint8_t s_last_pin[PONR_PIN_BYTES];
static uint8_t s_last_zbee[PONR_ZBEE_BYTES];


/* Состояние PWM-строк и строк энкодера (для режима LAST):
 * s_w_dv - dvalue 0..100 (для энкодера не используется),
 * s_w_fl - бит0: включено, бит1: запись валидна. */
#define PONR_W_ON    0x01u
#define PONR_W_VALID 0x02u
static uint8_t s_w_dv[NUMPIN];
static uint8_t s_w_fl[NUMPIN];


/* Текущая запись на флешке */
static uint32_t s_ls_seq = 0;
static uint8_t  s_ls_next_slot = 0;


/* Политика записи */
static volatile bool     s_dirty = false;
static volatile bool     s_wr_pending = false;
static volatile bool     s_written_once = false;
static volatile uint32_t s_dirty_since = 0;
static volatile uint32_t s_dirty_chg = 0;
static volatile uint32_t s_last_write_tick = 0;
static bool              s_wr_fail_logged = false;


/* Снимок того, что лежит в последнем успешно записанном (или загруженном при
 * старте) файле состояния. Нужен, чтобы не писать файл, если текущее состояние
 * ничем не отличается от уже сохранённого. Меняется только в задаче USB, под
 * критической секцией (читается из InputTask). */
static uint8_t s_saved_pin[PONR_PIN_BYTES];
static uint8_t s_saved_zbee[PONR_ZBEE_BYTES];
static uint8_t s_saved_dv[NUMPIN];
static uint8_t s_saved_fl[NUMPIN];
static bool    s_saved_valid = false;


static inline bool ponr_bm_get(const uint8_t *b, int i) {
  return ((b[i >> 3] >> (i & 7)) & 1u) != 0;
}
static inline void ponr_bm_set(uint8_t *b, int i, bool v) {
  if (v) b[i >> 3] |= (uint8_t)(1u << (i & 7));
  else   b[i >> 3] &= (uint8_t)~(1u << (i & 7));
}


static void ponr_mark_dirty(uint32_t now) {
  if (!s_dirty) s_dirty_since = now;
  s_dirty_chg = now;
  s_dirty = true;
}


static void ponr_w_update(int i, uint8_t dv, uint8_t fl, bool *changed) {
  if (s_w_dv[i] != dv || s_w_fl[i] != fl) {
    s_w_dv[i] = dv;
    s_w_fl[i] = fl;
    *changed = true;
  }
}


/* true, если выход out_id привязан к физическому выключателю (Switch, topin == 3) */
static bool ponr_is_switch_output(int out_id) {
  if (out_id < 0) return false;
  for (int a = 0; a < NUMPINLINKS; a++) {
    if (PinsLinks[a].idout != (short)(out_id + 1)) continue;
    int in = PinsLinks[a].idin;
    if (IsPinId(in) && PinsConf[in - 1].topin == 3) return true;
  }
  return false;
}


/* Эффективный режим физического пина. Значения 0 и 1 (старые ini) трактуются
 * как раньше: Device, привязанный к выключателю, следует за выключателем,
 * остальные Device стартуют выключенными; PWM восстанавливает сохранённое
 * значение (LAST). */
uint8_t ponr_eff_pin(int i) {
  if (i < 0 || i >= NUMPIN) return PONR_OFF;
  uint8_t t = PinsConf[i].topin;
  uint8_t v = PinsConf[i].ponr;
  if (t != 2 && t != 5) return v;
  if (v < PONR_OFF || v > PONR_NONE) {
    if (t == 2) return ponr_is_switch_output(i) ? PONR_SWITCH : PONR_OFF;
    return PONR_LAST;
  }
  if (t == 5 && v > PONR_LAST) return PONR_LAST;  /* PWM: только OFF / ON / LAST */
  if (t == 2 && v == PONR_NONE) return PONR_OFF;  /* физический выход обязан иметь уровень */
  return v;
}


/* Эффективный режим Zigbee-слота: по умолчанию NONE (ничего не делать). */
uint8_t ponr_eff_zbee(int zbi) {
  if (zbi < 0 || zbi >= NUMZBEE) return PONR_NONE;
  uint8_t v = ZigbeeConf[zbi].ponr;
  return (v < PONR_OFF || v > PONR_NONE) ? PONR_NONE : v;
}


/* Режим для любого id выхода (физический пин или Zigbee-слот) */
uint8_t ponr_eff_out(int id) {
  if (IsPinId(id)) return ponr_eff_pin(id - 1);
  if (IsZigbeePin(id)) return ponr_eff_zbee(ZbeeIdx(id));
  return PONR_OFF;
}


/* Режим для строки энкодера (topin 8): собственное значение, если оно новое;
 * иначе значение первого привязанного PWM; иначе LAST. */
uint8_t ponr_eff_enc(int enc_id) {
  if (enc_id < 0 || enc_id >= NUMPIN) return PONR_LAST;
  /* Источник правды - режим привязанного PWM-выхода (тот же, что на странице
   * Select pin(s) и в ponr_boot_prepare). Собственное поле энкодера - запасной
   * вариант, только если ни один PWM-выход к энкодеру не привязан. */
  for (int a = 0; a < NUMPINLINKS; a++) {
    if (PinsLinks[a].idin != (short)(enc_id + 1)) continue;
    int out = PinsLinks[a].idout;
    if (IsPinId(out) && PinsConf[out - 1].topin == 5) return ponr_eff_pin(out - 1);
  }
  uint8_t v = PinsConf[enc_id].ponr;
  if (v >= PONR_OFF && v <= PONR_LAST) return v;
  return PONR_LAST;
}


/* Проверка значения, пришедшего из веба. topin: 2 Device, 5 PWM, 11 Zigbee. */
uint8_t ponr_sanitize(int topin, long v) {
  if (topin == 11) return (v >= PONR_OFF && v <= PONR_NONE) ? (uint8_t)v : PONR_NONE;
  if (topin == 5)  return (v >= PONR_OFF && v <= PONR_LAST) ? (uint8_t)v : PONR_LAST;
  if (v == PONR_NONE) return PONR_OFF;
  return (v >= PONR_OFF && v <= PONR_SWITCH) ? (uint8_t)v : PONR_OFF;
}


/* Последнее сохранённое состояние физического выхода (для InitPin) */
bool ponr_last_get(int i) {
  return (i >= 0 && i < NUMPIN) && ponr_bm_get(s_last_pin, i);
}


/* true, если хотя бы один выход сейчас работает в режиме LAST (физический
 * Device/PWM, энкодер с привязанным PWM или Zigbee-слот). Если таких выходов
 * нет (все в режимах Nothing / Off / On / Switch), состояние на флешку писать
 * незачем: при старте оно никому не нужно. */
static bool ponr_any_last(void) {
  for (int i = 0; i < NUMPIN; i++) {
    uint8_t t = PinsConf[i].topin;
    if (t == 2 || t == 5) {
      if (ponr_eff_pin(i) == PONR_LAST) return true;
    } else if (t == 8) {
      if (ponr_eff_enc(i) == PONR_LAST) return true;
    }
  }
  for (int z = 0; z < NUMZBEE; z++) {
    if (ZigbeeConf[z].topin == 11 && ponr_eff_zbee(z) == PONR_LAST) return true;
  }
  return false;
}


/* true, если рабочие таблицы состояния отличаются от записанных на флешку.
 * Пока ни одного файла не загружено и не записано - считаем, что отличаются. */
static bool ponr_differs_from_saved(void) {
  bool diff;
  taskENTER_CRITICAL();
  diff = !s_saved_valid ||
         memcmp(s_saved_pin, s_last_pin, sizeof(s_last_pin)) != 0 ||
         memcmp(s_saved_zbee, s_last_zbee, sizeof(s_last_zbee)) != 0 ||
         memcmp(s_saved_dv, s_w_dv, sizeof(s_w_dv)) != 0 ||
         memcmp(s_saved_fl, s_w_fl, sizeof(s_w_fl)) != 0;
  taskEXIT_CRITICAL();
  return diff;
}


/* Запись нужна, только если есть выход в режиме LAST и его состояние
 * действительно отличается от сохранённого. */
static bool ponr_write_needed(void) {
  return ponr_any_last() && ponr_differs_from_saved();
}


/* Фильтр начального прохода по выключателям: на старте положение выключателя
 * применяется только к физическим выходам с режимом SWITCH. */
bool ponr_boot_pass_allows(int out_id) {
  return IsPinId(out_id) && ponr_eff_pin(out_id - 1) == PONR_SWITCH;
}


/* Подготовка состояния PWM и энкодеров до настройки таймеров (вызывается из
 * InitPin). OFF/ON закрывают/открывают рубильник энкодера, LAST возвращает
 * сохранённые dvalue и onoff. Для PWM-строки без энкодера onoff меняется
 * только у строк с битом PWMF_SWITCH (старые PWM для cron/PID не трогаем). */
void ponr_boot_prepare(void) {
  for (int i = 0; i < NUMPIN; i++) {
    if (PinsConf[i].topin != 5) continue;
    uint8_t pm = ponr_eff_pin(i);
    bool has_enc = false;
    for (int a = 0; a < NUMPINLINKS; a++) {
      if (PinsLinks[a].idout != (short)(i + 1)) continue;
      int e = PinsLinks[a].idin;
      if (!IsPinId(e) || PinsConf[e - 1].topin != 8) continue;
      has_enc = true;
      int ei = e - 1;
      if (pm == PONR_OFF) {
        PinsConf[ei].onoff = 0;
      } else if (pm == PONR_ON) {
        PinsConf[ei].onoff = 1;
      } else if (pm == PONR_LAST && (s_w_fl[ei] & PONR_W_VALID)) {
        PinsConf[ei].onoff = (s_w_fl[ei] & PONR_W_ON) ? 1 : 0;
      }
    }
    if (pm == PONR_LAST && (s_w_fl[i] & PONR_W_VALID)) {
      PinsConf[i].dvalue = (s_w_dv[i] <= 100) ? s_w_dv[i] : 100;
      if (!has_enc && (PinsConf[i].pwm_flags & PWMF_SWITCH))
        PinsConf[i].onoff = (s_w_fl[i] & PONR_W_ON) ? 1 : 0;
    }
  }
}


/* Положение физического выключателя, привязанного к выходу out_id:
 * 1 - замкнут (ON), 0 - разомкнут (OFF), -1 - выключателя нет. */
static int ponr_switch_position(int out_id) {
  for (int a = 0; a < NUMPINLINKS; a++) {
    if (PinsLinks[a].idout != (short)out_id) continue;
    int in = PinsLinks[a].idin;
    if (!IsPinId(in)) continue;
    if (PinsConf[in - 1].topin != 3 || PinsConf[in - 1].onoff == 0) continue;
    if (!cond_eval_ref(PinsLinks[a].cond)) continue;
    return (HAL_GPIO_ReadPin(PinsInfo[in - 1].gpio_name, PinsInfo[in - 1].hal_pin) == GPIO_PIN_RESET) ? 1 : 0;
  }
  return -1;
}


/* ---- Файлы состояния: {"v":2,"q":<номер>,"p":"<hex>","z":"<hex>",
 *      "d":"<hex>","f":"<hex>","c":"<crc32 hex>"} ---- */
static void ponr_hex_encode(const uint8_t *src, int n, char *dst) {
  static const char d[] = "0123456789abcdef";
  for (int i = 0; i < n; i++) {
    dst[2 * i]     = d[src[i] >> 4];
    dst[2 * i + 1] = d[src[i] & 15];
  }
  dst[2 * n] = '\0';
}


static int ponr_hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}


/* Строгая проверка: длина ровно 2*n и только hex-символы */
static bool ponr_hex_decode_n(const char *s, uint8_t *dst, int n) {
  if (s == NULL || (int)strlen(s) != 2 * n) return false;
  for (int i = 0; i < n; i++) {
    int hi = ponr_hex_nibble(s[2 * i]);
    int lo = ponr_hex_nibble(s[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    dst[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}


static uint32_t ponr_crc32(uint32_t crc, const uint8_t *p, size_t n) {
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++)
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
  }
  return ~crc;
}


static uint32_t ponr_payload_crc(uint32_t seq, const uint8_t *pp, const uint8_t *zz,
                                 const uint8_t *dv, const uint8_t *fl) {
  uint32_t c = ponr_crc32(0, (const uint8_t *)&seq, sizeof(seq));
  c = ponr_crc32(c, pp, PONR_PIN_BYTES);
  c = ponr_crc32(c, zz, PONR_ZBEE_BYTES);
  c = ponr_crc32(c, dv, NUMPIN);
  c = ponr_crc32(c, fl, NUMPIN);
  return c;
}


typedef struct {
  bool     legacy;  /* старый формат (только p и z), без CRC */
  uint32_t seq;
  uint8_t  pp[PONR_PIN_BYTES];
  uint8_t  zz[PONR_ZBEE_BYTES];
  uint8_t  dv[NUMPIN];
  uint8_t  fl[NUMPIN];
} ponr_rec_t;


static bool ponr_read_rec(const char *name, ponr_rec_t *r) {
  static char buf[PONR_FILE_BUF];
  FILINFO finfo;
  UINT br = 0;


  memset(r, 0, sizeof(*r));
  if (f_stat(name, &finfo) != FR_OK || finfo.fsize == 0 ||
      finfo.fsize >= sizeof(buf)) {
    return false;
  }
  if (f_open(&USBHFile, name, FA_READ) != FR_OK) return false;
  FRESULT fr = f_read(&USBHFile, buf, (UINT)finfo.fsize, &br);
  f_close(&USBHFile);
  if (fr != FR_OK || br == 0) return false;
  buf[br] = '\0';


  struct mg_str body = mg_str_n(buf, br);
  long ver = mg_json_get_long(body, "$.v", 1);
  char *hp = mg_json_get_str(body, "$.p");
  char *hz = mg_json_get_str(body, "$.z");
  bool ok = (hp != NULL) && (hz != NULL) &&
            ponr_hex_decode_n(hp, r->pp, PONR_PIN_BYTES) &&
            ponr_hex_decode_n(hz, r->zz, PONR_ZBEE_BYTES);


  if (ok && ver >= 2) {
    char *hd = mg_json_get_str(body, "$.d");
    char *hf = mg_json_get_str(body, "$.f");
    char *hc = mg_json_get_str(body, "$.c");
    ok = (hd != NULL) && (hf != NULL) && (hc != NULL) &&
         ponr_hex_decode_n(hd, r->dv, NUMPIN) &&
         ponr_hex_decode_n(hf, r->fl, NUMPIN);
    if (ok) {
      r->seq = (uint32_t)mg_json_get_long(body, "$.q", 0);
      uint32_t crc = (uint32_t)strtoul(hc, NULL, 16);
      ok = (crc == ponr_payload_crc(r->seq, r->pp, r->zz, r->dv, r->fl));
    }
    if (hd) mg_free(hd);
    if (hf) mg_free(hf);
    if (hc) mg_free(hc);
  } else if (ok) {
    r->legacy = true;
  }
  if (hp) mg_free(hp);
  if (hz) mg_free(hz);
  return ok;
}


void GetLastState(void) {
  static ponr_rec_t rec[2];
  bool ok0 = ponr_read_rec(PONR_FILE_A, &rec[0]);
  bool ok1 = ponr_read_rec(PONR_FILE_B, &rec[1]);
  int pick = -1;
  if (ok0 && ok1) pick = (rec[1].seq > rec[0].seq) ? 1 : 0;
  else if (ok0)   pick = 0;
  else if (ok1)   pick = 1;
  if (pick < 0) return;


  memcpy(s_last_pin, rec[pick].pp, sizeof(s_last_pin));
  memcpy(s_last_zbee, rec[pick].zz, sizeof(s_last_zbee));
  if (!rec[pick].legacy) {
    memcpy(s_w_dv, rec[pick].dv, sizeof(s_w_dv));
    memcpy(s_w_fl, rec[pick].fl, sizeof(s_w_fl));
  }
  s_ls_seq = rec[pick].seq;
  /* То, что загружено с флешки, и есть сохранённое состояние */
  memcpy(s_saved_pin, s_last_pin, sizeof(s_saved_pin));
  memcpy(s_saved_zbee, s_last_zbee, sizeof(s_saved_zbee));
  memcpy(s_saved_dv, s_w_dv, sizeof(s_saved_dv));
  memcpy(s_saved_fl, s_w_fl, sizeof(s_saved_fl));
  s_saved_valid = true;
  s_ls_next_slot = (pick == 0) ? 1 : 0;
  printf("[SYSTEM] PONR state loaded from %s, seq=%lu\r\n",
         pick == 0 ? PONR_FILE_A : PONR_FILE_B, (unsigned long)s_ls_seq);
}


/* Вызывается из задачи USB (usbnum == 9). Пишет в тот слот, который НЕ является
 * самой новой валидной копией, поэтому предыдущая копия остаётся целой, даже
 * если питание пропадёт посреди записи. */
void SetLastState(void) {
	static uint8_t pp[PONR_PIN_BYTES];
	static uint8_t zz[PONR_ZBEE_BYTES];
	static uint8_t dv[NUMPIN];
	static uint8_t fl[NUMPIN];
	static char hp[2 * PONR_PIN_BYTES + 1];
	static char hz[2 * PONR_ZBEE_BYTES + 1];
	static char hd[2 * NUMPIN + 1];
	static char hf[2 * NUMPIN + 1];
	static char buf[PONR_FILE_BUF];

	taskENTER_CRITICAL();
	memcpy(pp, s_last_pin, sizeof(pp));
	memcpy(zz, s_last_zbee, sizeof(zz));
	memcpy(dv, s_w_dv, sizeof(dv));
	memcpy(fl, s_w_fl, sizeof(fl));
	taskEXIT_CRITICAL();

	/* Страховка: если копия на флешке уже совпадает с текущим состоянием,
	 * файл не перезаписываем (лишний цикл записи USB-накопителя). */
	if (s_saved_valid &&
	    memcmp(pp, s_saved_pin, sizeof(pp)) == 0 &&
	    memcmp(zz, s_saved_zbee, sizeof(zz)) == 0 &&
	    memcmp(dv, s_saved_dv, sizeof(dv)) == 0 &&
	    memcmp(fl, s_saved_fl, sizeof(fl)) == 0) {
		printf("[SYSTEM] PONR state unchanged, write skipped\r\n");
		s_wr_pending = false;
		return;
	}

	uint32_t seq = s_ls_seq + 1;
	uint32_t crc = ponr_payload_crc(seq, pp, zz, dv, fl);
	ponr_hex_encode(pp, PONR_PIN_BYTES, hp);
	ponr_hex_encode(zz, PONR_ZBEE_BYTES, hz);
	ponr_hex_encode(dv, NUMPIN, hd);
	ponr_hex_encode(fl, NUMPIN, hf);

	int len = snprintf(buf, sizeof(buf),
					"{\"v\":2,\"q\":%lu,\"p\":\"%s\",\"z\":\"%s\",\"d\":\"%s\",\"f\":\"%s\",\"c\":\"%08lx\"}",
					(unsigned long) seq, hp, hz, hd, hf, (unsigned long) crc);
	bool ok = false;
	if (len > 0 && len < (int) sizeof(buf)) {
		const char *name = s_ls_next_slot ? PONR_FILE_B : PONR_FILE_A;
		FRESULT fo = f_open(&USBHFile, (const TCHAR*) name,
				FA_CREATE_ALWAYS | FA_WRITE);
		if (fo == FR_OK) {
			UINT bw = 0;
			FRESULT fw = f_write(&USBHFile, buf, (UINT) len, &bw);
			FRESULT fs = f_sync(&USBHFile);
			FRESULT fc = f_close(&USBHFile);
			ok = (fw == FR_OK && (int) bw == len && fs == FR_OK && fc == FR_OK);
			if (!ok) {
				printf("[SYSTEM] PONR write %s failed: write=%d sync=%d close=%d\r\n",
						name, (int) fw, (int) fs, (int) fc);
			}
		} else {
			printf("[SYSTEM] PONR f_open %s failed: %d\r\n", name, (int) fo);
		}
	} else {
		printf("[SYSTEM] PONR buffer overflow: len=%d\r\n", len);
	}


  uint32_t now = HAL_GetTick();
  s_last_write_tick = now;
  s_written_once = true;
  if (ok) {
    s_ls_seq = seq;
    taskENTER_CRITICAL();
    memcpy(s_saved_pin, pp, sizeof(s_saved_pin));
    memcpy(s_saved_zbee, zz, sizeof(s_saved_zbee));
    memcpy(s_saved_dv, dv, sizeof(s_saved_dv));
    memcpy(s_saved_fl, fl, sizeof(s_saved_fl));
    s_saved_valid = true;
    taskEXIT_CRITICAL();
    s_ls_next_slot ^= 1u;
    s_wr_fail_logged = false;
    printf("[SYSTEM] PONR state saved, seq=%lu\r\n", (unsigned long)seq);
  } else {
    /* Запись не прошла: оставляем флаг, повтор через PONR_MIN_GAP_MS */
    ponr_mark_dirty(now);
    if (!s_wr_fail_logged) {
      s_wr_fail_logged = true;
      LOG_SYSTEM("[USB] SetLastState write failed, will retry");
    }
  }
  s_wr_pending = false;
}


/* ---- Zigbee: применение режима после подключения к MQTT (пачками, чтобы не
 * переполнить outputQueue) ---- */
#define PONR_ZB_DELAY_MS    15000u  /* пауза после подключения к внешнему MQTT-брокеру */
#define PONR_ZB_DELAY_GW_MS 2000u   /* пауза после подключения шлюза к встроенному брокеру
                                     * (нужна, чтобы шлюз успел подписаться на cmd) */
#define PONR_ZB_FALLBACK_MS 60000u  /* если шлюз не опознан по system_control, но какой-то
                                     * клиент к брокеру подключён - применяем через это время
                                     * ПОСЛЕ ПОЯВЛЕНИЯ клиента (не от старта МК) */
#define PONR_ZB_BATCH      8       /* слотов за один шаг (шаг - раз в секунду) */
#define PONR_ZB_TRACK_MS   8000u   /* пауза перед отслеживанием state Zigbee */


static bool     s_zb_applied   = false;
static int      s_zb_cursor    = 0;
static bool     s_zb_wait      = false;
static uint32_t s_zb_wait_tick = 0;
static uint32_t s_zb_done_tick = 0;


/* Возвращает action (0/1) или -1, если для слота ничего делать не нужно */
static int ponr_zbee_action(int zbi) {
  ZigbeeVirtualPin *z = &ZigbeeConf[zbi];
  if (z->topin != 11 || z->zbee_ieee[0] == '\0' || z->onoff == 0) return -1;
  if (z->zbee_role == ZBEE_ROLE_SWITCH || z->zbee_role == ZBEE_ROLE_TRIGGER ||
      z->zbee_role == ZBEE_ROLE_SENSOR) return -1;
  if (!(z->cluster_flags & (ZBEE_CL_ONOFF | ZBEE_CL_DIMMER))) return -1;
  switch (ponr_eff_zbee(zbi)) {
  case PONR_OFF:    return 0;
  case PONR_ON:     return 1;
  case PONR_LAST:   return ponr_bm_get(s_last_zbee, zbi) ? 1 : 0;
  case PONR_SWITCH: return ponr_switch_position(ZbeeIdFromIdx(zbi));
  default:          return -1;
  }
}


static void ponr_apply_zigbee_step(void) {
  int sent = 0;
  while (s_zb_cursor < NUMZBEE && sent < PONR_ZB_BATCH) {
    int action = ponr_zbee_action(s_zb_cursor);
    if (action >= 0) {
      data_pin_t dp = {0};
      dp.id = (uint16_t)ZbeeIdFromIdx(s_zb_cursor);
      dp.action = action;
      if (xQueueSend(outputQueueHandle, (void *)&dp, 0) != pdPASS) return; /* очередь занята - повтор на следующем шаге */
      sent++;
    }
    s_zb_cursor++;
  }
  if (s_zb_cursor >= NUMZBEE) {
    s_zb_applied = true;
    s_zb_done_tick = HAL_GetTick();
  }
}


/* ---- Отслеживание последнего состояния. Возвращает true, если что-то
 * изменилось относительно сохранённого. Zigbee отслеживается только после
 * применения режима при старте (force - для принудительного снимка перед reset). */
static bool ponr_scan(uint32_t now, bool force) {
  bool changed = false;


  for (int i = 0; i < NUMPIN; i++) {
    uint8_t t = PinsConf[i].topin;
    if (t == 2) {
      if (ponr_eff_pin(i) != PONR_LAST) continue;
      bool lvl = HAL_GPIO_ReadPin(PinsInfo[i].gpio_name, PinsInfo[i].hal_pin) != GPIO_PIN_RESET;
      if (lvl != ponr_bm_get(s_last_pin, i)) {
        ponr_bm_set(s_last_pin, i, lvl);
        changed = true;
      }
    } else if (t == 5) {
      if (ponr_eff_pin(i) != PONR_LAST) continue;
      if (pwm_owned_by_pid((uint8_t)i)) continue; /* PID перезаписывает dvalue каждый цикл */
      int d = PinsConf[i].dvalue;
      uint8_t dv = (uint8_t)((d < 0) ? 0 : ((d > 100) ? 100 : d));
      bool on = (PinsConf[i].pwm_flags & PWMF_SWITCH) ? (PinsConf[i].onoff != 0) : true;
      uint8_t fl = (uint8_t)(PONR_W_VALID | (on ? PONR_W_ON : 0u));
      ponr_w_update(i, dv, fl, &changed);
    } else if (t == 8) {
      if (ponr_eff_enc(i) != PONR_LAST) continue;
      uint8_t fl = (uint8_t)(PONR_W_VALID | ((PinsConf[i].onoff != 0) ? PONR_W_ON : 0u));
      ponr_w_update(i, 0, fl, &changed);
    }
  }


  if (s_zb_applied && (force || (uint32_t)(now - s_zb_done_tick) >= PONR_ZB_TRACK_MS)) {
    for (int z = 0; z < NUMZBEE; z++) {
      if (ZigbeeConf[z].topin != 11 || ponr_eff_zbee(z) != PONR_LAST) continue;
      bool st = ZigbeeConf[z].state != 0;
      if (st != ponr_bm_get(s_last_zbee, z)) {
        ponr_bm_set(s_last_zbee, z, st);
        changed = true;
      }
    }
  }
  return changed;
}


/* Отправить запрос на запись, если политика разрешает */
static void ponr_try_write(uint32_t now) {
  if (!s_dirty || s_wr_pending) return;
  bool quiet = (uint32_t)(now - s_dirty_chg) >= PONR_QUIET_MS;
  bool aged  = (uint32_t)(now - s_dirty_since) >= PONR_MAX_WAIT_MS;
  bool gap   = !s_written_once || (uint32_t)(now - s_last_write_tick) >= PONR_MIN_GAP_MS;
  if (!(quiet || aged) || !gap) return;
  /* Писать нечего: нет выходов в режиме LAST (Nothing / Off / On / Switch)
   * либо состояние вернулось к уже сохранённому. Флаг сбрасываем без записи. */
  if (!ponr_write_needed()) {
    s_dirty = false;
    return;
  }
  uint8_t u = 9;
  if (xQueueSend(usbQueueHandle, &u, 0) == pdPASS) {
    s_wr_pending = true;
    s_dirty = false;
  }
}


/* Вызывается перед плановым reset (mg_device_reset): последний снимок
 * состояния и ожидание записи на флешку не дольше PONR_FLUSH_WAIT_MS. */
void ponr_flush_before_reset(void) {
  if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return;
  if (usbQueueHandle == NULL) return;
  uint32_t now = HAL_GetTick();
  if (ponr_scan(now, true)) ponr_mark_dirty(now);
  if (!s_dirty && !s_wr_pending) return;
  if (s_dirty && !s_wr_pending && !ponr_write_needed()) {
    s_dirty = false;
    return;
  }
  if (s_dirty && !s_wr_pending) {
    uint8_t u = 9;
    if (xQueueSend(usbQueueHandle, &u, 0) == pdPASS) {
      s_wr_pending = true;
      s_dirty = false;
    }
  }
  uint32_t t0 = HAL_GetTick();
  while (s_wr_pending && (uint32_t)(HAL_GetTick() - t0) < PONR_FLUSH_WAIT_MS) {
    osDelay(10);
  }
}


/* Вызывается из StartInputTask каждые 5 мс, внутри троттлинг до раза в секунду. */
static uint32_t s_poll_tick = 0;
static bool     s_initial_done = false;


void ponr_poll(void) {
  uint32_t now = HAL_GetTick();
  if ((uint32_t)(now - s_poll_tick) < 1000u) return;
  s_poll_tick = now;


  /* Первый проход после старта: если валидной записи на флешке не было
   * (GetLastState не нашла ни одного файла, s_ls_seq == 0), создаём файл сразу,
   * а не ждём первого изменения состояния. */
  if (!s_initial_done) {
    s_initial_done = true;
    if (s_ls_seq == 0 && ponr_any_last()) ponr_mark_dirty(now);
  }

  if (ponr_scan(now, false)) ponr_mark_dirty(now);
  ponr_try_write(now);


  /* Zigbee: режим применяется один раз, когда есть кому принять команду:
   * внешний MQTT-брокер подключён, либо к встроенному брокеру подключился шлюз.
   * Состояние брокера читаем из снимка (обновляется в WebServerTask), а не из
   * таблицы клиентов напрямую: ponr_poll работает в InputTask. */
  if (!s_zb_applied) {
    static bool s_zb_logged_wait = false;
    static bool s_zb_logged_apply = false;
    bool ext_link = mqtt_connected_reported;
    /* Запасной вариант (шлюз не опознан по system_control, но клиент подключён):
     * считаем PONR_ZB_FALLBACK_MS от момента, когда клиенты ПОЯВИЛИСЬ, а не от
     * старта МК. Иначе после первой минуты аптайма любой клиент сразу считался
     * шлюзом, не дожидаясь, пока шлюз успеет подписаться на system_control. */
    static bool     s_zb_clients_present = false;  /* отдельный флаг: 0 - допустимый тик */
    static uint32_t s_zb_clients_since    = 0;
    uint8_t ncl = (SetSettings.check_mqtt_srv == 1) ? mqtt_server_clients_cached() : 0;
    if (ncl == 0) {
      s_zb_clients_present = false;
      s_zb_clients_since   = 0;
    } else if (!s_zb_clients_present) {
      s_zb_clients_present = true;
      s_zb_clients_since   = now;   /* даже если now == 0; разность корректна при переполнении тика */
    }
    bool fb_link = s_zb_clients_present &&
                   (uint32_t)(now - s_zb_clients_since) >= PONR_ZB_FALLBACK_MS;
    bool gw_link  = (SetSettings.check_mqtt_srv == 1) &&
                    (mqtt_server_slzb_connected_cached() || fb_link);
    uint32_t zb_delay = ext_link ? PONR_ZB_DELAY_MS : PONR_ZB_DELAY_GW_MS;

    if (!(ext_link || gw_link)) {
      s_zb_wait = false;
      if (!s_zb_logged_wait) {
        s_zb_logged_wait = true;
        LOG_Z2M("ponr: waiting for Zigbee gateway before applying power-on state\r\n");
      }
    } else if (!s_zb_wait) {
      s_zb_wait = true;
      s_zb_wait_tick = now;
      LOG_Z2M("ponr: Zigbee link up (%s), applying power-on state in %lu ms\r\n",
              ext_link ? "external MQTT" : "gateway", (unsigned long) zb_delay);
    } else if ((uint32_t)(now - s_zb_wait_tick) >= zb_delay) {
      if (!s_zb_logged_apply) {
        s_zb_logged_apply = true;
        LOG_Z2M("ponr: applying Zigbee power-on state now\r\n");
      }
      ponr_apply_zigbee_step();
    }
  }
}
