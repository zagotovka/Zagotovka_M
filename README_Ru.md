<div align="center">

# Заготовка-M

### Проводная надёжность. Беспроводная гибкость Zigbee.
### С Zagotovka-M можно реализовать любое одно решение или объединить оба — ваш умный дом получит максимум от их тандема.

**Русская версия** | **[English](README.md)** | **[Скачать прошивку](https://github.com/zagotovka/Zagotovka_M/releases/latest)** | **[Видеогид](#видеогид-по-интерфейсу)**

![Release](https://img.shields.io/github/v/release/zagotovka/Zagotovka_M?color=14b8a6&label=release)
![License](https://img.shields.io/badge/license-GPL--2.0%20or%20commercial-0ea5e9)
![MCU](https://img.shields.io/badge/MCU-STM32F767-f59e0b)
![Zigbee2MQTT](https://img.shields.io/badge/Zigbee2MQTT-supported-34d399)
![Home Assistant](https://img.shields.io/badge/Home%20Assistant-auto--discovery-fb7185)

<!-- GIF 1 (главная): короткая петля веб-интерфейса - переключение лампы, нажатие Zigbee-кнопки, ползунок -->
<!-- <img src="icons/gif_hero.gif" alt="Заготовка-M в работе" width="800"> -->

</div>

> **Экспериментальное ПО.** Не используйте его в критически важных системах. Вы делаете это на свой риск (полный юридический текст в конце страницы).

## Что это?

Заготовка-M — это прошивка для платы **NUCLEO-F767ZI**, которая превращает её в контроллер умного дома. Проект подходит как для **проводной автоматизации**, так и для систем, построенных **полностью на беспроводных Zigbee-устройствах**.

В проводном варианте к контроллеру можно подключить до **89 физических пинов** для настенных выключателей, кнопок, реле, PWM-диммеров, энкодеров и датчиков температуры. В беспроводном сценарии доступны **200 виртуальных слотов** для Zigbee-устройств: ламп, кнопок, датчиков, реле и другой периферии.

Проводные и беспроводные устройства живут в единой системе и могут взаимодействовать друг с другом: настенный выключатель включает Zigbee-лампу, Zigbee-кнопка переключает проводное реле, а автоматизация может приглушать свет на закате.

Объединяя надёжность проводного решения с гибкостью и расширяемостью Zigbee, вы получаете максимум от обоих подходов под одной «крышей» — в единой системе управления умным домом.

Всё настраивается в браузере. Без кода, без YAML, без компиляции.

## Как это работает

![Как Заготовка-M встраивается в умный дом](icons/architecture_ru.svg)

Проводная часть работает сама по себе, без каких-либо сетевых сервисов. Для беспроводной части контроллер общается с внешним миром по одному стандартному каналу: **MQTT**. Поэтому он вписывается почти в любую схему:

- **Zigbee-шлюз или координатор.** Любая модель, которую поддерживает Zigbee2MQTT (SLZB, USB-стики, Ethernet-, Wi-Fi- и serial-адаптеры). Заготовке-M всё равно, какой именно у вас.
- **Zigbee2MQTT.** Установлен на отдельной машине: Orange Pi, Raspberry Pi, Docker, NAS или рядом с Home Assistant. Возможности каждого устройства контроллер узнаёт у Zigbee2MQTT сам.
- **Home Assistant.** Установлен в любом месте вашей сети. Контроллер публикует свои переключатели, свет, датчики и кнопки через [MQTT Discovery](https://github.com/zagotovka/Zagotovka_M/commit/71c61772975126c5fee4b2aa127eb2abeac606f2), и они появляются в Home Assistant без ручной настройки.

Zigbee2MQTT, MQTT-брокер и Home Assistant могут работать вместе на одной одноплатной машине вроде Orange Pi 3 или Raspberry Pi (так работает у автора) или на разных машинах. Как вам удобнее.

**Адреса нужно вписать только на странице Global Settings** (MQTT-брокер, Zigbee2MQTT, Home Assistant, координатор). После этого контроллер подключается ко всему и начинает работать. Перенесли Home Assistant на другой сервер? Поменяйте один адрес - и всё.

<!-- GIF 2: страница Global Settings - вводим адрес брокера, индикаторы HA / Z2M загораются зелёным -->
<!-- <img src="icons/gif_settings.gif" alt="Global Settings" width="800"> -->

Не хотите Zigbee2MQTT вообще? **Режим Hub**: шлюз SLZB-06p7U подключается прямо к встроенному MQTT-брокеру контроллера.

## Чем это хорошо

| | |
|---|---|
| **Провод + Zigbee в одном списке** | Физические пины и Zigbee-устройства показываются на одних страницах и связываются простым действием вроде `6:2` (переключить устройство 6). |
| **Три жеста на кнопку** | Одно нажатие, двойное и долгое, у каждого своё действие. Работает и для проводных, и для Zigbee-кнопок. |
| **Умные условия** | У действий есть условия, например "не включать ночью" (`6:1?R2&!R3`), с общей библиотекой из 12 условий. |
| **Сам учит Zigbee-устройства** | Нажмите кнопку или покрутите диммер в режиме обучения, и контроллер сам поймёт, что умеет устройство. |
| **Home Assistant в один клик** | MQTT Discovery публикует переключатели, каналы PWM, датчики DS18B20 и DHT22, триггеры кнопок и охраны, а готовый [дашборд](#дашборд-home-assistant) скачивается одной кнопкой. |
| **Таймеры, PID, датчики** | Таймеры в стиле cron с восходом и закатом, PID-регулятор, PWM и энкодеры, датчики 1-Wire. |
| **Управление откуда угодно** | Веб-интерфейс для телефона, HTTPS, управление по SMS и DTMF через GSM-модуль, страница Remote control со всем на одном экране. |
| **Безопасные обновления** | Dual-bank flash и OTA-обновление из браузера; загрузчик проверяет образ и откатывается при ошибке. |

<!-- GIF 3: клик настенного выключателя -> включается Zigbee-лампа; двойной клик кнопки -> сценарий -->
<!-- <img src="icons/gif_scenario.gif" alt="Сценарий" width="800"> -->

## Почему не ESP32 / ESPHome?

Заготовка-M рассчитана на то, чтобы один контроллер обслуживал весь дом: в проводном варианте это 89 физических линий (из них 24 с аппаратным ШИМ), а в беспроводном — 200 слотов Zigbee-устройств в той же системе. У ESP32 доступных GPIO заметно меньше, так что для проводной части пришлось бы делить систему на несколько узлов или добавлять расширители портов. Связь у контроллера проводная (Ethernet), а Wi-Fi не используется вообще, потому что ставка сделана на надёжность. Вся логика (связи между пинами, таймеры, условия, ПИД, энкодеры) настраивается в браузере и применяется сразу, без YAML и перепрошивки. В ESPHome конфигурация компилируется в прошивку, поэтому любое изменение сценария требует пересборки. Проводная часть работает автономно, без Home Assistant и без облаков. При этом внутри уже есть MQTT-брокер, HTTPS, SMS и DTMF-управление через GSM, а обновление по сети идёт с двухбанковой флешью и откатом при ошибке. Для таких задач STM32F767 с 2 МБ флеша и 512 КБ ОЗУ подходит лучше. Кроме того, Ethernet, USB и отладчик уже есть на готовой плате NUCLEO-F767ZI, так что остаётся только добавить простые платы-адаптеры (Gerber-файлы приложены ниже).

Это не значит, что ESP32 хуже. Для отдельных Wi-Fi-узлов ESPHome остаётся отличным выбором, и такие устройства легко подключаются к Заготовке-M через MQTT.

## Масштабирование на большие дома

89 физических пинов (24 из них с аппаратным ШИМ) и 200 виртуальных слотов Zigbee на одну плату с запасом перекрывают потребности квартиры или среднего дома. Если объект больше (коттедж в несколько этажей, гараж, баня, участок), система масштабируется горизонтально — установкой двух, трёх и более контроллеров Zagotovka-M.

При такой архитектуре все ресурсы умножаются кратно (178, 267 и более физических пинов), а сама система получает важные инженерные преимущества перед классическими шинами расширения (RS-485, CAN, Tree):

* **Отказоустойчивость без единой точки отказа.** В классических системах выход из строя главного ПЛК полностью парализует весь дом. Если на каждом этаже или в отдельной постройке стоит свой контроллер, проблема на одном узле никак не затронет работу остальных.
* **Экономия на кабельных трассах.** Не нужно тянуть сотни метров проводов со всего участка и всех этажей в один гигантский электрощит. Каждый контроллер ставится локально в свой щиток, а между собой они связываются одним кабелем Ethernet (витой парой).
* **Прямая связь по MQTT.** Контроллеры объединяются в единую сеть через общий MQTT-брокер (встроенный в один из контроллеров или внешний). Кнопка на первом этаже может напрямую включать свет на втором или в гараже без задержек и без участия Home Assistant.
* **Независимость и резервирование.** Каждый узел сохраняет полную автономность, свои таймеры, ПИД-регуляторы и, при необходимости, собственный GSM-модуль для резервного управления.

## Быстрый старт

1. **Соберите или купите плату.** Смотрите [Что купить](#что-купить) и заметки для электриков ниже.
2. **Прошейте.** Следуйте разделу [Первая прошивка, прошивка при помощи OTA и переключение между банками](#firmware). Первую прошивку целиком делает одна программа.
3. **Откройте веб-интерфейс** и зайдите в **Global Settings**. Впишите адреса MQTT-брокера, Zigbee2MQTT и Home Assistant.
4. **Добавьте устройства.** На странице **Select pin(s)** выберите пин, его тип (выключатель, кнопка, Zigbee...) и свяжите с тем, чем он должен управлять.
5. **Получите дашборд Home Assistant** (по желанию): нажмите **Скачать дашборд HA** в блоке HA Discovery на странице **Settings** и следуйте разделу [Дашборд Home Assistant](#дашборд-home-assistant). Как автоматизировать передачу данных, показано в видеоинструкции [Передача данных в Home Assistant](#видео-передача-данных-в-home-assistant).
6. **Посмотрите видеогид** ниже по каждой странице.

Условия для интеграций: в Zigbee2MQTT включите `homeassistant: enabled: true` (из него контроллер узнаёт имена устройств); для заранее заданных entity id нужен Home Assistant 2025.10 или новее.

---

### Информация для электриков: <a href="https://youtu.be/dl3f8Jo28ps"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/a7eb1218174d5f78254775de943bdcde/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>
Для данного проекта схема, которая использует распределительные коробки, не подходит!

<p float="left">
  <a href="/icons/provoda_OLD.png" target="_blank">
    <img src="/icons/provoda_OLD.png" alt="provoda_OLD" width="200" />
  </a>
  <a href="/icons/OLD_sxema.png" target="_blank">
    <img src="/icons/OLD_sxema.png" alt="OLD_sxema" width="200" />
  </a>
</p>

### Необходимо реализовать прямую проводку:
От каждой точки (розетки, выключателя, потолочной лампы и т.п.) до электрощитка!

<p float="left">
<a href="/icons/provoda_NEW.png" target="_blank">
  <img src="/icons/provoda_NEW.png" alt="Image" width="200" />
</a>
<a href="/icons/New_sxema.png" target="_blank">
    <img src="/icons/New_sxema.png" alt="New_sxema" width="200" />
  </a>
</p>

## Что купить:
1. [<img src="icons/1.png" width="100">](https://aliexpress.ru/wholesale?SearchText=NUCLEO-F767ZI&g=y&page=1) NUCLEO-F767ZI
2. [<img src="icons/2.png" width="100">](https://aliexpress.ru/wholesale?SearchText=GSM+Module+SIM800L&g=y&page=1) GSM Module SIM800L
3. [<img src="icons/3.png" width="100">](https://aliexpress.ru/wholesale?SearchText=Jumper+cap+2.54&g=y&page=1) Jumper cap 2.54
4. [<img src="icons/4.png" width="100">](https://aliexpress.ru/wholesale?SearchText=10pcs+2.54MM+pitch+MALE+SOCKET+straight+idc+box+headers+&g=y&page=1) 20P и 5P 2,54мм
5. [<img src="icons/5.png" width="100">](https://aliexpress.ru/wholesale?SearchText=10+%D1%88%D1%82.+2%252C54+%D0%BC%D0%BC+80+Pin+%D1%88%D0%B0%D0%B3+%D1%88%D1%82%D1%8B%D1%80%D0%B5%D0%B2%D0%BE%D0%B9+%D0%B4%D0%B2%D1%83%D1%85%D1%80%D1%8F%D0%B4%D0%BD%D1%8B%D0%B9&g=y&page=1) 2 шт. 2,54 мм 80 Pin штыревой двухрядный
6. [<img src="icons/6.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9A%D0%BB%D0%B5%D0%BC%D0%BC%D0%BD%D0%B0%D1%8F+%D0%BA%D0%BE%D0%BB%D0%BE%D0%B4%D0%BA%D0%B0+KF301-+2+P&g=y&page=1) Клеммная колодка KF301- 2P
7. [<img src="icons/7.png" width="100">](https://aliexpress.ru/item/1005008062387765.html) Двухрядный разъем FC-6P и FC-20P 2,54 мм
8. [<img src="icons/8.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9F%D0%BB%D0%BE%D1%81%D0%BA%D0%B8%D0%B9+%D0%BB%D0%B5%D0%BD%D1%82%D0%BE%D1%87%D0%BD%D1%8B%D0%B9+%D0%BA%D0%B0%D0%B1%D0%B5%D0%BB%D1%8C+%D0%B4%D0%BB%D1%8F+IDC+2%252C0+%D0%BC%D0%BC+FC+&g=y&page=1) Плоский ленточный кабель для разъема IDC FC 2,54 мм 40P и 12P
9. [<img src="icons/9.png" width="100">](https://aliexpress.ru/wholesale?SearchText=resistor&g=y&page=1) Резисторы 2.2K 90шт. и 10К 90шт.
10. [<img src="icons/10.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9A%D0%B0%D0%B1%D0%B5%D0%BB%D1%8C-%D0%BF%D0%B5%D1%80%D0%B5%D1%85%D0%BE%D0%B4%D0%BD%D0%B8%D0%BA+%D1%81+Micro+USB+%D0%BD%D0%B0+OTG&g=y&page=1) Кабель-переходник с Micro USB 5Pin папа на USB
11. [<img src="icons/11.png" width="100">](https://aliexpress.ru/wholesale?SearchText=DC-DC+Buck+Converter+4.5V-16V+9V+12V+to+5V+3.3V+Step-down+Power+Voltage+Regulator+Module+Efficiency+98%25&g=y&page=1) DC DC преобразователь
12. [<img src="icons/19.png" width="100"><img src="icons/20.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%A2%D0%B2%D0%B5%D1%80%D0%B4%D0%BE%D1%82%D0%B5%D0%BB%D1%8C%D0%BD%D1%8B%D0%B9+%D1%80%D0%B5%D0%BB%D0%B5%D0%B9%D0%BD%D1%8B%D0%B9+%D0%BC%D0%BE%D0%B4%D1%83%D0%BB%D1%8C&g=y&page=1) Твердотельный релейный модуль
13. [<img src="icons/21.png" width="100">](https://aliexpress.ru/wholesale?SearchText=2.54mm+Double+Row+Straight+Female+2-40P&g=y&page=1) Двухрядный прямой гнездовой разъем
### Gerber файлы: <a href="https://youtu.be/3tv2-pYXrjg"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/private/9b2cea71a3b7a72765657751a905738c/?p=SsnMQCw9kL5LmihFU1ot_Q"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>
Для каждой платы два **разных** действия: **① Gerber** — файлы для заказа платы на производстве, **② Видео** — как установить и припаять на неё компоненты.

> 💡 Ссылки открываются в этой же вкладке (GitHub не разрешает иное). Чтобы не потерять страницу проекта, кликайте с зажатым `Ctrl` (на Mac — `Cmd`) или средней кнопкой мыши.

| Плата | ① 📥 Gerber (для заказа платы) | ② 🎬 Видео: как припаять компоненты |
|:--|:--|:--|
| **Zagotovka** | <a href="https://easyeda.com/editor#id=\|e6a461cf7da546748c711f5ae1138cd7\|2ffd4d2211de4b4ba91e1188545134c2">📥 Скачать Gerber</a> | <a href="https://youtu.be/w0WXJZGVEcE"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/379bbd05209e42ae4bc755abe877d68a"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |
| **Zagotovka-CN11** | <a href="https://easyeda.com/editor#id=\|23ee55cfd3e24ca19753cbba7066c13f\|d1e252ee42ab4fbfb84c61a65fa2982f">📥 Скачать Gerber</a> | <a href="https://youtu.be/OGTnweiTuz0"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/2831d1cfa79e40ffcf0ad34559bb1b80"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |
| **Zagotovka-CN12** | <a href="https://easyeda.com/editor#id=\|7e31c289e9f742a2acfa7db54bbde58a\|30d6a426a32f425b8c8ff5ba5bdb792b">📥 Скачать Gerber</a> | <a href="https://youtu.be/EYjwThbyG20"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/68b67927d1ecbc2c59c420301e0df0ce"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |
| **Zagotovka-10** | <a href="https://easyeda.com/editor#id=\|125ff34d97324d308c97b01793449de7\|1bc69b35cc6d419080bf3461774739e3">📥 Скачать Gerber</a> | <a href="https://youtu.be/vI82CgbMa5M"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/6a8b91108d6502bd6332cc448e748996"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |

## Где заказать печатные платы:
- [Обсуждение на форуме](https://community.alexgyver.ru/threads/resheno-u-kogo-zakazyvat-pechatnye-platy-vo-vremja-dejstvija-sankcij.6818/page-9)

## Необязательные покупки:
15. [<img src="icons/12.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%AD%D0%BD%D0%BA%D0%BE%D0%B4%D0%B5%D1%80&g=y&page=1) Энкодер
16. [<img src="icons/13.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9F%D1%80%D0%BE%D0%B2%D0%BE%D0%B4%D0%BD%D0%BE%D0%B9+%D0%BC%D0%B0%D0%B3%D0%BD%D0%B8%D1%82%D0%BD%D1%8B%D0%B9+%D0%B4%D0%B2%D0%B5%D1%80%D0%BD%D0%BE%D0%B9%2C+%D0%BE%D0%BA%D0%BE%D0%BD%D0%BD%D1%8B%D0%B9+%D0%BA%D0%BE%D0%BD%D1%82%D0%B0%D0%BA%D1%82%D0%BD%D1%8B%D0%B9+%D0%B3%D0%B5%D1%80%D0%BA%D0%BE%D0%BD&g=y&page=1) Геркон
17. [<img src="icons/14.png" width="100">](https://aliexpress.ru/wholesale?SearchText=ds18b20&g=y&page=1) DS18B20
18. [<img src="icons/15.png" width="100">](https://aliexpress.ru/wholesale?SearchText=dht22&g=y&page=1) DHT22
19. [<img src="icons/16.png" width="100">](https://aliexpress.ru/wholesale?SearchText=TTP223&g=y&page=1) TTP223
20. [<img src="icons/18.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9A%D0%B0%D0%B1%D0%B5%D0%BB%D1%8C+Dupont+Line+%D0%B4%D0%BB%D1%8F+Arduino&g=y&page=1) Arduino провода

### Сборка и подключение. <a href="https://youtu.be/0MEFwOGv__A"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/b01398d510e53b7798d8fa7cf06d6fbc/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

Примеры подключения (нажмите на картинку, чтобы увеличить):

<!-- Чтобы добавить новую схему: скопируйте один блок <td> ниже, поменяйте имя файла и подпись. -->
<table>
  <tr>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Switch.png" target="_blank"><img src="icons/ES_Switch.png" alt="Схема подключения: Двухклавишный выключатель → Zagotovka-CN12" width="260"></a><br>
      <sub>Двухклавишный выключатель</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Button.png" target="_blank"><img src="icons/ES_Button.png" alt="Схема подключения: Кнопка → Zagotovka-CN12" width="260"></a><br>
      <sub>Кнопка</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Encoder.png" target="_blank"><img src="icons/ES_Encoder.png" alt="Схема подключения: 2 энкодера → Zagotovka-CN12" width="260"></a><br>
      <sub>2 энкодера</sub>
    </td>
  </tr>
  <tr>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Security.png" target="_blank"><img src="icons/ES_Security.png" alt="Схема подключения: Охранная система → Zagotovka-CN12" width="260"></a><br>
      <sub>Безопасность/Security</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_1wire.png" target="_blank"><img src="icons/ES_1wire.png" alt="Схема подключения: датчики 1-Wire → Zagotovka-CN12" width="260"></a><br>
      <sub>Датчики 1-Wire</sub>
    </td>
  </tr>
</table>

<a id="firmware"></a>

## Первая прошивка, прошивка при помощи OTA и переключение между банками <a href="https://youtu.be/U6J6iVNDbac"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/627de51dbb90285f19c4a72822cfd823/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

В видео подробно рассказано, как прошить новую плату (или STM32 после полного стирания), как обновить прошивку через веб-интерфейс (OTA) и как переключаться между банками.

**[Скачать прошивку](https://github.com/zagotovka/Zagotovka_M/releases/latest)**. Актуальные образы обоих банков также доступны в папке [Proshivka](https://github.com/zagotovka/Zagotovka_M/tree/main/Proshivka).

Флеш-память разделена на два банка: **Bank A** и **Bank B**. При первой прошивке записываются загрузчик и образ Bank A. Дальше прошивку можно обновлять по сети: новый образ записывается в неактивный банк.

| Ситуация | Что делать |
|---|---|
| Новая плата или STM32 полностью стёрт | [Первая прошивка](#1-первая-прошивка-windows-macos-linux) по USB |
| Контроллер работает, вышла новая версия | [Обновление по OTA](#2-обновление-по-ota-через-веб-интерфейс) |
| Нужна прошивка, лежащая в другом банке | [Переключить банк](#3-переключение-между-банками) |

### 1. Первая прошивка (Windows, macOS, Linux)

У совершенно нового микроконтроллера STM32 память устроена «Single Bank». Zagotovka_M нужна память «Dual Bank» (это называется **Dual Bank**, опция `nDBANK = 0`). Прошивка не может переключить это сама: когда режим памяти меняется, всё, что лежит в микроконтроллере, портится, включая загрузчик. Поэтому режим меняют снаружи, **до** записи прошивки.

Делать это вручную не нужно. Программа `make_first_flash` делает всё за один запуск:

1. Берёт загрузчик и самую новую прошивку Bank A из этого репозитория на GitHub (версию читает из файла `VERSION`) или из папки проекта, если находит её рядом с программой, и собирает один файл `Zagotovka_FIRST_FLASH_<версия>.bin` (загрузчик + прошивка Bank A).
2. Спрашивает у микроконтроллера, какой у него режим памяти.
3. Если режим старый («одиночный»), переключает его на Dual Bank и ждёт, пока микроконтроллер перезапустится (до 40 секунд, обычно гораздо меньше).
4. Стирает весь микроконтроллер, записывает файл и проверяет, что данные записаны верно.
5. Печатает `DONE`.

Если что-то не так (нет файла, не подключена плата), программа останавливается и пишет причину, не успев ничего изменить в микроконтроллере.

**Как запустить:**

1. Скачайте проект целиком: на [странице проекта](https://github.com/zagotovka/Zagotovka_M) нажмите «Code» -> «Download ZIP» и распакуйте архив (в Windows: правая кнопка -> «Извлечь всё»).
2. В распакованном проекте откройте папку `Proshivka/First_flash/<ваша система>` (`Windows`, `Linux`, `MAC/Mac_Intel` или `MAC/Mac_Apple_Silicon`) и распакуйте лежащий там архив. Программа сама находит файлы загрузчика и прошивки проекта, поэтому интернет не нужен.
3. Подключите плату к компьютеру USB-кабелем (разъём ST-LINK).
4. Откройте терминал в папке с распакованной программой и запустите её:
   - Windows: откройте распакованную папку в Проводнике, введите `powershell` в адресной строке, нажмите Enter и выполните `.\make_first_flash.exe` (двойной клик по файлу тоже работает).
   - Linux: выполните `chmod +x make_first_flash`, затем `./make_first_flash`.
   - macOS: один раз выполните `xattr -d com.apple.quarantine make_first_flash` (система блокирует файлы, скачанные из интернета), затем `chmod +x make_first_flash` и `./make_first_flash`. Папку выбирайте под свой процессор: `Mac_Apple_Silicon` для Apple Silicon (M1 и новее) или `Mac_Intel` для Mac с процессором Intel. Узнать свой: меню Apple, «Об этом Mac», строка «Чип» или «Процессор».

После `DONE` плата сама перезапустится и запустит прошивку; в терминале должна появиться строка `[BOOT] Flash: Dual Bank (OK)`. Если нужно только собрать файл и не трогать микроконтроллер, запустите программу с `--image-only`; все ключи показывает `--help`.

Если запустить программу вне папки проекта, она скачает загрузчик и самую новую прошивку Bank A с GitHub во временную папку компьютера (система чистит её сама). Без интернета в этом случае она использует файлы, скачанные ранее, и вшитый в неё загрузчик, а файл Bank A `.bin` нужно передать ключом `--bank-a` (или перетащить на программу), например `.\make_first_flash.exe --offline --bank-a "C:\путь\Zagotovka_Bank_A_v<версия>.bin"`. Чтобы прошить конкретную версию, а не самую новую, добавьте `--ref <тег>` (любой тег или ветка репозитория).

> Не перетаскивайте файл `FIRST_FLASH` просто на USB-диск `NODE_F767ZI` совершенно новой платы. Перетаскивание не меняет режим памяти, поэтому загрузчик выведет ошибку и не запустит прошивку. Используйте программу выше.

**Две вещи, которые зависят от операционной системы, а не от программы:**

- **Windows.** Нужен драйвер WinUSB для ST-LINK. Без него программа пишет `The debug probe could not be created`. Скачайте на официальном сайте ST «ST-LINK USB driver» ([STSW-LINK009](https://www.st.com/en/development-tools/stsw-link009.html)), распакуйте архив, запустите `stlink_winusb_install.bat` от имени администратора и подключите плату заново. Это делается один раз на компьютер.
- **Windows, «Windows защитила ваш компьютер».** Программа пока не подписана, поэтому SmartScreen предупреждает о неизвестном издателе. Нажмите «Подробнее», затем «Выполнить в любом случае». Если Windows 11 вместо этого пишет «Smart App Control заблокировал приложение» и предлагает только «OK», то эту защиту нельзя обойти для одной программы: неподписанную программу она пропускает, только если облачный сервис Microsoft считает её безопасной. Smart App Control можно выключить в «Безопасности Windows» (Управление приложениями и браузером, параметры Smart App Control) на время прошивки и потом включить снова. В старых сборках Windows 11 после выключения пункт «Вкл.» недоступен; сначала обновите Windows, а если он всё равно недоступен, используйте реестр (командная строка от имени администратора, затем перезагрузка или `CiTool.exe -r`): `reg add "HKLM\SYSTEM\CurrentControlSet\Control\CI\Policy" /v VerifiedAndReputablePolicyState /t REG_DWORD /d 1 /f` включает защиту, `/d 2` включает режим оценки, `/d 0` выключает. Этого способа нет в настройках Windows, поэтому применяйте его на свой риск.
- **Linux.** Если программа пишет, что не видит ST-LINK, а на другом компьютере всё работает, значит, у вашего пользователя нет прав на USB-устройство. Установите пакет с правилами `udev` (Debian/Ubuntu: `sudo apt install stlink-tools`, Arch: `sudo pacman -S stlink`, Fedora: `sudo dnf install stlink`) и подключите плату заново. macOS драйвер не нужен.

### 2. Обновление по OTA через веб-интерфейс

USB-кабель и программатор не нужны.

1. Откройте страницу **Firmware Update** и посмотрите, какой банк указан в **Active bank**.
2. Скачайте файл `.bin` для **другого** банка: если активен Bank B, нужен образ Bank A, а если активен Bank A, нужен образ Bank B.
3. Нажмите **Upload new firmware (.bin)** и выберите файл. Не отключайте питание платы во время обновления.
4. После обновления страница вернётся на экран входа. Войдите снова.
5. На странице **Firmware Update** проверьте **Version**, **Active bank** и **Status** (должно быть `Committed`).

Загрузчик проверяет новый образ перед первым запуском и при ошибке возвращается к предыдущей прошивке.

Надпись `flashed directly (not via OTA)` у банка означает, что образ записан программатором, поэтому версия для него не показана. После первой прошивки это нормально.

> Платы с прошивкой старше **3.3.0** по OTA обновить нельзя: изменилась разметка флеш-памяти. Прошейте их программой `make_first_flash` и заново введите настройки, TLS-ключ/сертификат и Telegram-токен.

### 3. Переключение между банками

На странице **Firmware Update** в блоке **Bank control** есть кнопка перехода в другой банк: **Switch to Bank A** или **Switch to Bank B**. Она нужна, чтобы вернуться к прошивке, лежащей там, например к предыдущей версии. После переключения войдите снова и проверьте **Active bank** и **Version**.

Кнопка **Reboot device** только перезагружает контроллер.

## Дашборд Home Assistant

Контроллер публикует в Home Assistant свои выключатели, каналы ШИМ, датчики температуры, кнопки и триггеры охраны через MQTT Discovery. Чтобы увидеть всё на одном экране, не нужны HACS и ручные списки сущностей: веб-интерфейс сам собирает готовый дашборд по текущей конфигурации контроллера.

### Видео: передача данных в Home Assistant <a href="https://youtu.be/XBlPPXCEP1Y"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/d5ff965fed53c8ffa37b4a1d56d59133/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

Видеоинструкция по автоматизации «прокидывания» данных из Zagotovka-M в Home Assistant: как данные контроллера попадают в Home Assistant и как с ними работать.

### Что нужно заранее

1. Интеграция **MQTT** в Home Assistant подключена к тому же брокеру, что и контроллер.
2. Версия Home Assistant **2025.10 или новее** (контроллер отправляет заранее заданные entity id).
3. Переключатель **HA Discovery** на странице **Settings** контроллера в положении **On**.
4. Устройство **Zagotovka - M** видно в Home Assistant: **Настройки - Устройства и службы - MQTT**.

### Шаг 1. Скачайте дашборд с контроллера

Откройте страницу **Settings**, найдите блок **HA Discovery** и нажмите **Скачать дашборд HA** (в английском интерфейсе кнопка называется **Download HA dashboard**). Браузер сохранит файл `zagotovka_dashboard.yaml`.

<img src="icons/ha_discovery_download.png" alt="Блок HA Discovery с кнопкой Download HA dashboard" width="450">

- Дашборд собирается по конфигурации на момент нажатия кнопки. Добавили пин, датчик или кнопку? Скачайте файл заново и замените содержимое дашборда (Шаг 3).
- Заголовки на дашборде зависят от языка интерфейса (русский или английский).
- Плитки кнопок создаются только для заданных действий (клик, двойной клик, долгое нажатие), а подписываются они по полю info кнопки.

### Шаг 2. Создайте пустой дашборд в Home Assistant

1. Откройте **Настройки - Панели** и нажмите **Добавить панель**.
2. Выберите **Новая панель с нуля**, введите название (например, `Zagotovka`) и нажмите **Создать**.
3. Откройте новую панель из боковой панели.

### Шаг 3. Вставьте файл

1. Нажмите значок карандаша в правом верхнем углу.
2. Откройте меню с тремя точками и выберите **Редактор исходного кода** (в английском интерфейсе **Raw configuration editor**).
3. Выделите весь текст в редакторе, удалите его и вставьте всё содержимое файла `zagotovka_dashboard.yaml`.
4. Нажмите **Сохранить**, закройте редактор и нажмите **Готово**.

В разных версиях Home Assistant названия пунктов немного отличаются, но путь один: изменение панели, затем редактор исходного кода.

В результате получится две вкладки: **Управление** (свет и выключатели, ШИМ, датчики, охрана) и **Кнопки** (плитки клика, двойного клика и долгого нажатия, а также последние нажатия).

### Если на дашборде надпись "Entity not found"

Дашборд ссылается на строго заданные entity id. Если контроллер уже подключали к Home Assistant раньше, на старой прошивке или до Home Assistant 2025.10, часть сущностей может быть там зарегистрирована под другими id (например, `sensor.zagotovka_m_kuhnya`). Home Assistant сохраняет id уже зарегистрированной сущности и игнорирует заранее заданный, поэтому дашборд её не находит.

Проверка: откройте сущность в Home Assistant, нажмите на шестерёнку и посмотрите идентификатор объекта. У датчика DS18B20 он должен выглядеть как `sensor.zagotovka_t28b63a75d0013c7b` (серийный номер строчными буквами).

Как исправить:

1. Откройте **Настройки - Устройства и службы - Устройства**, зайдите в устройство **Zagotovka - M**, нажмите меню с тремя точками и выберите **Удалить**. Вместе с устройством удалятся его сущности, их история и ручные переименования, поэтому заранее проверьте свои автоматизации.
2. Заставьте контроллер опубликовать всё заново: откройте **Настройки - Устройства и службы - MQTT**, нажмите меню с тремя точками и выберите **Перезагрузить** (или перезапустите Home Assistant, или перезагрузите контроллер). Когда Home Assistant сообщает, что он в сети, контроллер отправляет все конфиги заново.
3. Устройство **Zagotovka - M** появится снова, уже с нужными entity id. Обновите страницу дашборда.

### Entity id, которые использует дашборд

| Что | Entity id |
|-----|-----------|
| Выключатель (ID пина) | `switch.zagotovka_sw<ID>` |
| Канал ШИМ | `number.zagotovka_pwm<ID>` |
| Температура DS18B20 | `sensor.zagotovka_t<серийный номер строчными>` |
| Температура и влажность DHT22 | `sensor.zagotovka_dht<ID>_t`, `sensor.zagotovka_dht<ID>_h` |
| Нажатие кнопки (клик / двойной / долгое) | `button.zagotovka_bt<ID>_s`, `_d`, `_l` |
| Последнее нажатие кнопки | `event.zagotovka_bt<ID>` |
| Охрана | `event.zagotovka_sec<ID>` |

Эти id можно использовать в своих дашбордах, сценах и автоматизациях.

## Видеогид по интерфейсу.

### Как пользоваться страницей "Выключатели/Switch" <a href="https://youtu.be/c15h3zleP9g"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/ac0cd8bc598ae492c84d5c126dd97a39/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

<a href="icons/ES_Switch.png"><img src="icons/ES_Switch.png" alt="Схема подключения: двухклавишный выключатель → Zagotovka-CN12" width="220"></a><br><sub>Схема подключения: двухклавишный выключатель → Zagotovka-CN12 · нажмите, чтобы увеличить</sub>

### Как пользоваться страницей "Кнопки/Button" <a href="https://youtu.be/f8DAfwnuwFo"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/43ae50a700eccce80f62fbece67d43bc/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

<a href="icons/ES_Button.png"><img src="icons/ES_Button.png" alt="Схема подключения: кнопка → Zagotovka-CN12" width="220"></a><br><sub>Схема подключения: кнопка → Zagotovka-CN12 · нажмите, чтобы увеличить</sub>

### Как пользоваться страницей "PWM/Encoder(s)" <a href="https://youtu.be/srdu4TXgf0Y"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/7450d85995bfb8fcca32b55c95d941bd/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

<a href="icons/ES_Encoder.png"><img src="icons/ES_Encoder.png" alt="Схема подключения: 2 энкодера → Zagotovka-CN12" width="220"></a><br><sub>Схема подключения: 2 энкодера → Zagotovka-CN12 · нажмите, чтобы увеличить</sub>

### Как пользоваться страницей "Таймеры/Timer" <a href="https://youtu.be/8pgqBO4cKdg"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/1268e322b1618adb77710be2fff14bf2/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Старое видео (ранняя версия).** Веб-интерфейс, код и логика с тех пор сильно улучшились, но общая идея осталась прежней. Как будет время, запишу новое видео и обновлю ссылки.

### Как пользоваться страницей "OneWire" <a href="https://youtu.be/FTfkruXgUT0"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/11652a191dc348f2218f202b141a8c76/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Старое видео (ранняя версия).** Веб-интерфейс, код и логика с тех пор сильно улучшились, но общая идея осталась прежней. Как будет время, запишу новое видео и обновлю ссылки.

<a href="icons/ES_1wire.png"><img src="icons/ES_1wire.png" alt="Схема подключения: датчики 1-Wire → Zagotovka-CN12" width="220"></a><br><sub>Схема подключения: датчики 1-Wire → Zagotovka-CN12 · нажмите, чтобы увеличить</sub>

### Как пользоваться страницей "Безопасность/Security" <a href="https://youtu.be/N9od6Ji41jU"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/0043b0287f85fee9c82f10104955ec85/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Старое видео (ранняя версия).** Веб-интерфейс, код и логика с тех пор сильно улучшились, но общая идея осталась прежней. Как будет время, запишу новое видео и обновлю ссылки.

<a href="icons/ES_Security.png"><img src="icons/ES_Security.png" alt="Схема подключения: охранная система → Zagotovka-CN12" width="220"></a><br><sub>Схема подключения: охранная система → Zagotovka-CN12 · нажмите, чтобы увеличить</sub>

### Как настроить "HTTPS" для удаленного управления из любой точки мира. <a href="https://youtu.be/w-ke9_BD0vk"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/9899433b2f574b507cda7e50bfcd342b/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Старое видео (ранняя версия).** Веб-интерфейс, код и логика с тех пор сильно улучшились, но общая идея осталась прежней. Как будет время, запишу новое видео и обновлю ссылки.

### [Скачать 'CertGeneration.sh'](https://github.com/zagotovka/Zagotovka_M/raw/main/scripts/CertGeneration.sh) для генерации сертификатов (нажмите правой кнопкой мыши и выберите "Сохранить ссылку как").
### Опасный баг, который может привести к летальному исходу! <a href="https://youtu.be/F0R1ltD-ztE"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/1d4476ca90e75804371516bbc6726cdd/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

## Для разработчиков

### Информация для разработчиков фронтенда
Все необходимое находится в папке "web_root". [перейти в web_root](https://github.com/zagotovka/Zagotovka_M/tree/main/web_root)
Для установки и запуска веб-интерфейса с Vite (Debian):
```bash
sudo apt update
sudo apt install nodejs npm
npm init -y
rm -rf node_modules
npm install
npm install preact-router
npm install history
npm run start
```

### Информация для разработчиков бэкенда
- STM32CubeIDE Version: 1.15.1
- FREERTOS Version: V10.2.1 CMSIS_V2
- Mongoose Version: 7.21


<details>
<summary>Отказ от ответственности (юридический текст)</summary>

SPDX-License-Identifier: GPL-2.0-only or commercial

## Внимание:
Данное программное обеспечение является экспериментальным и находится в стадии разработки. Ни при каких обстоятельствах эти файлы не должны использоваться в отношении любой критически важной системы (систем). Использование этих файлов осуществляется на ваш страх и риск. ПРОГРАММНОЕ ОБЕСПЕЧЕНИЕ ПРЕДОСТАВЛЯЕТСЯ «КАК ЕСТЬ», БЕЗ КАКИХ-ЛИБО ГАРАНТИЙ, ЯВНЫХ ИЛИ ПОДРАЗУМЕВАЕМЫХ, ВКЛЮЧАЯ, НО НЕ ОГРАНИЧИВАЯСЬ, ГАРАНТИЯМИ ТОВАРНОГО СОСТОЯНИЯ, ПРИГОДНОСТИ ДЛЯ КОНКРЕТНОЙ ЦЕЛИ И НЕНАРУШЕНИЯ ПРАВ. НИ ПРИ КАКИХ ОБСТОЯТЕЛЬСТВАХ АВТОРЫ ИЛИ ПРАВООБЛАДАТЕЛИ НЕ НЕСУТ ОТВЕТСТВЕННОСТИ ЗА ЛЮБЫЕ ПРЕТЕНЗИИ, УБЫТКИ ИЛИ ДРУГИЕ ОБЯЗАТЕЛЬСТВА, БУДЬ ТО ДОГОВОРНЫЕ, ГРАЖДАНСКО-ПРАВОВЫЕ ИЛИ ИНЫЕ, ВОЗНИКАЮЩИЕ ИЗ, ИЗ ИЛИ В СВЯЗИ С ПРОГРАММНЫМ ОБЕСПЕЧЕНИЕМ, ИСПОЛЬЗОВАНИЕМ ИЛИ ИНЫМИ ДЕЙСТВИЯМИ С ПРОГРАММНЫМ ОБЕСПЕЧЕНИЕМ

## Notice:
This software is experimental and a work in progress. Under no circumstances should these files be used in relation to any critical system(s). Use of these files is at your own risk. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

</details>

## Версии и история

<details>

<summary>Система версионирования</summary>

<small>
Данный проект использует семантическое версионирование. Номер версии имеет формат MAJOR.MINOR.PATCH.

### Объяснение компонентов версии

#### MAJOR (первое число)
- Увеличивается при внесении несовместимых изменений
- Пример: переход с 1.x.x на 2.0.0 означает значительные изменения, которые могут нарушить существующую функциональность

#### MINOR (второе число)
- Увеличивается при добавлении новой функциональности с сохранением обратной совместимости
- Обнуляется при увеличении MAJOR версии
- Пример: переход с 1.1.x на 1.2.0 означает новые функции без нарушения работы существующих

#### PATCH (третье число)
- Увеличивается при исправлении ошибок, не затрагивающих основную функциональность
- Обнуляется при увеличении MAJOR или MINOR версии
- Пример: изменение с 1.1.1 на 1.1.2 означает исправление мелких ошибок
</small>

</details>

### История версий

| Версия | Дата       | Описание               |
|--------|------------|------------------------|
| 1.0.0  | 11-01-2025 | Первый стабильный релиз.|
| 1.0.1  | 3-02-2025 | Исправлены баги в «StartCronTask» и «ModalEditSensor».|
| 1.1.1  | 4-04-2025 | Реализована поддержка HTTPS (добавлен HTTPS-сервер)|
| 2.0.0  | 27.06.2026 | Обновлён веб-интерфейс и библиотека Mongoose (7.13 → 7.21); добавлены: SMS-управление, ограничение сессий с индикацией, PID-контроллер, ШИМ-таймер, установка желаемой частоты ШИМ энкодера (0,05 Гц — 2 МГц); оптимизирован и улучшен код |
| 2.0.1 | 30.06.2026 | Замена cJSON на встроенный JSON API Mongoose, оптимизация кучи и фикс MQTT.|
| 2.0.2 | 02-07-2026 | Реализована: остановка шторма TLS Alert в pollQueue при инвалидировании сессии. |
| 2.1.0 | 15-07-2026 | Добавлена интеграция Zigbee через MQTT-шлюз (SLZB-06p7U). |
| 2.1.1 | 17-07-2026 | Добавлен DTCM pool allocator; ~57 КБ буферов перенесены из .bss. |
| 2.2.0 | 18-07-2026 | Добавлена универсальная привязка Zigbee-диммера к PWM энкодера с автоопределением диапазона. |
| 2.2.1 | 19-07-2026 | 42 «горячие» функции размещены в ITCM RAM для детерминированного выполнения. |
| 2.2.2 | 20-07-2026 | Исправлено сохранение связей Zigbee-выключателя, калибровка диммера и режим обучения. |
| 2.3.0 | 22-07-2026 | Добавлено каскадное удаление связей при смене типа пина на NONE. |
| 2.4.0 | 24-07-2026 | Добавлена универсальная поддержка Zigbee-кнопок с авто-отпусканием и гибким сопоставлением payload. |
| 2.4.1 | 25-07-2026 | Исправлена фильтрация событий кнопок, обработка Zigbee PASSTHROUGH val:0, структурированное логирование. |
| 2.5.0 | 31-07-2026 | Реализовано OTA-обновление прошивки. |
| 2.5.1 | 01-08-2026 | Исправлен аппаратный баг блокировки Flash-памяти. |
| 2.6.0 | 17-08-2026 | Реализован режим Dual Bank (двухбанковая флеш-память). |
| 2.6.1 | 07-09-2026 | Защита ITCM через MPU; исправлена запись NULL в stdout, повреждавшая ITCM. |
| 2.6.2 | 11-09-2026 | Добавлена проверка соответствия .bin-файла прошивки неактивному банку. |
| 2.7.0 | 13-09-2026 | Реализован встроенный MQTT-сервер. |
| 2.8.0 | 14-09-2026 | На Dashboard добавлен живой хвост SYSTEM LOG; версия прошивки встроена в имя релизного .bin-файла. |
| 2.9.0 | 28-09-2026 | Лимит связей pin-to-pin увеличен со 100 до 1024; исправлено усечение Zigbee-ID (значения выше 255) и чтение за границами массива; API связей теперь отдаёт данные чанками; хранилище связей перенесено из DTCM-пула в .bss. |
| 2.9.1 | 29-09-2026 | Исправлено: поле INFO не очищалось; «Save changes» в Edit switch/Connection (а также у кнопок и энкодеров) больше не включает связанные выходы. |
| 2.9.2 | 30-09-2026 | Улучшена обработка таймингов кнопок: мгновенная обработка одиночного клика без поддержки двойного клика, настраиваемый интервал двойного клика через `dcinter` и более детерминированный опрос кнопок с периодом 5 мс. |
| 2.10.0 | 04-10-2026 | Добавлены условия для действий (например, `6:1?R2&!R3`) и библиотека из 12 общих условий; выбор Condition для связей Switch/Encoder и PID; длинные действия отклоняются, а не обрезаются; Bank A собран с -Os. |
| 2.10.1 | 07-10-2026 | Добавлена панель библиотеки условий (C1..C12) с редактированием на месте, счётчиком использования и предупреждающими бейджами для связей с пустыми ячейками на страницах Switch, Encoder и PID; добавлены буквы условий `D`/`DV` (состояние устройства и значение диммера), прежние `R`/`RV` продолжают работать; исправлен ввод заглавных букв в полях Sunrise/Sunset; все справки приведены к единому формату, применены новые иконки меню. |
| 2.11.0 | 08-10-2026 | Веб-интерфейс адаптирован для телефонов; на странице PWM/Encoder pin добавлены строки PWM без энкодера (рубильник On/Off, полярность Normal/Inverted, привязка Zigbee-диммера); PWM переключается по SMS и DTMF; страница Encoder pin переименована, на все страницы добавлены описания. |
| 2.12.0 | 13-10-2026 | В блок справки на каждой странице добавлена кнопка «Копировать справку» (копирует всю справку в формате Markdown, работает и по обычному http); на странице «Логи устройства» справка теперь сворачивается кнопкой «Показать справку» / «Скрыть справку» вместо постоянно раскрытой. |
| 2.12.1 | 13-10-2026 | Исправлено: после успешной OTA-записи устройство могло загружать старую прошивку из-за стирания неверных flash-секторов при замыкании 94-слотового кольца (теперь секторы 22–23 в Dual Bank, с проверкой стирания/записи). Убран спам `[DIAG]` в «Логах устройства». Загрузчик нужно один раз перепрошить программатором. |
| 2.12.2 | 15-10-2026 | Исправлено: PWM-пины с ID от 30 не показывались в окнах PWM-таймера и PID (добавлен облегчённый запрос /api/pwmpins/get, снижен пик кучи); переключатель On/Off теперь работает как главный выключатель для физических и Zigbee-кнопок; после OTA-обновления страница сама переходит на экран входа. Ошибка веб-сборки теперь останавливает сборку прошивки. |
| 2.12.3 | 19-10-2026 | Снижены пики памяти и повышена надёжность веб-интерфейса: ответы API разбиты на страницы, запросы идут по одному, опрос приостановлен при сохранении. Добавлены /api/pins/get и /api/sensors/get; устранены потери данных, усечение полей, ошибки JSON-экранирования и повтор журнала. POST возвращают корректные ошибки 400/507. Загрузка прошивки проверяет сессию и Content-Length до приёма тела; /api/device/eraselast отключён по умолчанию и только POST. |
| 2.13.0 | 21-10-2026 | Добавлена настройка «**Состояние при старте**» для каждого пина (как PowerOnState в Tasmota): для Device/PWM и Zigbee, с отложенным сохранением состояния на USB и адаптивной колонкой с подсказкой. По умолчанию прежнее поведение сохранено. «Duty on restore» переименовано в «Power on state». |
| 3.0.0 | 25-10-2026 | Изменена схема логических ID: физические пины теперь 1..89 (было 0..88), Zigbee 90..289 (было 89..288); сохранённые конфигурации автоматически мигрируют один раз (idver). ID в токен-API, MQTT, SMS-командах и cron-строках сдвинуты на +1. Все страницы веба проверены относительно прежней сборки. Добавлен анимированный логотип Zagotovka Mongoose под тему (нужен @property: Chrome 85+, Safari 16.4+, Firefox 128+; в старых браузерах статичный логотип). |
| 3.0.1 | 26-10-2026 | Повышена надёжность OTA и загрузчика: перед первой пробной загрузкой проверяется CRC32 OTA-образа, при ошибке — откат на предыдущий банк; обычный старт проверяет только MSP. Размер и CRC32 обоих банков хранятся в настройках. Банк, залитый напрямую через ST-Link, определяется автоматически: отображается «прошито напрямую», стирать настройки после каждой прошивки больше не нужно. Записи настроек защищены мьютексом; OTA-состояние сохраняется при стирании кольца настроек. Ограничение: повреждённый образ нельзя отличить от прямой прошивки по содержимому. Требуется однократно перепрошить загрузчик и стереть сектора настроек 22–23; TLS-ключ, сертификат и Telegram-токен нужно ввести заново. |
| 3.0.2 | 27-10-2026 | Написан скрипт `scripts/make_first_flash.py` настраивает микроконтроллер за одну операцию, без повторных запусков: читает `FLASH->OPTCR`, при необходимости переключает на Dual Bank (`nDBANK=0`), ждёт перезапуска, стирает Flash и прошивает `Zagotovka_FIRST_FLASH_vX.X.Xx.bin` (работает в Windows, macOS и Linux; нужен STM32CubeProgrammer, который нужно установить отдельно с официального сайта ST). Устройства, которые уже работают в Dual Bank, скрипт пропускает переключение на Dual Bank. Новые платы нужно перевести в Dual Bank до первой прошивки (скриптом или в CubeProgrammer): простое перетаскивание файла на диск `NODE_F767ZI` режим памяти не меняет! |
| 3.1.0 | 30-10-2026 | Добавлена страница «Пульт управления» (`/remote`): выключатели, PWM, кнопки, Zigbee, PID, охрана и датчики на одном экране; данные — новый постраничный `GET /api/state/remote` (ETag/304), команды — `POST /api/remote/cmd`; логика команд объединена с токен-API и возвращает реальные HTTP-ошибки (400/403/409/429/503). Усилены встроенный MQTT-сервер и Zigbee «состояние при старте»: зависшие слоты шлюза SLZB вытесняются при переподключении с того же IP, счётчики клиентов кэшируются для других задач, а сохранённое состояние Zigbee применяется сразу после подключения шлюза к встроенному брокеру. Справка в вебе: таблицы условий вынесены в общий `condHelp.js`, разделы «Примеры из жизни» сокращены до списков (около 180 КБ меньше в `web_root` до Zopfli), примеры диммера приведены к шкале 0–100; добавлены meta-теги для запуска с домашнего экрана телефона. |
| 3.1.1 | 31-10-2026 | Исправлено: страница «Пульт управления» больше не показывает ложный баннер «нет связи» (ответ 304 считается живой связью, 5xx — нет), при попытке изменить заблокированный элемент телефон вибрирует; устаревшие слоты датчиков OneWire освобождаются при смене типа пина и не попадают на страницу «Пульт управления»; «Состояние при старте» больше не пишет на USB, если ни один выход не в режиме «Last state» или состояние не изменилось. |
| 3.1.2 | 04-11-2026 | Веб: устаревшая подсказка больше не зависает на экране после смены страницы или прокрутки (мгновенное скрытие по mousedown/hashchange/прокрутке/Escape, страховка для удалённого из DOM владельца, устранена гонка в hide()) — один и тот же фикс во всех вкладках. Сеть: соединениям, принятым на web-порты, ставится метка времени accept, поэтому простаивающие «пустые» сокеты (спекулятивные preconnect браузера, Firefox) теперь вытесняются и закрываются watchdog'ом, а не занимают лимит 2 на один IP с RST для реальных запросов; более подробная диагностика REJECT (причина, размер кучи, счётчик по IP) и расшифровка TLS-alert (клиент отверг сертификат / cert-key mismatch) в журнале. |
| 3.2.0 | 11-11-2026 | Добавлено автообнаружение Home Assistant (MQTT Discovery: переключатели, PWM, DS18B20/DHT22, триггеры кнопок и охраны, доступность через `<tx>/status`, состояния с retain); встроенный MQTT-брокер вытесняет дубликаты client-id и принимает до 24 подписок на клиента. Память: стек WebServerTask в DTCM, куча newlib 32→4 КБ, трассировка выделений DTCM. Пульт: HSV-пикер цвета и очередь команд по полям с одним повтором при 429/503. Zigbee: master-off блокирует и яркость с цветом, некорректный диапазон диммера заменяется на 1..254, нажатия кнопок по MQTT работают для Zigbee-кнопок. Веб: контраст плашек обновления, исправлено автозаполнение логина; отладочные логи Mongoose убраны из прошивки. Инструкция и дашборды: `scripts/HOME_ASSISTANT.md`, `scripts/zagotovka_dashboard*.yaml`.|
| 3.3.0 | 15-11-2026 | Перераспределена Flash-память: область загрузчика 256→128 КБ, Bank A и Bank B выросли с 768 до 896 КБ каждый (+256 КБ под прошивку; в Bank B оставалось всего 72 байта), кольцо настроек перенесено в сектор 23 (46 слотов вместо 94). Удалён неиспользуемый код: скрытые эндпоинт и кнопка `eraselast`, демо-API `/api/settings/get` и `/set`. **Загрузчик и Bank A меняют адреса, поэтому OTA не обновит уже установленные платы: перепрошейте через `make_first_flash` (полное стирание) и введите заново настройки, TLS-ключ/сертификат и Telegram-токен.** |
| 3.4.0 | 17-11-2026 | Добавлен режим Zigbee2MQTT: Zigbee-слоты работают через MQTT-брокер с Z2M на отдельном сервере (например, Orange Pi) вместо шлюза SLZB. Команды идут по IEEE, состояния и возможности приходят от Z2M. Прошивка сама узнаёт friendly name устройства из Home Assistant discovery Z2M (нужен `homeassistant: enabled: true`), поэтому переименование в Z2M ничего не ломает. Настройки: диагностика соединения и фрагмент `configuration.yaml` для координатора. Select pin: зелёный/красный бейдж Z2M показывает, получено ли имя. Пересобраны архивы `make_first_flash` (старые отвергали образы больше 768 КБ, банк равен 896 КБ). |
| 3.4.1 | 18-11-2026 | Исправлено: проверка доступности Home Assistant больше не вызывает уведомление "Login attempt failed" в HA каждые 15 секунд (теперь запрашивается `/manifest.json`); длинные действия Zigbee2MQTT (например, `color_temperature_move_stop`) больше не обрезаются, их алиасы совпадают корректно. Веб: индикаторы связи (HA/Z2M/CD) получили подсветку в светлой теме и новую мобильную раскладку; справки в Settings сворачиваются. |
| 3.4.2 | 19-11-2026 | Исправлено: утечки памяти (повреждённый EC-ключ в TLS, зависшее закрытие MQTT) и «замороженный» пул условий после 48 выражений; Zigbee-кнопки и выключатели больше не срабатывают сразу несколькими слотами (имена payload хранятся целиком, у каждого payload один слот-владелец, выключатели используют тот же матчер; пульты с одинаковыми словами нужно переобучить). Защита: HTTP 411 для chunked-тел без Content-Length, проверки мьютексов, очередей, задач и DTCM при старте. Настройки: справка в «Coordinates & Astronomy» скрыта по умолчанию, «Home Assistant» объединён с «HA Discovery». |
| 3.4.3 | 03-12-2026 | Пустая частота PWM (0) теперь означает «без частоты» (выход неактивен, в том числе после перезагрузки); добавлена кнопка «Reset pin» в окнах энкодера/PWM; перевод пина в NONE теперь очищает Encoder B и частоту; Zigbee-пульты с раздельными кнопками on/off сохраняют обе кнопки. PWM-пины, сохранённые с частотой 0, останутся неактивными, пока не задана частота. |
| 3.5.0 | 10-12-2026 | Добавлена кнопка «Скачать дашборд HA» в блоке HA Discovery на странице Settings: дашборд Home Assistant (выключатели, ШИМ, DS18B20/DHT22, охрана, плитки кнопок с названиями из info) собирается в браузере по текущей конфигурации контроллера, без HACS и ручных списков сущностей. |
