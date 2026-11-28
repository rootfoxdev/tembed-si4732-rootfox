<p align="center">
  <img src="docs/rootfox-banner.jpg" alt="Rootfox kitsune logo" width="560">
</p>

<h1 align="center">tembed-si4732-rootfox</h1>
<p align="center"><b>Custom open-source firmware for the LilyGO T-Embed SI4732</b><br>
<i>Tested, not trusted.</i></p>

---

A from-scratch firmware for the [LilyGO T-Embed SI4732](https://wiki.lilygo.cc/products/t-embed-series/t-embed-si4732/)
(ESP32-S3 + Si4732 radio receiver, 1.9" screen, rotary knob). It turns the stock radio into a small
RF and wireless recon handheld with a knob-driven menu.

## Features

| App | What it does |
|---|---|
| **FM Radio** | Tune 87.5-108 MHz, double-press to seek, TUNE/VOL modes, RDS station names, RSSI/SNR meter, remembers last station and volume |
| **WiFi Scan** | 2.4 GHz networks with signal, channel and colour-coded security. Detail view (BSSID, channel, full security), **channel congestion chart** with best-channel pick, **evil-twin check** (same SSID from several APs / different security) |
| **BLE Scan** | Vendor and device-type identification from raw advertising data, **tracker detector** (Apple Find My, Samsung SmartTag, Tile), rough distance estimate, and **hunt mode**: a live signal meter that says CLOSER/FURTHER as you move |
| **Net Radio** | Internet radio (MP3/AAC). WiFi and stations are set up **from your phone by scanning a QR code**, so no passwords are ever stored in the code |
| **About** | Project info plus an on-device QR code linking back here |
| **Power off** | The board has no power switch: this cuts power to the screen, radio and amps and puts the ESP32 into deep sleep. **Press the knob to wake** |

Also: boot splash with the Rootfox logo, icon menu, settings saved in flash.

## Hardware

- LilyGO T-Embed SI4732 (ESP32-S3, 16 MB flash, 8 MB PSRAM)
- Antenna fitted to the SMA socket for FM

### Pin map (as used by this firmware)

| Function | GPIO |
|---|---|
| Peripheral power enable | 46 (must be HIGH) |
| LCD backlight | 15 |
| LCD SPI: DC / CS / SCK / MOSI / RST | 13 / 10 / 12 / 11 / 9 |
| Encoder A / B / button | 2 / 1 / 0 |
| I2C SDA / SCL | 18 / 8 |
| Si4732 reset | 16 (I2C address 0x63) |
| Radio amp shutdown (mute) | 17 |
| I2S to main-board amp: BCLK / LRC / DOUT | 7 / 5 / 6 |

Other things found on the I2C bus: `0x40` = ES7210 microphone ADC.

**Power:** there is no hardware power switch. *Power off* in the menu uses deep sleep, which still draws a
small current, so charge it or disconnect the battery for long-term storage.

### Known hardware limitation: two amps, two speaker outputs

From the LilyGO schematics, this board has **two separate audio paths**:

- **Radio add-on board:** a VA2101 amp fed *only* by the Si4732, so FM plays through the speaker connected there.
- **Main board:** a MAX98357A I2S amp fed by the ESP32, used for Net Radio, with its own 2-pin speaker connector.

On my unit the built-in speaker is wired to the radio amp, so **Net Radio decodes and runs but is silent
until a second speaker (4-8 Ohm) is connected to the main board's speaker connector**. Never wire both amp
outputs to one speaker: they are bridged class-D outputs and will fight each other.

## Building

Arduino IDE 2.x with:

| Component | Version tested |
|---|---|
| esp32 by Espressif Systems (board package) | 3.3.12 |
| GFX Library for Arduino (moononournation) | 1.6.9 |
| PU2CLR SI4735 (Ricardo Lima Caratti) | 2.1.8 |
| ESP32-audioI2S (schreibfaul1) | 4.0.1 |

**Tools menu:** Board `ESP32S3 Dev Module` · USB CDC On Boot `Enabled` · CPU `240MHz` · Flash Size `16MB` ·
PSRAM `OPI PSRAM` · Partition Scheme `16M Flash (3MB APP/9.9MB FATFS)`

Open `rootfox-firmware/rootfox-firmware.ino` (keep `logo.h`, `rfqr.h` and `rfqr.c` in the same folder) and upload.

## Controls

| Where | Turn | Press | Hold |
|---|---|---|---|
| Menu | Move | Open | - |
| FM Radio | Tune / volume | Switch TUNE/VOL (double-press = seek) | Menu |
| Lists (WiFi, BLE, stations) | Scroll | Open | Back |
| BLE device | - | Start hunt mode | Back |
| Net Radio playing | Volume | Pause / resume | Back to stations |
| Power off screen | - | Power off | Cancel |

## Net Radio setup (no secrets in code)

1. Open **Net Radio**. On first run the device starts a temporary WPA2 hotspot with a **random password** and shows a QR code.
2. Scan it with your phone to join, then open the setup page (it may pop up by itself, or browse to `192.168.4.1`).
3. Enter your WiFi and edit the station list (`Name|http://stream-url`, one per line). Save.
4. The device joins your WiFi. **Edit stations (QR)** opens the same page on your home network later.

Security notes:
- The setup hotspot uses a fresh random password from the ESP32's hardware RNG and shuts down after setup.
- The web page never shows the saved WiFi password, HTML-escapes everything it displays (no XSS), and validates input lengths.
- WiFi details are stored **unencrypted in flash**, so anyone with physical access and a USB cable could read them. Use **Forget WiFi** before lending the device.
- Android Chrome may block the page with `ERR_LOCAL_NETWORK_PERMISSION_MISSING`: allow Chrome's **Nearby devices** permission.
- Captive-portal auto-popup won't trigger if the phone uses Private DNS (DNS-over-TLS). Browse to `192.168.4.1` manually.

## A note on the BLE tracker detector

It's a **defensive** tool for finding unwanted trackers. It flags *possible* trackers from their advertising
signatures; it can't prove what a device is, and trackers rotate their MAC addresses (roughly every 15 min).

## Credits

- [PU2CLR SI4735 Arduino Library](https://github.com/pu2clr/SI4735): Si4732 control
- [Arduino_GFX](https://github.com/moononournation/Arduino_GFX): display driver
- [ESP32-audioI2S](https://github.com/schreibfaul1/ESP32-audioI2S): internet radio decoding
- [QR Code generator by Project Nayuki](https://github.com/nayuki/QR-Code-generator) (MIT): on-device QR codes
- [LilyGO T-Embed](https://github.com/Xinyuan-LilyGO/T-Embed): schematics and pin references

## Licence

[MIT](LICENSE). Use it, fork it, break it, fix it. Keep the credit.

## Contact

**Rootfox** · [rootfox.dev](https://rootfox.dev) · Instagram [@iamlovepreetsandhu2](https://instagram.com/iamlovepreetsandhu2) · lovepreet@rootfox.dev
