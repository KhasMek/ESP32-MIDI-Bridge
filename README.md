# ESP32 MIDI Bridge

## Vibe Coding Notice

Claude was used throughout this project to assist in, and expedite development. In this case I wrote most of the code, but used it in several situations to help me troubleshoot and fix issues, such as some odd MPE forwarding issues I was experiencing. If you have moral obligations to AI being used as a development tool, you may want to skip this project.

---

## What is?

This project is a pair of Arduino sketches for ESP32-S3 boards that work as a wireless Bluetooth Low Energy (BLE) bridge between different MIDI devices. The Host sketch will set the ESP32-S3 in MIDI Host mode, while the client sketch will set the ESP32-S3 in MIDI Client mode.

My primary reason for (finally) creating this project was when Make Noise added MIDI/MPE support to their MultiWave oscillator using a 2HP breakout module. Unfortunately, my N.U.S.S. skiff doesn't have 2HP to spare. Using the Host sketch, I can now wirelessly control MultiWave using my OXI ONE, or any device connected to my CME USB Host device (with a WIDI Core module installed). Through this exercise, I decided to make a client version as well so I can just attach them to any USB MIDI enabled device and be cable free (well....less cables). This does introduce a very, very minimal amount of latency, but no more than any BLE MIDI device.

---

## Hardware used

- [Espressif ESP32-S3 DevKItC-1 development board](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.1.html) (for the initial development phase)
- [Adafruit QT Py ESP32-S3](https://www.adafruit.com/product/5426) for the final build (because it so smol)

However, any ESP32-S3 board _should_ work.

It should also be noted for anyone wanting to use this for their Make Noise MultiWave specifically - I am still using the breakout board (with the panel removed) because it contains several capacitors/resistors that Make Noise claims are required, and they will not support/warranty the module if it is not used. So I would recommend using this as well. Additionally, the USBC port on the MultiWave **does not** provide power, so you will need to wire up your ESP32-S3's power leads up to something - I have wired it directly to my skiffs power rail so it power cycles with the rest of the skiff. However, pull a vape battery and use that if you want a battery powered solution or something.

## Flashing

### Client

| Setting | Value |
|---|---|
| Board | Set to the board you're using |
| CPU Frequency | 240MHz |
| USB CDC On Boot | Enabled |
| USB Mode | USB-OTG (TinyUSB) |
| USB DFU On Boot | Disabled |
| USB Firmware MSC On Boot | Disabled |
| Upload Mode | UART0/Hardware CDC |
| Upload Speed | 921600 |
| Partition Scheme | Default 4MB with spiffs |
| Core Debug Level | None |

**Flashing:** Upload via UART port. Serial Monitor also available on UART port.

### Host

| Setting | Value |
|---|---|
| Board | Set to the board you're using |
| CPU Frequency | 240MHz |
| USB CDC On Boot | Disabled |
| USB Mode | Hardware CDC and JTAG |
| USB DFU On Boot | Disabled |
| USB Firmware MSC On Boot | Disabled |
| Upload Mode | UART0/Hardware CDC |
| Upload Speed | 921600 |
| Partition Scheme | Default 4MB with spiffs |
| Core Debug Level | None |

**Flashing on DevKit:** Upload via UART port as normal.
**Flashing on QT Py:** Hold BOOT, press and release RESET, release BOOT, then upload. The native USB port is occupied by the host connection to the target device and cannot be used for flashing.
