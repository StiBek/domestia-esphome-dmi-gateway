# DMI gateway – manual

Connect a Domestia installation with DMI wall buttons to **Home Assistant**, without reprogramming the controller.

- **See button presses:** every press on a wall button, short or long, arrives as an event in Home Assistant.
- **See light states:** which outputs are on or off.
- **Switch lights** from Home Assistant: the gateway "presses" a button itself.
- **Learning mode:** the gateway learns by itself which button belongs to which output. There are no tables to fill in.

The gateway is a board carrying a WT32-ETH01 (ESP32 with Ethernet) and runs [ESPHome](https://esphome.io).

> This project is not affiliated with Domestia. The name is only used to say what the gateway works with.

## Contents
1. [Safety](#1-safety--read-this-first)
2. [What you need](#2-what-you-need)
3. [Putting the firmware on the WT32](#3-putting-the-firmware-on-the-wt32)
4. [Wiring](#4-wiring)
5. [Adding it to Home Assistant](#5-adding-it-to-home-assistant)
6. [Commissioning: check and learn](#6-commissioning-check-and-learn)
7. [Using it in automations](#7-using-it-in-automations)
8. [Troubleshooting](#8-troubleshooting)
9. [Limitations](#9-limitations)

---

## 1. Safety – read this first

> [!WARNING]
> **The board runs on 230 V~.** Have it connected in the distribution board by a qualified person, with the power off and
> according to the local wiring regulations (in Belgium: the AREI/RGIE). Feed the board through a circuit breaker.

- **Protection against touch:** the board sits open in a DIN-rail holder. Protection comes from the cover plate of the
  distribution board: never power the panel without that plate.
- **Separation:** keep the low-voltage wires (DMI bus, RS485, network cable) apart from the 230 V wires.
- **No USB on the bus:** the board's ground is the minus of the DMI bus. Never connect a USB cable or a computer to the gateway
  while it is on the bus. The first firmware goes onto the WT32 **separately from the board** (chapter 3); all later updates go
  over the network.
- **Responsibility:** you use the gateway at your own risk. Anyone who builds or sells boards for others is responsible for the
  CE marking (low voltage and EMC).

## 2. What you need

| What | Notes |
|---|---|
| DMI gateway board | An experimental board, supplied with the WT32 and the firmware already installed. The design files are not published yet. |
| WT32-ETH01 | Comes with the board. Replacing it? Not the ETH02. The module plugs into the two headers on the board. |
| Camdenboss CIME/M DIN-rail holder | The board (121.25 × 72 × 1.6 mm) slides into its grooves. |
| USB-TTL adapter with **3.3 V logic** and a **5 V** supply pin | Only to flash a WT32 yourself (chapter 3): it has no USB port. |
| Network cable, or WiFi | Ethernet is recommended in a metal distribution board. |
| Home Assistant | With the ESPHome integration (included by default). |
| ESPHome 2026.11 or newer | Only to build or update the firmware yourself: the *ESPHome Device Builder* (Home Assistant add-on) or `pip install esphome` on a computer. |
| Multimeter | To check the polarity of the DMI bus. |

## 3. Putting the firmware on the WT32

> [!TIP]
> **Did your board come with the firmware installed? Skip this chapter** and go to [Wiring](#4-wiring). For WiFi, come back to step 3.3 once
> the board is wired and the cover plate is on. This chapter is for a new or replaced WT32, or if you want your own configuration.

Do this on the workbench, with the WT32 **off the gateway board**.

### 3.1 Create the configuration
1. Open the ESPHome Device Builder and create a new device named `dmi-gateway`.
2. Replace its contents with [`esphome/dmi-gateway-example.yaml`](../esphome/dmi-gateway-example.yaml).
3. Let ESPHome fetch the files from GitHub by replacing the `external_components` and `packages` blocks:
   ```yaml
   external_components:
     - source: github://StiBek/domestia-esphome-dmi-gateway@main
       components: [dmi]

   # pick one network: ethernet.yaml, wifi.yaml or ethernet-and-wifi.yaml
   packages:
     network: github://StiBek/domestia-esphome-dmi-gateway/esphome/network/ethernet.yaml@main
   ```

   | Network package | When |
   |---|---|
   | `ethernet.yaml` | Network cable in the RJ45 of the WT32. **Recommended.** |
   | `wifi.yaml` | No cable. You set up the WiFi network after flashing (see 3.3). |
   | `ethernet-and-wifi.yaml` | Ethernet as the main connection, WiFi as a fallback when the cable drops. |

4. Fill in the secrets (Device Builder: **Secrets** button, or the file `secrets.yaml`), using
   [`secrets.yaml.example`](../esphome/secrets.yaml.example) as a template:
   - `api_key`: the encryption key for Home Assistant (32 random bytes, base64). Use the key the Device Builder suggests for a new
     device, or generate one:
     ```bash
     python3 -c "import secrets,base64;print(base64.b64encode(secrets.token_bytes(32)).decode())"
     ```
   - `ota_password`: a password for updates over the network;
   - `ap_password`: WiFi only, the password of the setup hotspot (at least 8 characters).
5. Choose **Install → Manual download** and download the image for a first installation (*factory* format).

### 3.2 Flash with the USB-TTL adapter

| USB-TTL adapter | WT32-ETH01 |
|---|---|
| GND | GND |
| 5V | 5V (never 5 V on the 3V3 pin) |
| TXD | **RX0**, next to IO0 (often printed as RXD) |
| RXD | **TX0**, next to IO0 (often printed as TXD) |
| – | **IO0 to GND**, only while starting up for flashing |

Use the four pins at the antenna end of the row **with IO0**: TX0, RX0, IO0 and GND, in that order. The *other* row (the one with EN and 5V)
also has a TXD and an RXD pin. That is a different serial port: flashing does not work there.

1. Set the adapter to 3.3 V logic. Connect IO0 to GND, and only then plug the adapter into the computer.
2. Open [web.esphome.io](https://web.esphome.io) in Chrome or Edge, click **Connect**, choose the port, then **Install** with the
   downloaded image. The ESPHome command line works too: `esphome run dmi-gateway.yaml`.
3. Remove the IO0–GND link and restart the WT32 (unplug the adapter and plug it back in).

**No connection, or the adapter disappears from USB while flashing?** Usually the supply is too weak. Do not power the WT32 from the
3.3 V pin of the adapter: use 5 V on the 5V pin. If it still fails, flash without the helper program that esptool loads into the chip:
`esptool --no-stub --port <port> --baud 115200 write-flash 0x0 <image>.factory.bin`.

### 3.3 Set up WiFi (only with `wifi.yaml` or `ethernet-and-wifi.yaml`)
- If web.esphome.io offers **Configure Wi-Fi** after flashing (Improv), choose your network there.
- Otherwise, connect a phone or laptop to the hotspot **DMI-gateway** (password: `ap_password`; no password on a supplied board). A page opens; if not, browse to
  http://192.168.4.1. Choose your network and enter its password.

If you flashed the WT32 yourself, set up WiFi on the workbench: once installed, it sits behind the cover plate.

**Supplied board:** the hotspot appears after switching on and disappears once a WiFi network is set, or after 30 minutes. Too late? Switch the
power off and on. The hotspot does not come back by itself if your WiFi changes: see [Starting again from scratch](#53-supplied-board-key-reset-and-updates).

## 4. Wiring

![Wiring diagram of the DMI gateway](wiring.svg)

### 4.1 Overview
| Terminal | To | Notes |
|---|---|---|
| **J1** `N` `L` | 230 V~ through a circuit breaker | Qualified person only. On-board supply: Mean Well IRM-03-5 with a T1A fuse. |
| **J2** `DMC+` `DMC−` | DMI output of the controller (DMC) | The gateway sits **in series** in the DMI loop. |
| **J2** `BUS+` `BUS−` | The house bus to the wall buttons | These are the wires that used to go straight to the DMC. |
| **J3** `A` `B` `GNDB` | RS485 module bus (A, B, GND) | The gateway only listens, in parallel on the existing bus. |
| **RJ45** of the WT32 | Network | Not needed with WiFi. |

On the board the terminals are in this order, from left to right: J1 `N L`, J3 `GNDB B A` and J2 `DMC+ DMC− BUS+ BUS−`.

### 4.2 Step by step
1. **Plug the WT32 into the board.** The RJ45 goes at the top edge, the other end (with the antenna) at the bottom right. The pin row with TXD/RXD/IO0 goes into **J7**, the row with EN/5V into **J6**. Check this before you apply
   power: a module plugged in the wrong way round can be destroyed.
2. **Slide the board into the DIN-rail holder** and click it onto the rail. For WiFi: no wires or metal against the antenna end.
3. **Switch off the power to the panel.**
4. **Note the polarity of the DMI bus.** Look which house-bus wire is on the `+` of the DMC's DMI output. If the terminal is not
   marked, measure before disconnecting: there is about 8 V DC between the two wires (the bus switches between about 5 and 10 V).
   The wire that measures positive is the `+`.
5. **Connect J2 (in series):**
   - disconnect the house-bus wires from the DMC: the `+` wire to `BUS+`, the `−` wire to `BUS−`;
   - run two short wires from the DMC to the gateway: DMC DMI `+` to `DMC+`, DMI `−` to `DMC−`.
6. **Connect J3 (RS485, in parallel):** `A` to A, `B` to B and `GNDB` to GND of the module bus. This can be done at the DMC or at
   an output module. The gateway never transmits on RS485, so swapping A and B does no harm (see chapter 8). Solder jumper **JP1**
   (120 Ω termination) stays open.
7. **Network cable** into the RJ45 (not needed with WiFi).
8. **Connect J1 (230 V~):** by a qualified person.
9. Put the cover plate back and switch on. The status LED blinks until Home Assistant connects, then goes off.

> [!TIP]
> **Removing the gateway?** Put the two house-bus wires back directly on the DMI output of the DMC. The buttons then work as
> before.

## 5. Adding it to Home Assistant

### 5.1 Adding the gateway
1. Home Assistant usually finds the gateway by itself: under **Settings → Devices & services**, **DMI** (ESPHome) appears as a
   discovered device. Click **Configure**.
2. If not: **Add integration → ESPHome**, host `dmi-gateway.local` (or the IP address from your router), port `6053`. On a supplied board the
   name ends in a short code: use the IP address.
3. If Home Assistant asks for the **encryption key**: enter the value of `api_key` from step 3.1. A supplied board has no key yet: Home Assistant
   sets one itself (see 5.3).
4. Optionally choose an area. The device is called **DMI**, on a supplied board followed by the short code.

### 5.2 Entities
You get these entities (names as in the example configuration):

| Entity | What |
|---|---|
| **Button bus**, **Module bus RS485** | On = the gateway sees traffic on the DMI bus and on the RS485 bus. |
| **Slots per frame**, **Frame duration**, **Bus voltage low** | Diagnostics of the DMI bus. |
| **Last button** | The last press, e.g. `14 (Output 15) short 82 ms`. |
| **Learning mode**, **Clear learning table**, **Learning status**, **Learned outputs**, **Known buttons** | Learning (chapter 6). |
| **Transmit allowed** | Master switch for switching from HA. Off by default. |
| **Last transmission** | Result of the last transmitted press, e.g. `code 14: 5/5 frames seen, 27 mA`. |
| **Output 1 … Output 64** | One switch per output. Disabled by default; you enable only the learned ones. |

### 5.3 Supplied board: key, reset and updates
The firmware on a supplied board contains no keys or passwords.
- **Add it within 30 minutes after switching on.** Home Assistant then sets an encryption key that only your installation knows. Too late? Switch the
  power off and on and try again.
- **Starting again from scratch** (new Home Assistant, new owner, other WiFi network): switch the power off and on 5 times in a row, each time within
  10 seconds. This erases the key, the WiFi network and everything that was learned.
- **Updates have no password.** Anyone in your home network could install other firmware on the gateway. To close that, install your own
  configuration (step 3.1) over the network with `esphome run dmi-gateway.yaml --device <IP address>`. Home Assistant then asks for the new key.

## 6. Commissioning: check and learn

### 6.1 Check
Open the device **DMI** in Home Assistant and check:
- **Button bus** = on and **Module bus RS485** = on;
- **Slots per frame** stays at a fixed number (which number depends on the controller);
- **Frame duration** is about 80 ms;
- press a wall button: **Last button** shows its code, e.g. `14 (Output 15) short 82 ms`.

If something is off, see chapter 8.

### 6.2 Learn
**Learning mode** is on by default. Press **every wall button twice**: once on, once off. Meanwhile, watch **Learning status**:

| Learning status | Meaning |
|---|---|
| `code 14 (Output 15): 1 light(s) toggled (bit 2.3.1 …), press again to confirm` | First press seen. |
| `output 15 (code 14) learned: bit 2.3.1` | Learned and stored in the gateway. |
| `output 15 (code 14) = bit 2.3.1: confirmed (5 presses)` | Later presses confirm what was learned. |
| `code 60 (Output 61): switches several lights (group or all off), no output` | A group or all-off button. That is normal: it gets no output of its own. |
| `code 14 (Output 15): still uncertain (2 candidate lights), press again` | Several lights toggled at the same time. Press again. |
| `code 14 (Output 15): 2 presses, no light yet that went both on and off` | Press so that the light goes on once and off once. |
| `code 14 (Output 15): no light toggled (not counted)` | The press switched nothing, e.g. a timer that was already running. |
| `code 14 (Output 15): no light frames on RS485, nothing learned` | The gateway does not see the RS485 bus: check J3. |

Learning also continues during everyday use. **Learned outputs** shows the list, e.g. `1-20, 24`, and **Known buttons** the
codes the gateway has already seen from a wall button, e.g. `0-19, 60`.

Each output N belongs to button code N − 1; that is how the controller numbers the buttons. Button with code 14 → **Output 15**.

### 6.3 Make outputs visible and give them a name
1. **Settings → Devices & services → ESPHome → DMI**. Under the entities, open the list of hidden entities
   ("+ … entities not shown").
2. Enable the outputs listed in **Learned outputs**. Home Assistant reloads the device after about 30 s.
3. Give each output a name, e.g. *Output 15* → *Reading lamp*.

If you prefer the configuration file, you can set the names there (and lower `output_count` for fewer empty entities):
```yaml
dmi:
  output_count: 24
  outputs:
    - {output: 15, name: Reading lamp}
  buttons:                      # a button in HA for a code without its own output, e.g. "all off"
    - {code: 60, name: All off}
```

### 6.4 Finish
- Switching **Learning mode** off freezes the learned table. Leaving it on is fine too.
- **Clear learning table** starts over completely.
- Switch on **Transmit allowed** to switch lights from Home Assistant. Test with one output: the light must toggle and
  **Last transmission** shows `5/5 frames seen`.

Transmitting is limited: the gateway only transmits codes it has already seen from a real wall button, and at most one press
every 2 seconds. An output that has not been learned yet does not switch.

## 7. Using it in automations

Every press fires the event `esphome.dmi_button` with:
- `code`: the button number (0, 1, 2 …);
- `press`: `short` or `long`. Long = held for at least 2 seconds; that event arrives while the button is still held;
- `duration_ms`: the duration in milliseconds.

Find the codes of your buttons with **Last button**, or in **Developer tools → Events** by listening to `esphome.dmi_button`.

**Example: a long press on button 17 activates the scene "Movie".**
```yaml
triggers:
  - trigger: event
    event_type: esphome.dmi_button
    event_data:
      code: 17
      press: long
actions:
  - action: scene.turn_on
    target:
      entity_id: scene.movie
```

**Pressing a button from an automation** (e.g. code 60, all off):
```yaml
actions:
  - action: esphome.dmi_gateway_press
    data:
      code: 60
      duration_ms: 0      # 0 = short press
```
If your device has a different name than `dmi-gateway`, the action name changes with it: `esphome.<name>_press`.

> [!NOTE]
> A long press on a button that switches a light also switches that light: the controller already reacts when the button is
> pressed.

## 8. Troubleshooting

| Problem | Cause and fix |
|---|---|
| Wall buttons no longer work | The DMI loop is open. Check J2 (`DMC+`/`DMC−` to the DMC, `BUS+`/`BUS−` to the house bus, screws tight). If in doubt, put the house-bus wires back on the DMC. |
| **Button bus** stays off | No DMI traffic seen: check J2 and the polarity. |
| **Module bus RS485** stays off | Swap `A` and `B` on J3. Also check that `GNDB` is connected to GND of the module bus. |
| **Slots per frame** jumps or stays at 0 | Bad contact on J2, or the polarity is reversed. |
| Light state in HA is wrong | The output has not been learned yet: press the wall button twice and watch **Learning status**. |
| Switch in HA does nothing | **Transmit allowed** is off, the output has not been learned, or the button was never pressed by hand. |
| **Last transmission**: `(too few!)` or `failed` | The bus was busy or the current source is not working properly. Try again. If it persists, check J2. |
| Status LED keeps blinking | No connection to the network or to Home Assistant. Check the cable or the WiFi setup, and the encryption key in HA. |
| Supplied board: Home Assistant does not find it or cannot connect | More than 30 minutes since switching on: switch the power off and on. Was it linked to another Home Assistant before? Start again from scratch (5.3). |
| Weak WiFi | The distribution board is made of metal. Use Ethernet, or keep the antenna end clear of wires. |

**Updates** go over the network: Device Builder → **Install → Wirelessly** (supplied board: see 5.3). The learned table is kept.

## 9. Limitations
- **On/off outputs** only. Dimmers and shutters are not learned.
- Tested on one installation with a DMC-012-002. Other controllers probably use the same protocol, but this has not been
  tested.
- **WiFi has not yet been tested on a real bus.** Ethernet has.
- Up to 128 button codes and 64 outputs. Codes from 64 up still fire the event, but get no switch.
- The bus cannot tell apart presses shorter than about 80 ms.
