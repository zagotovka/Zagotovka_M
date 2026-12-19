<div align="center">

# Zagotovka-M

### Wired reliability. Wireless flexibility of Zigbee.
### With Zagotovka-M you can build either solution alone or combine both - your smart home gets the most out of their tandem.

**[Русская версия](README_Ru.md)** | **English** | **[Download firmware](https://github.com/zagotovka/Zagotovka_M/releases/latest)** | **[Video guides](#interface-video-guide)**

![Release](https://img.shields.io/github/v/release/zagotovka/Zagotovka_M?color=14b8a6&label=release)
![License](https://img.shields.io/badge/license-GPL--2.0%20or%20commercial-0ea5e9)
![MCU](https://img.shields.io/badge/MCU-STM32F767-f59e0b)
![Zigbee2MQTT](https://img.shields.io/badge/Zigbee2MQTT-supported-34d399)
![Home Assistant](https://img.shields.io/badge/Home%20Assistant-auto--discovery-fb7185)

<!-- GIF 1 (hero): short loop of the web interface - toggling a lamp, a Zigbee button press, a slider -->
<!-- <img src="icons/gif_hero.gif" alt="Zagotovka-M in action" width="800"> -->

</div>

> **Experimental software.** Do not use it in critical systems. Use at your own risk (full legal text at the bottom of this page).
>
> **Electrical safety.** This project can control mains-powered loads. Read the [Safety](#safety) section before connecting anything.

## Contents

- [What is it?](#what-is-it)
- [How it works](#how-it-works)
- [Safety](#safety)
- [Terms in plain language](#terms-in-plain-language)
- [Quick start](#quick-start)
- [What to buy](#what-to-buy)
- [Adapter boards and Gerber files](#adapter-boards-and-gerber-files)
- [Information for electricians](#information-for-electricians)
- [First flash, OTA update and switching between banks](#firmware)
- [Home Assistant dashboard](#home-assistant-dashboard)
- [Interface video guide](#interface-video-guide)
- [FAQ and troubleshooting](#faq-and-troubleshooting)
- [For developers](#for-developers)
- [License and feedback](#license-and-feedback)
- [Versioning and history](#versioning-and-history)

## What is it?

Zagotovka-M is firmware for a **NUCLEO-F767ZI** board that turns it into a smart home controller. The project fits **wired automation**, systems built **entirely on wireless Zigbee devices**, and **combined setups** where wired and wireless devices work together in one system.

In practice a controller consists of two parts:

- a ready-made **NUCLEO-F767ZI** development board (the "brain" with Ethernet, USB and ST-LINK programmer on board);
- one **adapter board** (a simple custom PCB, see [Adapter boards and Gerber files](#adapter-boards-and-gerber-files)) to which switches, buttons, relays and sensors are connected.

In the wired setup you can connect up to **89 physical pins** for wall switches, buttons, relays, PWM dimmers, encoders and temperature sensors. In the wireless scenario **200 virtual slots** are available for Zigbee devices: lamps, buttons, sensors, relays and other peripherals.

Wired and wireless devices live in one system and can interact with each other: a wall switch turns on a Zigbee lamp, a Zigbee button toggles a wired relay, and an automation can dim the lights at sunset.

By combining the reliability of a wired solution with the flexibility and extensibility of Zigbee, you get the most out of both approaches under one "roof" - in a single smart home control system.

Everything is set up in a browser. No code, no YAML, no compiling.

## How it works

![How Zagotovka-M fits into your smart home](icons/architecture_en.svg)

The wired part works on its own, with no network services at all. For the wireless part the controller talks to the outside world through a single standard channel: **MQTT**. That is why it fits into almost any setup:

- **Zigbee gateway or coordinator.** Any coordinator that Zigbee2MQTT supports (USB stick, Ethernet, Wi-Fi or serial adapter). Zagotovka-M does not care which brand you use.
- **Zigbee2MQTT.** Installed on a separate machine: Orange Pi, Raspberry Pi, Docker, NAS, or next to Home Assistant. The controller learns the capabilities of every device from Zigbee2MQTT by itself.
- **Home Assistant.** Installed anywhere on your network. The controller publishes its switches, lights, sensors and buttons through [MQTT Discovery](https://github.com/zagotovka/Zagotovka_M/commit/71c61772975126c5fee4b2aa127eb2abeac606f2), and they appear in Home Assistant without any manual setup.

Zigbee2MQTT, the MQTT broker and Home Assistant can all run together on one single-board computer such as an Orange Pi 3 or a Raspberry Pi (this is how the author runs it), or on separate machines. It is up to you.

**You only enter the addresses on the Global Settings page** (MQTT broker, Zigbee2MQTT, Home Assistant, coordinator). After that the controller connects to everything and starts working. Moved Home Assistant to another server? Change one address and you are done.

<!-- GIF 2: Global Settings page - typing the broker address, indicators HA / Z2M turn green -->
<!-- <img src="icons/gif_settings.gif" alt="Global Settings" width="800"> -->

Prefer no Zigbee2MQTT at all? **Hub mode** is a separate mode in which a Zigbee gateway connects directly to the controller's built-in MQTT broker. It implements the MQTT protocol used by SLZB gateways running SLZB-OS and is currently verified with the SLZB-06p7U. This is not a generic gateway protocol: with any other coordinator, use the Zigbee2MQTT mode described above.

> **The operating mode of the Zigbee coordinator depends on `zb_mode`:**
> - **`zb_mode = 0` — Zigbee2MQTT is off.** The coordinator/gateway must work in **Hub mode** and connect directly to the controller's built-in MQTT broker.
> - **`zb_mode = 1` — Zigbee2MQTT is on.** The controller works through **Zigbee2MQTT**, and the coordinator must work as a **Zigbee2MQTT adapter (Zigbee coordinator mode)**.
>
> You can change `zb_mode` on the **Global Settings** page: use the toggle in the **Zigbee2MQTT** block header and press **Save changes**.

### Switching the Zigbee mode

To switch the mode, open the controller's web interface, go to **Global Settings**, toggle the switch in the **Zigbee2MQTT** block header, and press **Save changes**.

| Toggle | `zb_mode` | Controller mode | Coordinator / gateway requirement | Zigbee2MQTT |
|---|---|---|---|---|
| **Off** | `0` | Hub | A gateway running compatible SLZB-OS firmware (currently verified: SLZB-06p7U) connects directly to the controller's built-in MQTT broker. | Not used |
| **On** | `1` | Zigbee2MQTT | Any coordinator supported by Zigbee2MQTT as an adapter (USB stick, Ethernet, Wi-Fi or serial adapter). | Runs on a separate computer alongside the MQTT broker (and optionally Home Assistant) |

> **Some coordinators support both modes — Hub and Zigbee2MQTT adapter.** Such dual-mode models usually cost a little more, but they do not guarantee full Zigbee device support. In Hub mode, compared with a full Zigbee2MQTT server and its device converter library, some devices, device modes or MQTT messages may be unsupported or processed incorrectly — the author's SLZB-06p7U in Hub mode is an example of these limitations. Check support for your specific devices and required features before buying.

> **IMPORTANT: re-pair Zigbee devices after changing the coordinator mode.** If a coordinator previously worked in Hub mode and is then switched to Zigbee2MQTT adapter (Zigbee coordinator) mode — or vice versa, from Zigbee2MQTT adapter mode to Hub mode — all Zigbee devices must be paired/reconnected again, even if they still show as connected. Do not assume a device works just because it is displayed as connected: reset it and pair it again in the new mode.

New controllers start in Hub mode (the toggle is Off). You can change the mode at any time without reflashing. Developers building from source can change the default in `Core/Inc/setings.h` (`#define ZB_MODE 0`), but on a flashed controller the value is stored in `settings.ini` and changed from the web interface.

### Hub mode: `zb_mode = 0` (toggle Off)

The Zigbee gateway connects directly to the controller's built-in MQTT broker. Zigbee2MQTT, an external MQTT broker and a separate single-board computer are not required.

**Pros**
- Minimum hardware: NUCLEO-F767ZI + adapter board + a compatible Hub-mode gateway. No Orange Pi/Raspberry Pi, no Zigbee2MQTT server and no external MQTT broker.
- Best fit for autonomous systems such as a greenhouse, garage, country house or a small wired + wireless setup where Home Assistant dashboards and cloud integrations are not needed.
- Fewer services to install, update and monitor; all control and configuration are in the controller's web interface.
- Wired and wireless devices still work together, and automations run on the controller.

**Cons**
- Limited gateway choice: currently Hub mode implements the SLZB-OS gateway protocol, verified with the SLZB-06p7U. It is not a universal protocol for arbitrary coordinators.
- The Zigbee2MQTT ecosystem (its device converters, integrations and updates) is not used; the Zigbee capabilities are determined by Hub mode and the gateway's firmware.
- If you later switch to `zb_mode = 1`, you will need a coordinator that works as a Zigbee2MQTT adapter and a separate computer for Zigbee2MQTT and the MQTT broker.

### Zigbee2MQTT mode: `zb_mode = 1` (toggle On)

Zigbee2MQTT runs on a separate computer, talks to the coordinator and exchanges MQTT messages with the controller. This is the universal mode for any coordinator supported by Zigbee2MQTT and the natural choice for a full smart home with Home Assistant.

**Pros**
- Any coordinator supported by Zigbee2MQTT works as an adapter: USB stick, Ethernet, Wi-Fi or serial adapter.
- Full Zigbee2MQTT ecosystem: device converters, Home Assistant integration, dashboards and numerous third-party integrations.
- Easily combined with wired automation in a full-home system; Zigbee2MQTT, the MQTT broker and Home Assistant can run on one single-board computer (Orange Pi 3, Raspberry Pi, NAS or Docker).
- Flexible placement of services and future expansion.

**Cons**
- You need a separate always-on computer/server for Zigbee2MQTT and the MQTT broker (plus Home Assistant if required).
- More components to configure, update and monitor: coordinator, Zigbee2MQTT, broker, Home Assistant and the network between them.
- Higher total cost, power consumption and complexity than Hub mode.

> **Which coordinator should I buy?** It depends on the chosen `zb_mode`: Hub mode needs a compatible SLZB-OS gateway, while Zigbee2MQTT mode needs a coordinator supported by Zigbee2MQTT as an adapter. See the examples in [What to buy](#what-to-buy).

### Three ways to build your system

| Scenario | `zb_mode` | What you need | What is optional |
|---|---|---|---|
| **Wired only** | Not relevant | NUCLEO-F767ZI + adapter board + power supply + Ethernet cable (only for setup and control from a browser) | Home Assistant, MQTT, Zigbee2MQTT |
| **Wired + Zigbee via Zigbee2MQTT** | `1` (toggle On) | The same controller + Zigbee coordinator + MQTT broker + Zigbee2MQTT on a computer (Orange Pi, Raspberry Pi, NAS or Docker) | Home Assistant |
| **Wireless with Hub mode** | `0` (toggle Off) | The same controller + a Zigbee gateway with compatible firmware (see Hub mode above) connected to the controller's built-in MQTT broker | Separate Zigbee2MQTT server, Home Assistant |

You can start with the wired-only setup and add Zigbee or Home Assistant later: the controller does not need to be reflashed.

## Safety

- **Mains voltage is dangerous.** 230/400 V can kill. Wiring of mains circuits, relays, fuses, earthing and enclosures must be done by a qualified electrician and must follow local electrical codes.
- The microcontroller works with **low voltage (3.3 V logic)**. Never connect mains voltage directly to NUCLEO pins. Use certified relays or solid-state relay modules, a fuse and a proper enclosure; keep mains and low-voltage wiring separated.
- Use the power supply and DC-DC converter with the voltage and current ratings required by your board and relays. Do not power the controller from an unknown or unstabilised source.
- The software is **experimental** and is provided "AS IS" without warranty. Do not use it in life-safety, medical, fire, security or other critical systems. See the full [legal text](#license-and-feedback).
- Watch the author's video about a [dangerous bug that can have fatal consequences](#interface-video-guide) before controlling power loads; it explains the risk and what to check.

## Terms in plain language

| Term | What it means here |
|---|---|
| **NUCLEO-F767ZI** | A ready-made STMicroelectronics board with an STM32F767 microcontroller, Ethernet, USB and a built-in ST-LINK programmer. |
| **Adapter board** | A small custom PCB (Zagotovka, Zagotovka-CN11, CN12, Zagotovka-10) that connects field wiring to the NUCLEO board. |
| **Pin / GPIO** | A low-voltage input or output line of the controller. Physical pins are numbered 1–89 in the web interface; Zigbee slots continue from 90 to 289. |
| **PWM** | Pulse-width modulation, used for smooth dimming or fan speed control. In the Russian interface it is called ШИМ. |
| **Encoder** | A rotary control (for example a volume knob) that can also be used to dim a light. |
| **1-Wire / OneWire** | A bus for digital sensors such as DS18B20 temperature probes. |
| **MQTT / MQTT broker** | A message broker: a small server through which devices exchange data. Home Assistant, Zigbee2MQTT and the controller all connect to it. |
| **Zigbee2MQTT (Z2M)** | A program that talks to a Zigbee coordinator and turns Zigbee devices into MQTT messages. |
| **Coordinator / gateway** | A Zigbee radio adapter (for example a network gateway or a USB dongle) that communicates with Zigbee lamps, buttons and sensors. |
| **Home Assistant (HA)** | A popular open-source smart home platform. Optional: the wired part of Zagotovka-M works without it. |
| **MQTT Discovery / entity id** | A standard way for Home Assistant to create devices automatically. An entity id is the name Home Assistant gives to a switch or sensor, e.g. `switch.zagotovka_sw6`. |
| **Firmware, flashing, OTA** | Firmware is the program inside the controller. Flashing means writing it to the board. OTA is updating it over the network from the web interface. |
| **Bootloader, Bank A / Bank B** | The bootloader starts the firmware. Flash memory is split into two banks, so a new firmware can be written to the inactive bank and the old one kept for rollback. |
| **ST-LINK** | The programmer built into the NUCLEO board, connected to a computer over USB for the first flash. |

## Quick start

1. **Prepare the hardware.** Buy a NUCLEO-F767ZI and order/make one adapter board (see [What to buy](#what-to-buy) and [Adapter boards and Gerber files](#adapter-boards-and-gerber-files)). Solder the connectors as shown in the assembly video.
2. **Flash the firmware.** Follow [First flash, OTA update and switching between banks](#firmware). On a new board the program `make_first_flash` does the whole first flash in one run.
3. **Connect the controller.** Connect the NUCLEO board to your router with an Ethernet cable and apply power. By default the controller gets an IP address from your router via DHCP.
4. **Open the web interface.** Find the controller's IP address in your router's list of DHCP clients (or with a network scanner) and open `http://<controller-ip>:8000` in a modern browser. The default login is `admin` and the default password is `12345678` — change them in **Settings** right away. If HTTPS is enabled later, use `https://<controller-ip>:8443`.
5. **Configure the basics.** On the **Global Settings** page choose the interface language, time zone and network settings. For the wired-only setup no MQTT server is required. For Zigbee and Home Assistant enter the addresses of your MQTT broker, Zigbee2MQTT and Home Assistant here.
6. **Add devices.** Open the **Select pin(s)** page, choose a physical pin (or a Zigbee slot), select its type (switch, button, PWM, Zigbee, sensor...) and link it to what it should control. Changes take effect immediately, with no recompiling.
7. **Get a Home Assistant dashboard** (optional): press **Download HA dashboard** in the HA Discovery block of **Settings** and follow [Home Assistant dashboard](#home-assistant-dashboard).
8. **Watch the video guides** below for every page.

Requirements for the integrations: in Zigbee2MQTT set `homeassistant: enabled: true` (the controller learns device names from it); Home Assistant 2025.10 or newer is needed for the predefined entity ids.

## What to buy

### Basic kit

The list below matches the author's assembly. The exact set depends on the adapter board version and what you plan to connect — check the assembly video and the board's BOM before ordering. Quantities matter: some items are sold in packs that are enough for several boards.

1. [<img src="icons/1.png" width="100">](https://aliexpress.ru/wholesale?SearchText=NUCLEO-F767ZI&g=y&page=1) **NUCLEO-F767ZI** — the main controller board (one per controller).
2. [<img src="icons/3.png" width="100">](https://aliexpress.ru/wholesale?SearchText=Jumper+cap+2.54&g=y&page=1) **Jumper cap 2.54 mm** — for the board's configuration jumpers.
3. [<img src="icons/4.png" width="100">](https://aliexpress.ru/wholesale?SearchText=10pcs+2.54MM+pitch+MALE+SOCKET+straight+idc+box+headers+&g=y&page=1) **20P and 5P 2.54 mm connectors** — for connecting wiring and the GSM module.
4. [<img src="icons/5.png" width="100">](https://aliexpress.ru/wholesale?SearchText=10+%D1%88%D1%82.+2%252C54+%D0%BC%D0%BC+80+Pin+%D1%88%D0%B0%D0%B3+%D1%88%D1%82%D1%8B%D1%80%D0%B5%D0%B2%D0%BE%D0%B9+%D0%B4%D0%B2%D1%83%D1%85%D1%80%D1%8F%D0%B4%D0%BD%D1%8B%D0%B9&g=y&page=1) **2 pcs. 2.54 mm 80-pin male dual-row headers** — to connect the adapter board to the NUCLEO.
5. [<img src="icons/6.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9A%D0%BB%D0%B5%D0%BC%D0%BC%D0%BD%D0%B0%D1%8F+%D0%BA%D0%BE%D0%BB%D0%BE%D0%B4%D0%BA%D0%B0+KF301-+2+P&g=y&page=1) **Terminal block KF301-2P** — screw terminals for field wires.
6. [<img src="icons/7.png" width="100">](https://aliexpress.ru/item/1005008062387765.html) **Dual-row connector FC-6P and FC-20P 2.54 mm** — board connectors.
7. [<img src="icons/8.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9F%D0%BB%D0%BE%D1%81%D0%BA%D0%B8%D0%B9+%D0%BB%D0%B5%D0%BD%D1%82%D0%BE%D1%87%D0%BD%D1%8B%D0%B9+%D0%BA%D0%B0%D0%B1%D0%B5%D0%BB%D1%8C+%D0%B4%D0%BB%D1%8F+IDC+2%252C0+%D0%BC%D0%BC+FC+&g=y&page=1) **Flat ribbon cable for IDC FC connector 2.54 mm, 40P and 12P** — connects boards/connectors.
8. [<img src="icons/9.png" width="100">](https://aliexpress.ru/wholesale?SearchText=resistor&g=y&page=1) **Resistors 2.2K (90 pcs.) and 10K (90 pcs.)** — pull-up/pull-down resistors for inputs and sensors.
9. [<img src="icons/10.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9A%D0%B0%D0%B1%D0%B5%D0%BB%D1%8C-%D0%BF%D0%B5%D1%80%D0%B5%D1%85%D0%BE%D0%B4%D0%BD%D0%B8%D0%BA+%D1%81+Micro+USB+%D0%BD%D0%B0+OTG&g=y&page=1) **Micro USB 5-pin male to USB adapter cable** — for the USB OTG port.
10. [<img src="icons/11.png" width="100">](https://aliexpress.ru/wholesale?SearchText=DC-DC+Buck+Converter+4.5V-16V+9V+12V+to+5V+3.3V+Step-down+Power+Voltage+Regulator+Module+Efficiency+98%25&g=y&page=1) **DC-DC buck converter** — steps the supply voltage down to the logic voltage.
11. [<img src="icons/19.png" width="100"><img src="icons/20.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%A2%D0%B2%D0%B5%D1%80%D0%B4%D0%BE%D1%82%D0%B5%D0%BB%D1%8C%D0%BD%D1%8B%D0%B9+%D1%80%D0%B5%D0%BB%D0%B5%D0%B9%D0%BD%D1%8B%D0%B9+%D0%BC%D0%BE%D0%B4%D1%83%D0%BB%D1%8C&g=y&page=1) **Solid-state relay module** — for switching loads; choose the type and current rating for your load.
12. [<img src="icons/21.png" width="100">](https://aliexpress.ru/wholesale?SearchText=2.54mm+Double+Row+Straight+Female+2-40P&g=y&page=1) **Dual-row female connector** — mates with the pin headers.

You will also need a **power supply** suitable for your adapter board and relays (the DC-DC converter above accepts 4.5–16 V input; check the board schematic/video), an **Ethernet cable**, and basic tools for soldering and assembly. A USB cable and the ST-LINK connector are used only for the first flash.

### Optional extras

1. [<img src="icons/2.png" width="100">](https://aliexpress.ru/wholesale?SearchText=GSM+Module+SIM800L&g=y&page=1) **GSM module SIM800L** — optional SMS/DTMF control and backup notifications.
2. [<img src="icons/12.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%AD%D0%BD%D0%BA%D0%BE%D0%B4%D0%B5%D1%80&g=y&page=1) **Encoder** — rotary control for dimming or other actions.
3. [<img src="icons/13.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9F%D1%80%D0%BE%D0%B2%D0%BE%D0%B4%D0%BD%D0%BE%D0%B9+%D0%BC%D0%B0%D0%B3%D0%BD%D0%B8%D1%82%D0%BD%D1%8B%D0%B9+%D0%B4%D0%B2%D0%B5%D1%80%D0%BD%D0%BE%D0%B9%2C+%D0%BE%D0%BA%D0%BE%D0%BD%D0%BD%D1%8B%D0%B9+%D0%BA%D0%BE%D0%BD%D1%82%D0%B0%D0%BA%D1%82%D0%BD%D1%8B%D0%B9+%D0%B3%D0%B5%D1%80%D0%BA%D0%BE%D0%BD&g=y&page=1) **Reed switch** — door/window security sensor.
4. [<img src="icons/14.png" width="100">](https://aliexpress.ru/wholesale?SearchText=ds18b20&g=y&page=1) **DS18B20** — 1-Wire temperature sensor.
5. [<img src="icons/15.png" width="100">](https://aliexpress.ru/wholesale?SearchText=dht22&g=y&page=1) **DHT22** — temperature and humidity sensor.
6. [<img src="icons/16.png" width="100">](https://aliexpress.ru/wholesale?SearchText=TTP223&g=y&page=1) **TTP223** — capacitive touch button module.
7. [<img src="icons/18.png" width="100">](https://aliexpress.ru/wholesale?SearchText=%D0%9A%D0%B0%D0%B1%D0%B5%D0%BB%D1%8C+Dupont+Line+%D0%B4%D0%BB%D1%8F+Arduino&g=y&page=1) **Dupont/jumper wires** — for quick prototyping and sensor connections.

> 💡 AliExpress links are given for convenience and may be regional. You can buy the same standard parts from any electronics supplier; for international orders use your local store or a global marketplace and search by the part name.

### Which Zigbee coordinator to buy

The required coordinator depends on the controller's Zigbee mode (`zb_mode`; see [Switching the Zigbee mode](#switching-the-zigbee-mode)). Most coordinators work in only one role: either a Hub-mode gateway or a Zigbee2MQTT adapter. Some models support both roles, but they usually cost a little more and may have weaker Zigbee device support than a full Zigbee2MQTT server and its converter library — some devices, device modes or MQTT messages may be unsupported or processed incorrectly (the author's SLZB-06p7U in Hub mode is an example). Check support for your devices before buying.

| Your scenario | `zb_mode` | Coordinator and equipment |
|---|---|---|
| **Wired only** | Not relevant | No Zigbee coordinator is needed: NUCLEO-F767ZI + adapter board + power supply. |
| **Greenhouse, garage, country house or another autonomous wireless/combined setup without Zigbee2MQTT and Home Assistant** | `0` — Hub (toggle Off) | A Zigbee gateway with compatible SLZB-OS firmware for Hub mode (currently verified: SLZB-06p7U). It connects directly to the controller's built-in MQTT broker. A single-board computer is not needed. |
| **Full smart home: wired + wireless, Zigbee2MQTT, Home Assistant, dashboards and integrations** | `1` — Zigbee2MQTT (toggle On) | A Zigbee coordinator supported by Zigbee2MQTT as an adapter (USB stick or Ethernet/Wi-Fi/serial adapter) + a single-board computer or server (Orange Pi 3, Raspberry Pi, NAS or Docker host) running Zigbee2MQTT and an MQTT broker; Home Assistant is optional and can run on the same machine. |

> 💡 **Example.** If you only plan to automate a greenhouse, there is no point buying a single-board computer for Zigbee2MQTT, Home Assistant and an MQTT broker: a Hub-mode gateway plus the STM32 controller is enough (`zb_mode = 0`). If you want to automate a whole house and combine wired and wireless devices, choose Zigbee2MQTT mode (`zb_mode = 1`) and budget for an adapter coordinator plus a single-board computer with Zigbee2MQTT, an MQTT broker and Home Assistant.

The same controller firmware supports both modes, and `zb_mode` can be changed at any time without reflashing. However, the coordinator hardware must match the selected mode. If you switch a coordinator from Hub to Zigbee2MQTT adapter mode or back (for example, a dual-mode model), re-pair all Zigbee devices even if they still show as connected.

## Adapter boards and Gerber files

The author provides several adapter board versions. They differ in connector layout and supported peripherals; the wiring examples in this README use **Zagotovka-CN12**. Before ordering, watch the board video and choose the version that matches your plans. If you are unsure which one you need, ask in [GitHub Issues](https://github.com/zagotovka/Zagotovka_M/issues).

<a id="gerber"></a>

### Gerber files: <a href="https://youtu.be/3tv2-pYXrjg"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/private/9b2cea71a3b7a72765657751a905738c/?p=SsnMQCw9kL5LmihFU1ot_Q"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Old video (in Russian, earlier version).** The web interface and logic have improved a lot since then, but the general idea is the same. A new video will replace it when time allows.

Each board has two **different** things: **① Gerber** — the files you send to a factory to have the board made, **② Video** — how to install and solder the components onto it.

The "Get Gerber" link opens the board in the EasyEDA editor. To download production files, use the editor menu **File → Export → Gerber** (in EasyEDA Pro the menu path may be slightly different). Send the resulting Gerber archive to a PCB manufacturer, then buy and solder the components from the list above.

> 💡 Links open in the same tab (GitHub does not allow anything else). To keep this project page open, hold `Ctrl` (`Cmd` on Mac) while clicking, or use the middle mouse button.

| Board | ① 📥 Gerber (to order the PCB) | ② 🎬 Video: how to solder the components |
|:--|:--|:--|
| **Zagotovka** | <a href="https://easyeda.com/editor#id=\|e6a461cf7da546748c711f5ae1138cd7\|2ffd4d2211de4b4ba91e1188545134c2">📥 Get Gerber</a> | <a href="https://youtu.be/w0WXJZGVEcE"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/379bbd05209e42ae4bc755abe877d68a"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |
| **Zagotovka-CN11** | <a href="https://easyeda.com/editor#id=\|23ee55cfd3e24ca19753cbba7066c13f\|d1e252ee42ab4fbfb84c61a65fa2982f">📥 Get Gerber</a> | <a href="https://youtu.be/OGTnweiTuz0"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/2831d1cfa79e40ffcf0ad34559bb1b80"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |
| **Zagotovka-CN12** | <a href="https://easyeda.com/editor#id=\|7e31c289e9f742a2acfa7db54bbde58a\|30d6a426a32f425b8c8ff5ba5bdb792b">📥 Get Gerber</a> | <a href="https://youtu.be/EYjwThbyG20"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/68b67927d1ecbc2c59c420301e0df0ce"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |
| **Zagotovka-10** | <a href="https://easyeda.com/editor#id=\|125ff34d97324d308c97b01793449de7\|1bc69b35cc6d419080bf3461774739e3">📥 Get Gerber</a> | <a href="https://youtu.be/vI82CgbMa5M"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="20" height="20" style="vertical-align: middle"> YouTube</a> &nbsp;·&nbsp; <a href="https://rutube.ru/video/6a8b91108d6502bd6332cc448e748996"><img src="/icons/Rutube.png" alt="Rutube" width="44" height="22" style="vertical-align: middle"></a> |

**Where to order PCB manufacturing (Russian forum thread):** [discussion on community.alexgyver.ru](https://community.alexgyver.ru/threads/resheno-u-kogo-zakazyvat-pechatnye-platy-vo-vremja-dejstvija-sankcij.6818/page-9).

### Assembly and connection <a href="https://youtu.be/sVl37ufr6b0"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/53e2d9baa9089a44879859d835399c4b/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

Wiring examples (click a picture to enlarge):

<!-- To add a new diagram: copy one <td> block below, change the file name and the caption. -->
<table>
  <tr>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Switch.png" target="_blank"><img src="icons/ES_Switch.png" alt="Wiring diagram: 2-gang wall switch → Zagotovka-CN12" width="260"></a><br>
      <sub>2-gang wall switch</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Button.png" target="_blank"><img src="icons/ES_Button.png" alt="Wiring diagram: Button → Zagotovka-CN12" width="260"></a><br>
      <sub>Button</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Encoder.png" target="_blank"><img src="icons/ES_Encoder.png" alt="Wiring diagram: 2 rotary encoders → Zagotovka-CN12" width="260"></a><br>
      <sub>2 rotary encoders</sub>
    </td>
  </tr>
  <tr>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_Security.png" target="_blank"><img src="icons/ES_Security.png" alt="Wiring diagram: Security → Zagotovka-CN12" width="260"></a><br>
      <sub>Security</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <a href="icons/ES_1wire.png" target="_blank"><img src="icons/ES_1wire.png" alt="Wiring diagram: 1-Wire sensors → Zagotovka-CN12" width="260"></a><br>
      <sub>1-Wire sensors</sub>
    </td>
  </tr>
</table>

## Information for electricians

<a id="electricians"></a>

### Information for electricians: <a href="https://youtu.be/dl3f8Jo28ps"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/a7eb1218174d5f78254775de943bdcde/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Old video (in Russian, earlier version).** The web interface and logic have improved a lot since then, but the general idea is the same. A new video will replace it when time allows.

**A wiring scheme with junction boxes is NOT suitable for the wired part of this project!** The controller needs direct access to every line, so all cables must go from each point to the electrical panel ("star" topology). A daisy-chain through junction boxes does not allow individual control and diagnostics. If your house is already wired this way, the wired part of Zagotovka-M cannot be used with it — but the controller can still be used for wireless Zigbee automation only.

<p float="left">
  <a href="/icons/provoda_OLD.png" target="_blank">
    <img src="/icons/provoda_OLD.png" alt="Wrong wiring: cables connected through junction boxes" width="200" />
  </a>
  <a href="/icons/OLD_sxema.png" target="_blank">
    <img src="/icons/OLD_sxema.png" alt="Wrong topology: junction boxes" width="200" />
  </a>
</p>
<sub>❌ Not suitable for the wired part: daisy-chain wiring through junction boxes (only Zigbee automation is available in this case).</sub>

### Direct wiring is required for the wired part:
From each point (outlet, switch, ceiling lamp, etc.) directly to the electrical panel!

<p float="left">
<a href="/icons/provoda_NEW.png" target="_blank">
  <img src="/icons/provoda_NEW.png" alt="Correct wiring: every cable goes directly to the electrical panel" width="200" />
</a>
<a href="/icons/New_sxema.png" target="_blank">
    <img src="/icons/New_sxema.png" alt="Correct topology: star wiring to one panel" width="200" />
  </a>
</p>
<sub>✅ Correct: every point has its own cable going directly to the panel.</sub>

<a id="firmware"></a>

## First flash, OTA update and switching between banks <a href="https://youtu.be/U6J6iVNDbac"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/627de51dbb90285f19c4a72822cfd823/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

The video shows in detail how to flash a new board (or an STM32 after a full erase), how to update the firmware from the web interface (OTA) and how to switch between banks.

**[Download firmware](https://github.com/zagotovka/Zagotovka_M/releases/latest)**. Both current firmware images are also available in the [Proshivka](https://github.com/zagotovka/Zagotovka_M/tree/main/Proshivka) folder.

The flash memory is split into two banks, **Bank A** and **Bank B**. The first flash writes the bootloader and the Bank A image. After that the firmware can be updated over the network: the new image goes into the inactive bank.

| Situation | What to do |
|---|---|
| New board, or the STM32 has been fully erased | [First flash](#1-first-flash-windows-macos-linux) over USB |
| The controller works and a new version is out | [OTA update](#2-ota-update-from-the-web-interface) |
| You need the firmware stored in the other bank | [Switch banks](#3-switching-between-banks) |

### 1. First flash (Windows, macOS, Linux)

A brand-new STM32 chip has its memory set up in the "single" way. Zagotovka_M needs the "dual" way (it is called **Dual Bank**, the option `nDBANK = 0`). The firmware cannot change this by itself: when the memory mode changes, everything stored in the chip is destroyed, including the bootloader. So the mode is changed from the outside, **before** the firmware is written.

You do not have to do it by hand. The program `make_first_flash` does everything in one run. It is a standalone program in the `Proshivka/First_flash` folder; neither Python nor STM32CubeProgrammer is needed for the prebuilt versions.

1. It takes the bootloader and the newest Bank A firmware from this repository on GitHub (the version is read from the `VERSION` file), or from the project folder if it finds one next to the program, and builds one file `Zagotovka_FIRST_FLASH_<version>.bin` (the bootloader + the Bank A firmware).
2. It asks the chip which memory mode it has.
3. If the chip is in the old ("single") mode, it switches it to Dual Bank and waits until the chip restarts (up to 40 seconds, usually much less).
4. It erases the whole chip, writes the file and checks that the data was written correctly.
5. It prints `DONE`.

If something is wrong (a file is missing, the chip is not connected), the program stops and says why, before it touches the chip.

**How to run it:**

1. Download the whole project: on the [project page](https://github.com/zagotovka/Zagotovka_M) click "Code" -> "Download ZIP" and unpack the archive (on Windows: right click -> "Extract All").
2. In the unpacked project open the folder `Proshivka/First_flash/<your system>` (`Windows`, `Linux`, `MAC/Mac_Intel` or `MAC/Mac_Apple_Silicon`) and unpack the archive that lies there. The program finds the bootloader and the firmware files of the project by itself, so no internet connection is needed.
3. Connect the board to the computer with a USB cable (the ST-LINK connector).
4. Open a terminal in the folder with the unpacked program and run it:
   - Windows: in Explorer open the unpacked folder, type `powershell` in the address bar, press Enter and run `.\make_first_flash.exe` (double-clicking the file also works).
   - Linux: run `chmod +x make_first_flash`, then `./make_first_flash`.
   - macOS: run `xattr -d com.apple.quarantine make_first_flash` once (the system blocks files downloaded from the internet), then `chmod +x make_first_flash` and `./make_first_flash`. Choose the folder for your processor: `Mac_Apple_Silicon` for Apple Silicon (M1 and newer) or `Mac_Intel` for Intel Macs. To check, open the Apple menu, then "About This Mac" and look at the "Chip" or "Processor" line.

After `DONE` the board restarts by itself and starts the firmware; the terminal must show `[BOOT] Flash: Dual Bank (OK)`. If you only want to build the file and not touch the chip, run the program with `--image-only`; all options are shown by `--help`.

If you start the program outside the project folder, it downloads the bootloader and the newest Bank A firmware from GitHub into the temporary folder of the computer (the system cleans it later). Without internet it then uses the files it downloaded earlier and the bootloader built into it, and the Bank A `.bin` file has to be given with `--bank-a` (or dragged onto the program), for example `.\make_first_flash.exe --offline --bank-a "C:\path\Zagotovka_Bank_A_v<version>.bin"`. To flash a fixed version instead of the newest one, add `--ref <tag>` (any tag or branch of the repository).

> Do not just drag the `FIRST_FLASH` file onto the `NODE_F767ZI` USB drive of a brand-new board. Dragging a file does not change the memory mode, so the bootloader would print an error and would not start the firmware. Use the program above.

**Two things that depend on the operating system, not on the program:**

- **Windows.** The WinUSB driver for ST-LINK is needed. Without it the program says `The debug probe could not be created`. Download "ST-LINK USB driver" ([STSW-LINK009](https://www.st.com/en/development-tools/stsw-link009.html)) from the official ST site, unpack the archive, run `stlink_winusb_install.bat` as administrator and plug the board in again. This is done once per computer.
- **Windows, "Windows protected your PC".** The program is not signed yet, so SmartScreen warns about an unknown publisher. Click "More info", then "Run anyway". If Windows 11 instead shows "Smart App Control blocked an app" with only an "Okay" button, that protection cannot be bypassed for a single program: it lets an unsigned program run only if Microsoft's cloud service considers it safe. You can turn Smart App Control off in Windows Security (App & browser control, Smart App Control settings) for the time of flashing and turn it on again afterwards. On older Windows 11 builds the "On" option is unavailable after it was switched off; update Windows first, and if it is still unavailable, use the registry (command prompt as administrator, then restart the computer or run `CiTool.exe -r`): `reg add "HKLM\SYSTEM\CurrentControlSet\Control\CI\Policy" /v VerifiedAndReputablePolicyState /t REG_DWORD /d 1 /f` turns it on, `/d 2` turns on evaluation mode, `/d 0` turns it off. This method is not offered in the Windows settings, so use it at your own risk.
- **Linux.** If the program says that it does not see the ST-LINK, but on another computer everything works, then your user has no right to use the USB device. Install the package with the `udev` rules (Debian/Ubuntu: `sudo apt install stlink-tools`, Arch: `sudo pacman -S stlink`, Fedora: `sudo dnf install stlink`) and plug the board in again. macOS needs no driver.

After flashing, connect Ethernet and power and follow steps 3–6 of the [Quick start](#quick-start).

### 2. OTA update from the web interface

No USB cable or programmer is needed.

1. Open the **Firmware Update** page and look at **Active bank**.
2. Download the `.bin` file for the **other** bank: if Bank B is active you need the Bank A image, and if Bank A is active you need the Bank B image. Both files are in the [Proshivka](https://github.com/zagotovka/Zagotovka_M/tree/main/Proshivka) folder or in the release assets.
3. Press **Upload new firmware (.bin)** and select the file. Do not power the board off during the update.
4. After the update the page returns to the login screen. Log in again.
5. On the **Firmware Update** page check **Version**, **Active bank** and **Status** (it should be `Committed`).

The bootloader checks the new image before its first start and rolls back to the previous firmware if the check fails.

`flashed directly (not via OTA)` next to a bank means that its image was written with a programmer, so no version is shown for it. This is normal after the first flash.

> Boards with firmware older than **3.3.0** cannot be updated to 3.3.0 or newer over OTA because the flash layout has changed. Flash them with `make_first_flash` and enter the settings, TLS key/certificate and Telegram token again. Boards already running 3.3.0 or newer can use OTA normally.

### 3. Switching between banks

On the **Firmware Update** page the **Bank control** block has a button that switches to the other bank: **Switch to Bank A** or **Switch to Bank B**. Use it to go back to the firmware stored there, for example the previous version. After switching, log in again and check **Active bank** and **Version**.

The **Reboot device** button only restarts the controller.

## Home Assistant dashboard

The controller publishes its switches, PWM channels, temperature sensors, buttons and security triggers to Home Assistant through MQTT Discovery. To see them all on one screen you do not need HACS or hand-written entity lists: the web interface builds a ready dashboard from the current configuration of your controller. A more detailed description is in [`scripts/HOME_ASSISTANT.md`](scripts/HOME_ASSISTANT.md) (in Russian).

### Video: forwarding data to Home Assistant <a href="https://youtu.be/XBlPPXCEP1Y"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/d5ff965fed53c8ffa37b4a1d56d59133/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

A video guide on automating the "forwarding" of data from Zagotovka-M to Home Assistant: how the controller's data gets into Home Assistant and how to use it there.

### Before you start

1. The **MQTT** integration in Home Assistant is connected to the same broker as the controller.
2. Home Assistant is version **2025.10 or newer** (the controller sends predefined entity ids).
3. The **HA Discovery** switch is **On** on the **Settings** page of the controller.
4. The device **Zagotovka - M** is visible in Home Assistant under **Settings - Devices & services - MQTT**.

### Step 1. Download the dashboard from the controller

Open the **Settings** page, find the **HA Discovery** block and press **Download HA dashboard**. The browser saves the file `zagotovka_dashboard.yaml`.

<img src="icons/ha_discovery_download.png" alt="HA Discovery block with the Download HA dashboard button" width="450">

- The dashboard is built from the configuration at the moment of pressing the button. Added a pin, a sensor or a button? Download the file again and replace the dashboard contents (Step 3).
- The titles follow the interface language (Russian or English).
- Button tiles are created only for the actions that are set (click, double click, long press), and are titled from the button's info field.

### Step 2. Create an empty dashboard in Home Assistant

1. Open **Settings - Dashboards** and press **Add dashboard**.
2. Choose **New dashboard from scratch**, enter a title (for example `Zagotovka`) and press **Create**.
3. Open the new dashboard from the sidebar.

### Step 3. Paste the file

1. Press the pencil icon in the top right corner.
2. Open the three-dot menu and choose **Raw configuration editor**.
3. Select all the text in the editor, delete it and paste the whole content of `zagotovka_dashboard.yaml`.
4. Press **Save**, close the editor and press **Done**.

Menu item names differ slightly between Home Assistant versions, but the path is always the same: edit the dashboard, then the raw configuration editor.

The result is two tabs: **Control** (lights and switches, PWM, sensors, security) and **Buttons** (click, double click and long press tiles, and the last presses).

### If the dashboard shows "Entity not found"

The dashboard refers to fixed entity ids. If the controller was connected to Home Assistant earlier, with an older firmware or before Home Assistant 2025.10, some entities may already be registered there under other ids (for example `sensor.zagotovka_m_kuhnya`). Home Assistant keeps the id of an already registered entity and ignores the predefined one, so the dashboard cannot find it.

To check, open the entity in Home Assistant, press the gear icon and look at the entity id. For a DS18B20 sensor it must look like `sensor.zagotovka_t28b63a75d0013c7b` (the lowercase serial number).

How to fix it:

1. Open **Settings - Devices & services - Devices**, open the device **Zagotovka - M**, press the three-dot menu and choose **Delete**. This removes its entities together with their history and with any manual renaming, so check your automations first.
2. Ask the controller to publish everything again: open **Settings - Devices & services - MQTT**, press the three-dot menu and choose **Reload** (or restart Home Assistant, or reboot the controller). When Home Assistant reports that it is online, the controller sends all the configs again.
3. The device **Zagotovka - M** appears again, now with the expected entity ids. Refresh the dashboard page.

### Entity ids used by the dashboard

| What | Entity id |
|------|-----------|
| Switch (pin ID) | `switch.zagotovka_sw<ID>` |
| PWM channel | `number.zagotovka_pwm<ID>` |
| DS18B20 temperature | `sensor.zagotovka_t<serial number in lowercase>` |
| DHT22 temperature and humidity | `sensor.zagotovka_dht<ID>_t`, `sensor.zagotovka_dht<ID>_h` |
| Button press (click / double / long) | `button.zagotovka_bt<ID>_s`, `_d`, `_l` |
| Last button press | `event.zagotovka_bt<ID>` |
| Security | `event.zagotovka_sec<ID>` |

You can use these ids in your own dashboards, scenes and automations.

## Interface video guide.

Each page of the web interface has a video demonstration. The headings are linked to YouTube and Rutube.

### How to use the "Switches" page <a href="https://youtu.be/c15h3zleP9g"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/ac0cd8bc598ae492c84d5c126dd97a39/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

Configuring wall switches: pin type, links and actions.

<a href="icons/ES_Switch.png"><img src="icons/ES_Switch.png" alt="Wiring diagram: 2-gang wall switch → Zagotovka-CN12" width="220"></a><br><sub>Wiring diagram: 2-gang wall switch → Zagotovka-CN12 · click to enlarge</sub>

### How to use the "Buttons" page <a href="https://youtu.be/f8DAfwnuwFo"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/43ae50a700eccce80f62fbece67d43bc/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

Buttons and their gestures: single click, double click and long press.

<a href="icons/ES_Button.png"><img src="icons/ES_Button.png" alt="Wiring diagram: button → Zagotovka-CN12" width="220"></a><br><sub>Wiring diagram: button → Zagotovka-CN12 · click to enlarge</sub>

### Guide to using the PWM and Encoders page <a href="https://youtu.be/srdu4TXgf0Y"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/7450d85995bfb8fcca32b55c95d941bd/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

PWM dimming, dimmer polarity, encoder inputs and Zigbee dimmer binding.

<a href="icons/ES_Encoder.png"><img src="icons/ES_Encoder.png" alt="Wiring diagram: 2 rotary encoders → Zagotovka-CN12" width="220"></a><br><sub>Wiring diagram: 2 rotary encoders → Zagotovka-CN12 · click to enlarge</sub>

### How to use the "Timers" page <a href="https://youtu.be/8pgqBO4cKdg"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/1268e322b1618adb77710be2fff14bf2/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Old video (in Russian, earlier version).** The web interface and logic have improved a lot since then, but the general idea is the same. A new video will replace it when time allows.

Cron-like timers, sunrise/sunset and scheduled actions.

### How to use the "OneWire" page <a href="https://youtu.be/FTfkruXgUT0"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/11652a191dc348f2218f202b141a8c76/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Old video (in Russian, earlier version).** The web interface and logic have improved a lot since then, but the general idea is the same. A new video will replace it when time allows.

Connecting and configuring 1-Wire temperature sensors (DS18B20).

<a href="icons/ES_1wire.png"><img src="icons/ES_1wire.png" alt="Wiring diagram: 1-Wire sensors → Zagotovka-CN12" width="220"></a><br><sub>Wiring diagram: 1-Wire sensors → Zagotovka-CN12 · click to enlarge</sub>

### How to use the "Security" page <a href="https://youtu.be/N9od6Ji41jU"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/0043b0287f85fee9c82f10104955ec85/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Old video (in Russian, earlier version).** The web interface and logic have improved a lot since then, but the general idea is the same. A new video will replace it when time allows.

Security inputs, reed switches and alarm events.

<a href="icons/ES_Security.png"><img src="icons/ES_Security.png" alt="Wiring diagram: Security → Zagotovka-CN12" width="220"></a><br><sub>Wiring diagram: Security → Zagotovka-CN12 · click to enlarge</sub>

### How to set up "HTTPS" for remote management from anywhere in the world <a href="https://youtu.be/w-ke9_BD0vk"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/9899433b2f574b507cda7e50bfcd342b/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

> **Old video (in Russian, earlier version).** The web interface and logic have improved a lot since then, but the general idea is the same. A new video will replace it when time allows.

HTTPS encrypts the connection to the controller (port `8443`). The video shows how to create a certificate and enable HTTPS in the settings. The certificate files are usually generated on a computer with OpenSSL.

### [Download 'CertGeneration.sh'](https://github.com/zagotovka/Zagotovka_M/raw/main/scripts/CertGeneration.sh) for certificate generation (right-click and select "Save link as").

A helper script for generating a self-signed certificate. Run it on a Linux/macOS machine with OpenSSL installed, then upload the generated certificate and key in the controller's HTTPS settings as shown in the HTTPS video.

### Dangerous bug that can lead to fatal consequences! <a href="https://youtu.be/F0R1ltD-ztE"><img src="/icons/icons8-youtube-48.png" alt="YouTube" width="24" height="24" style="vertical-align: middle"></a>&nbsp;&nbsp;<a href="https://rutube.ru/video/1d4476ca90e75804371516bbc6726cdd/"><img src="/icons/Rutube.png" alt="Rutube" width="50" height="26" style="vertical-align: middle"></a>

A video about an important safety issue that can have fatal consequences. Watch it before using the controller to control power circuits; the video explains the conditions and protective measures.

## FAQ and troubleshooting

**Do I need MQTT, Zigbee2MQTT and Home Assistant for the wired setup?**
No. The wired part works autonomously. You only need a network connection to open the web interface; MQTT, Zigbee2MQTT and Home Assistant can be added later.

**I flashed the board but cannot find the web interface.**
Check that the Ethernet cable is connected to the router and the board is powered. Look for the controller's IP address in the router's DHCP client list (by default DHCP is enabled). Then open `http://<controller-ip>:8000`. If the router has several subnets or VLANs, make sure your computer is on the same network.

**What is the default login and password?**
Login `admin`, password `12345678`. Change the password in **Settings** immediately after the first login, especially if the controller is reachable from other devices.

**The board is not detected by `make_first_flash`.**
Check the USB cable and the ST-LINK connector. On Windows install the ST-LINK WinUSB driver; on Linux install `stlink-tools`/udev rules as described in [First flash](#1-first-flash-windows-macos-linux).

**A Zigbee device is visible in Zigbee2MQTT but has no name or cannot be learned.**
Check that Zigbee2MQTT has `homeassistant: enabled: true`, and that the broker address, Zigbee2MQTT address and coordinator are set in **Global Settings**. The controller learns device capabilities from Zigbee2MQTT automatically.

**The Home Assistant dashboard says "Entity not found".**
Follow [If the dashboard shows "Entity not found"](#if-the-dashboard-shows-entity-not-found).

**An OTA update does not start or says the image is for the wrong bank.**
The controller expects the image for the currently inactive bank (the other bank). Download the matching Bank A or Bank B `.bin` file from [Proshivka](https://github.com/zagotovka/Zagotovka_M/tree/main/Proshivka) or the release page, and make sure the board is running 3.3.0 or newer (older firmware must be reflashed with `make_first_flash`).

**Where can I ask a question or report a bug?**
Open an issue on [GitHub](https://github.com/zagotovka/Zagotovka_M/issues) and include the firmware version, board version, what you did and what happened. For Russian-speaking users there is also the [PCB ordering forum thread](https://community.alexgyver.ru/threads/resheno-u-kogo-zakazyvat-pechatnye-platy-vo-vremja-dejstvija-sankcij.6818/page-9) and the author's project page.

## For developers

### Information for frontend developers

Everything you need is in the `web_root` folder. [go to web_root](https://github.com/zagotovka/Zagotovka_M/tree/main/web_root)

To install and run the web interface with Vite (Debian):

```bash
cd web_root
sudo apt update
sudo apt install nodejs npm
npm install
npm run start
```

For a production build run `npm run build` in the same folder. The project already has `package.json` and `package-lock.json`; there is no need to run `npm init` or delete `node_modules` on a clean checkout.

### Information for backend developers

- STM32CubeIDE Version: 1.15.1
- FREERTOS Version: V10.2.1 CMSIS_V2
- Mongoose Version: 7.21

The firmware consists of the main application (`Bank_A` / `Bank_B` build configurations) and the bootloader (`Bootloader`). Open the project in STM32CubeIDE, import the corresponding build configuration and build/flash it with the ST-LINK programmer. The `Bank_A`/`Bank_B` images and the first-flash program are built from the same sources; see `scripts/make_first_flash.py` and the `Proshivka` folder for packaging details.

## License and feedback

The project is licensed under **GPL-2.0-only or commercial** (SPDX: `GPL-2.0-only or commercial`). See the full [disclaimer and license text](#license-and-feedback) below; for commercial licensing contact the author via [GitHub](https://github.com/zagotovka/Zagotovka_M/issues).

- Project page: [github.com/zagotovka/Zagotovka_M](https://github.com/zagotovka/Zagotovka_M)
- Issues and suggestions: [GitHub Issues](https://github.com/zagotovka/Zagotovka_M/issues)
- Firmware releases: [Releases](https://github.com/zagotovka/Zagotovka_M/releases/latest)
- Additional Home Assistant notes (in Russian): [`scripts/HOME_ASSISTANT.md`](scripts/HOME_ASSISTANT.md)

<details>
<summary>Disclaimer (legal text)</summary>

SPDX-License-Identifier: GPL-2.0-only or commercial

## Warning:
This software is experimental and a work in progress. Under no circumstances should these files be used in relation to any critical system(s). Use of these files is at your own risk. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

## Внимание:
Данное программное обеспечение является экспериментальным и находится в стадии разработки. Ни при каких обстоятельствах эти файлы не должны использоваться в отношении любой критически важной системы (систем). Использование этих файлов осуществляется на ваш страх и риск. ПРОГРАММНОЕ ОБЕСПЕЧЕНИЕ ПРЕДОСТАВЛЯЕТСЯ «КАК ЕСТЬ», БЕЗ КАКИХ-ЛИБО ГАРАНТИЙ, ЯВНЫХ ИЛИ ПОДРАЗУМЕВАЕМЫХ, ВКЛЮЧАЯ, НО НЕ ОГРАНИЧИВАЯСЬ, ГАРАНТИЯМИ ТОВАРНОГО СОСТОЯНИЯ, ПРИГОДНОСТИ ДЛЯ КОНКРЕТНОЙ ЦЕЛИ И НЕНАРУШЕНИЯ ПРАВ. НИ ПРИ КАКИХ ОБСТОЯТЕЛЬСТВАХ АВТОРЫ ИЛИ ПРАВООБЛАДАТЕЛИ НЕ НЕСУТ ОТВЕТСТВЕННОСТИ ЗА ЛЮБЫЕ ПРЕТЕНЗИИ, УБЫТКИ ИЛИ ДРУГИЕ ОБЯЗАТЕЛЬСТВА, БУДЬ ТО ДОГОВОРНЫЕ, ГРАЖДАНСКО-ПРАВОВЫЕ ИЛИ ИНЫЕ, ВОЗНИКАЮЩИЕ ИЗ, ИЗ ИЛИ В СВЯЗИ С ПРОГРАММНЫМ ОБЕСПЕЧЕНИЕМ, ИСПОЛЬЗОВАНИЕМ ИЛИ ИНЫМИ ДЕЙСТВИЯМИ С ПРОГРАММНЫМ ОБЕСПЕЧЕНИЕМ

</details>

## Versioning and history

<details>

<summary>Versioning system</summary>

<small>
This project uses semantic versioning. The version number follows the MAJOR.MINOR.PATCH format.

### Version components explained

#### MAJOR (first number)
- Increased for incompatible changes
- Example: changing from 1.x.x to 2.0.0 means significant changes that may break existing functionality

#### MINOR (second number)
- Increased when adding new functionality while maintaining backward compatibility
- Reset when MAJOR version increases
- Example: changing from 1.1.x to 1.2.0 means new features without breaking existing ones

#### PATCH (third number)
- Increased when fixing bugs that don't affect core functionality
- Reset when MAJOR or MINOR version increases
- Example: changing from 1.1.1 to 1.1.2 means fixing minor bugs
</small>

</details>

### Version history



<details>
<summary>Full version history</summary>

| Version | Date       | Description               |
|---------|------------|---------------------------|
| 1.0.0   | 11-01-2025 | First stable release.|
| 1.0.1   | 3-02-2025 | Fixed bugs in "StartCronTask" and "ModalEditSensor".|
| 1.1.1   | 4-04-2025 | Added HTTPS support (HTTPS server implementation)|
| 2.0.0   | 27.06.2026 | Updated web interface and Mongoose library (7.13 → 7.21); added: SMS control, session limiting with indication, PID controller, PWM timer, desired encoder PWM frequency setting (0.05 Hz — 2 MHz); optimized and refactored code |
| 2.0.1 | 30.06.2026 | Replaced cJSON with Mongoose's built-in JSON API, heap optimization, and MQTT fix.|
| 2.0.2 | 02-07-2026 | Implemented: stop TLS Alert storm in pollQueue on session invalidation.|
| 2.1.0 | 15-07-2026 | Added Zigbee integration via MQTT gateway (SLZB-06p7U).|
| 2.1.1 | 17-07-2026 | Added DTCM pool allocator; migrated ~57 KB of buffers from .bss.|
| 2.2.0 | 18-07-2026 | Added universal Zigbee dimmer → encoder PWM binding with auto-detected range.|
| 2.2.1 | 19-07-2026 | Placed 42 hot functions in ITCM RAM for deterministic execution.|
| 2.2.2 | 20-07-2026 | Fixed Zigbee switch connection persistence, dimmer calibration, and learning mode.|
| 2.3.0 | 22-07-2026 | Added cascade deletion of connections when a pin type is set to NONE.|
| 2.4.0 | 24-07-2026 | Added universal Zigbee button support with auto-release and flexible payload matching.|
| 2.4.1 | 25-07-2026 | Fixed button event filtering, Zigbee PASSTHROUGH val:0 handling, and structured logging.|
| 2.5.0 | 31-07-2026 | Implemented OTA firmware update.|
| 2.5.1 | 01-08-2026 | Fixed a hardware bug with Flash memory lock.|
| 2.6.0 | 17-08-2026 | Implemented Dual Bank mode (dual-bank flash).|
| 2.6.1 | 07-09-2026 | Protected ITCM with MPU; fixed a NULL stdout write that corrupted ITCM.|
| 2.6.2 | 11-09-2026 | Added validation that the .bin firmware matches the inactive bank.|
| 2.7.0 | 13-09-2026 | Implemented a built-in MQTT server.|
| 2.8.0 | 14-09-2026 | Added live SYSTEM LOG tail to the Dashboard; embedded firmware version in release .bin file names.|
| 2.9.0 | 28-09-2026 | Raised the pin-to-pin link limit from 100 to 1024; fixed Zigbee ID truncation (IDs above 255) and out-of-bounds reads; links API now streamed in chunks; moved link storage from the DTCM pool to .bss.|
| 2.9.1 | 29-09-2026 | Fixed: empty INFO field could not be cleared; "Save changes" in Edit switch/Connection (also buttons, encoders) no longer turns on linked outputs.|
| 2.9.2 | 30-09-2026 | Improved button timing: immediate single-click handling without double-click support, configurable double-click interval via `dcinter`, and more deterministic 5 ms button polling. |
| 2.10.0 | 04-10-2026 | Added action conditions (e.g. `6:1?R2&!R3`) with a library of 12 shared conditions; Condition selector for Switch/Encoder links and PID; over-long actions are rejected, not truncated; Bank A now built with -Os. |
| 2.10.1 | 07-10-2026 | Added a Conditions library panel (C1..C12) with in-place editing, usage counters and warning badges for links to empty cells on the Switch, Encoder and PID pages; added the `D`/`DV` condition letters for device state and dimmer value (`R`/`RV` still work); fixed the Sunrise/Sunset fields rejecting uppercase letters; unified the formatting of all help sections and applied new menu icons. |
| 2.11.0 | 08-10-2026 | Made the web interface usable on phones; added PWM rows without an encoder to the PWM/Encoder pin page (On/Off switch, Normal/Inverted polarity, Zigbee dimmer binding); PWM can be switched by SMS and DTMF; renamed the Encoder pin page and added descriptions to all pages. |
| 2.12.0 | 13-10-2026 | Added a "Copy help" button to the help panel on every page (copies the whole help as Markdown, also works over plain http); the Device Logs page now has a "Show Help" / "Hide Help" button instead of an always-expanded help. |
| 2.12.1 | 13-10-2026 | Fixed OTA updates booting old firmware after successful writes: wrong flash sectors were erased when the 94-slot ring wrapped (now sectors 22–23 in Dual Bank mode, with erase/write verification). Reduced [DIAG] log flooding on the Device Logs page. Bootloader must be reflashed once with a programmer. |
| 2.12.2 | 15-10-2026 | Fixed: PWM pins with ID 30 and above were missing in the PWM timer and PID modals (added the lightweight /api/pwmpins/get request, lower heap peak); the On/Off slider now acts as a master enable for physical and Zigbee buttons; the page reloads to the login screen after an OTA update. A web build error now aborts the firmware build. |
| 2.12.3 | 19-10-2026 | Reduced heap peaks and hardened web UI/API: paginated responses, one request at a time, polling paused during saves. Added /api/pins/get and /api/sensors/get; fixed data loss, field truncation, JSON escaping, and log issues. POSTs return proper 400/507 errors. Firmware upload validates session and Content-Length first; /api/device/eraselast is disabled by default and POST-only. |
| 2.13.0 | 21-10-2026 | Added a per-pin "**State on power-up**" setting (like Tasmota PowerOnState): supports Device/PWM pins and Zigbee, with delayed USB state saving and a responsive column with tooltip. Existing behavior preserved by default. Renamed “Duty on restore” to “Power on state.” |
| 3.0.0 | 25-10-2026 | Shifted the logical ID scheme: physical pins now use IDs 1..89 (was 0..88), Zigbee 90..289 (was 89..288); saved configs are migrated automatically once (idver). IDs in the token API, MQTT, SMS commands and cron strings are shifted by +1. Reviewed every web page. Added an animated Zagotovka Mongoose logo (needs @property support: Chrome 85+, Safari 16.4+, Firefox 128+; older browsers show a static logo). |
| 3.0.1 | 26-10-2026 | OTA/bootloader reliability: bootloader verifies OTA image CRC32 before first trial boot and rolls back on mismatch; normal boot checks only MSP. Both banks’ size/CRC32 are stored in settings. Direct ST-Link flashes are detected and their stale version/CRC reset, showing “flashed directly” on the Firmware Update page. Settings writes are mutex-protected; OTA state survives settings-ring erase. Limitation: corrupted and directly flashed images are indistinguishable by content. One-time reflash of bootloader and erase of settings sectors 22–23 required; TLS key/certificate and Telegram token must be re-entered. |
| 3.0.2 | 27-10-2026 | Wrote the scripts/make_first_flash.py script, which prepares the microcontroller in a single operation, with no repeated runs: it reads FLASH->OPTCR, switches to Dual Bank if necessary (nDBANK=0), waits for the restart, erases the Flash, and programs Zagotovka_FIRST_FLASH_vX.X.Xx.bin (works on Windows, macOS, and Linux; requires STM32CubeProgrammer, which must be installed separately from the official ST website). For devices already running in Dual Bank, the script skips the Dual Bank switch. New boards must be switched to Dual Bank before the first flash (via the script or in CubeProgrammer): simply dragging the file onto the NODE_F767ZI drive does not change the memory mode! |
| 3.1.0 | 30-10-2026 | Added the Remote control page (`/remote`) with switches, PWM, buttons, Zigbee, PID, security and sensors on one screen, powered by paginated `GET /api/state/remote` (ETag/304) and `POST /api/remote/cmd`; hardened the built-in MQTT server and Zigbee power-on, including stale SLZB gateway eviction, cached gateway/client counts and immediate application of the saved power-on state; reworked web help with shared condition tables in `condHelp.js`, shortened examples, corrected 0–100 dimmer scale, mobile home-screen meta tags and about 180 KB smaller `web_root` before Zopfli. |
| 3.1.1 | 31-10-2026 | Fixed: the Remote control page no longer shows a false "no connection" banner (304 counts as a live link, 5xx does not) and the phone vibrates when a locked control is touched; stale OneWire sensor slots are released when a pin type changes and no longer appear on the Remote control page; "State on power-up" no longer writes to USB when no output uses "Last state" or the state is unchanged. |
| 3.1.2 | 04-11-2026 | Web: the stale global tooltip no longer stays visible after hash navigation or scroll (immediate hide on mousedown/hashchange/scroll/Escape, fallback for a detached owner, hide() race fixed) — same fix in all duplicated tabs. Network: sockets accepted on the web ports get an accept timestamp, so idle empty sockets (browser speculative preconnects, Firefox) are now evicted and closed by the watchdog instead of exhausting the 2-per-IP limit and resetting real requests (RST); richer REJECT diagnostics (reason, heap stats, per-IP count) and decoded TLS alerts (client-rejected certificate / cert-key mismatch) in the log. |
| 3.2.0 | 11-11-2026 | Added Home Assistant MQTT Discovery (switches, PWM, DS18B20/DHT22, button and security triggers, `<tx>/status` availability, retained states); the built-in MQTT broker evicts duplicate client-ids and allows 24 subscriptions per client. Memory: WebServerTask stack in DTCM, newlib heap 32→4 KB, DTCM allocations traced. Remote page: HSV color picker and per-field command queue with one retry on 429/503. Zigbee: master-off also blocks dimmer and color, invalid dimmer ranges fall back to 1..254, MQTT button presses work for Zigbee buttons. Web: update-alert contrast, login autofill fix; Mongoose debug logs removed from flash. Guide and dashboards: `scripts/HOME_ASSISTANT.md`, `scripts/zagotovka_dashboard*.yaml`.|
| 3.3.0 | 15-11-2026 | Rebalanced the Flash layout: bootloader area 256→128 KB, Bank A and Bank B grew from 768 to 896 KB each (+256 KB for firmware; Bank B had only 72 bytes left), the settings ring moved to sector 23 (46 slots instead of 94). Removed dead code: the hidden `eraselast` endpoint and button, and the unused demo API `/api/settings/get` and `/set`. **The bootloader and Bank A change addresses, so OTA cannot update existing boards: reflash with `make_first_flash` (full chip erase) and re-enter the settings, TLS key/certificate and Telegram token.** |
| 3.4.0 | 17-11-2026 | Added the Zigbee2MQTT mode: Zigbee slots work through an MQTT broker with Z2M on a separate server (e.g. an Orange Pi) instead of an SLZB gateway. Commands go by IEEE; states and capabilities come from Z2M. The firmware learns each device's friendly name from Z2M Home Assistant discovery (needs `homeassistant: enabled: true`), so renaming in Z2M breaks nothing. Settings: connection diagnostics and a `configuration.yaml` snippet for the coordinator. Select pin: a green/red Z2M badge shows whether the name was received. Rebuilt the `make_first_flash` archives (the old ones rejected images above 768 KB; the bank is 896 KB). |
| 3.4.1 | 18-11-2026 | Fixed: the Home Assistant reachability check no longer causes a "Login attempt failed" notification in HA every 15 seconds (it now requests `/manifest.json`); long Zigbee2MQTT action names (e.g. `color_temperature_move_stop`) are no longer truncated and their aliases match correctly. Web: link indicators (HA/Z2M/CD) got a light-theme glow and a better mobile layout; help blocks in Settings are collapsible. |
| 3.4.2 | 19-11-2026 | Fixed: memory leaks (malformed EC key in TLS, stuck MQTT close) and the condition pool staying frozen after 48 expressions; Zigbee buttons and switches no longer fire several slots at once (full payload names are stored, one slot owns each payload, switches use the same matcher; relearn remotes that had duplicate words). Hardening: HTTP 411 for chunked bodies without Content-Length, startup checks for mutexes, queues, tasks and DTCM. Settings: help hidden by default in Coordinates & Astronomy, "Home Assistant" merged into "HA Discovery". |
| 3.4.3 | 03-12-2026 | Empty PWM frequency (0) now means "no frequency" (output stays inactive, also after reboot); added "Reset pin" to the encoder/PWM modals; setting a pin to NONE now clears Encoder B and frequency; Zigbee remotes with separate on/off buttons keep both buttons. PWM pins saved with frequency 0 stay inactive until a frequency is set. |
| 3.5.0 | 10-12-2026 | Added a "Download HA dashboard" button to the HA Discovery block in Settings: it builds a ready Home Assistant dashboard (switches, PWM, DS18B20/DHT22, security, button tiles titled from each button's info) in the browser from the current configuration, with no HACS and no manual entity lists. |
| 3.5.1 | 19-12-2026 | Fixed Hub-mode Zigbee MQTT subscriptions (narrow per-slot filters, resubscription on slot changes), Power On State timing, dropped-log diagnostics, and Zigbee learn/USB memory leaks. Updated link indicators and both READMEs (flashing/HA guides, mode and coordinator choice, re-pairing after mode changes). |

</details>

