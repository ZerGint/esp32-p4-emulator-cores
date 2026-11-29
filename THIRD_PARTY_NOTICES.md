# Third-party software linked into the binaries

The cores and their licences are listed in `LICENSING.md`. The binaries also contain:

## ESP-IDF v6.0.2

Copyright (c) Espressif Systems (Shanghai) CO LTD and contributors. Apache License 2.0 (`LICENSES/Apache-2.0.txt`),
https://github.com/espressif/esp-idf . It includes, among others: FreeRTOS kernel (MIT, Amazon.com, Inc.), lwIP (BSD),
Mbed TLS (Apache-2.0), Apache NimBLE (Apache-2.0), FatFs (ChaN, 1-clause BSD style), picolibc (BSD and others), each under the
licence in its own source directory. This repository changes two files of its DSI display driver, see `patches/`.

## Components downloaded by the component manager

Their licence files are part of each downloaded component (`<application>/managed_components/` after the first build);
the Espressif components are published under Apache-2.0.

| Component and version | Used by |
|---|---|
| espressif/cmake_utilities 0.5.3 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/eppp_link 1.1.6 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_codec_dev 1.6.2 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_hosted 2.13.0 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_lcd_st7701 2.0.3 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_lcd_touch 1.2.1 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_lcd_touch_gt911 1.2.1 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_serial_slave_link 1.1.2 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/esp_wifi_remote 1.6.5 | gba, gbc, md-noncommercial, snes-noncommercial |
| espressif/wifi_remote_over_eppp 0.3.3 | gba, gbc, md-noncommercial, snes-noncommercial |

## Fonts

Noto Sans, Copyright 2022 The Noto Project Authors, SIL Open Font License 1.1 (`LICENSES/OFL-1.1.txt`), rasterised into
the `*_ui_font_data.h` headers. The 7x13 menu font of the GBA application is the X11 "misc-fixed" font (public domain).
