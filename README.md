# Domestia DMI gateway for Home Assistant (ESPHome)

Read and emulate the wall buttons of a home automation system with a **Domestia DMI bus** from [Home Assistant](https://www.home-assistant.io),
without reprogramming the controller. A small DIN-rail board with a WT32-ETH01 (ESP32 with Ethernet), running [ESPHome](https://esphome.io).

![The gateway board with the WT32-ETH01](images/board.jpg)

> [!WARNING]
> **Experimental project, at your own risk.** The board connects to 230 V~ and has no CE marking or other certification. Have it connected by a
> qualified person. Nothing here is a finished consumer product.

> This project is not affiliated with, or supported by, Domestia. The name only says what the gateway works with.

## What it does
- **Button presses** (short and long) arrive as events in Home Assistant.
- **Light states**: which outputs of the controller are on.
- **Switching lights** from Home Assistant: the gateway emulates a press on the wall-button bus. Off by default.
- **Learning mode**: the gateway finds out by itself which button belongs to which output. No tables to fill in.
- **The controller stays in charge.** Wall buttons keep switching the lights directly, also when Home Assistant is down. The button loop does run
  through the board; by design it also passes through when the board has no power, but that has not been tested separately.

![The gateway in a distribution cabinet, above a Domestia controller](images/cabinet.jpg)

*The gateway (top right) above a Domestia DMC-012-002. The cabinet was opened for the photo: 230 V~ inside, for qualified persons only.*

## Status
| Part | Status |
|---|---|
| Reading presses and light states, emulating presses | Runs on one real installation (controller DMC-012-002, board v0.2, Ethernet) |
| Generic firmware with learning mode (this repository) | Builds; learning checked against a recording. **Not yet tested on a real bus** |
| WiFi | Not yet tested on a real bus |
| Firmware for supplied boards (`dmi-gateway-supplied-*.yaml`) | Builds, contains no keys or passwords. **Not yet tested on hardware** |
| Hardware design | **Not published yet.** This repository contains the firmware and the manual |
| Other controllers, dimmers, shutters | Unknown / not supported |

**Do you have a Domestia installation?** Reports from other controllers are very welcome: open an issue with your controller type and the values
of *Slots per frame* and *Frame duration*.

## Getting started
Read the **[manual](manual/README.md)**: safety, flashing, wiring, Home Assistant, learning, automations and troubleshooting.

| Folder | Contents | Licence |
|---|---|---|
| [`esphome/`](esphome) | ESPHome component `dmi`, example configuration, firmware for supplied boards, network packages | GPL-3.0-or-later |
| [`manual/`](manual) | User manual and wiring diagram | CC BY-SA 4.0 |

**Interested in the board?** I supply it with the WT32-ETH01 and with the firmware already installed, so you do not have to flash anything to get started.
It is an experimental board, and the design files are not public for now. Would you like to test? Mail
[dmi2esphome@gmail.com](mailto:dmi2esphome@gmail.com) with your controller type, and say whether you will use a network cable (recommended) or WiFi.

## Is this the right project for you?
If your controller is reachable over your **network**, first look at the integrations that talk to it directly. They need no extra hardware, and several
also support dimmers or shutters:
[ha-domestia](https://github.com/julienlebutte/ha-domestia) (DMC-008, TCP),
[domestia-dme-lan](https://github.com/yuricolombi/domestia-dme-lan) (DME-LAN, TCP),
[ha-domestia-hacs](https://github.com/willeja/ha-domestia-hacs) and
[home-assistant-domestia](https://github.com/tomcollinhomeassistant/home-assistant-domestia) (UDP). I have not tested them.

This gateway works on the wiring instead: the wall-button bus and the RS485 module bus. It is meant for a controller **without** a network connection,
or if you want each wall-button press itself, short or long, as an event in Home Assistant.

## How it works
The controller polls the wall buttons over two wires. Every button module has its own time slot and answers by drawing extra current in that
slot. The gateway sits in series in this loop, counts the slots and measures the current, so it knows which button is pressed and for how long. To
emulate a press, it draws the same current in the same slot for a few frames.

The light states come from the RS485 bus between the controller and its output modules. The gateway only listens there; it cannot transmit on it.

Safeguards for transmitting: a master switch that is off by default, only codes that were seen from a real wall button before, at most one press
every 2 seconds, and a hardware circuit that switches the current source off if the firmware hangs.

## Contact and contributing
- **Interested in the board, or anything private:** mail [dmi2esphome@gmail.com](mailto:dmi2esphome@gmail.com). Mention your controller type.
- **Technical questions, bugs and test reports:** [open an issue](https://github.com/StiBek/domestia-esphome-dmi-gateway/issues), so others can
  benefit from the answer. Issues are public: leave out your e-mail address, home address, phone number and other personal details.

Dutch, French and English are fine.

Pull requests are welcome too. Never post your `secrets.yaml`, logs with keys, or dumps of the manufacturer's firmware.

## Licence and liability
Firmware GPL-3.0-or-later, documentation CC BY-SA 4.0; full texts in [`LICENSES/`](LICENSES). Everything is provided without
any warranty. Anyone who builds boards for others or sells them is responsible for the safety and conformity of those boards.
