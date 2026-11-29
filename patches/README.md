# Change to ESP-IDF v6.0.2: a callback after a display frame buffer switch

`idf-6.0.2-fb-switch.patch` (base commit `7101770dc6db2667b3c477cc31365dd1acd6db4e`) adds
`on_fb_switch_done(panel, fb_index, user_ctx)` to the MIPI-DSI DPI panel driver:

- `components/esp_lcd/dsi/esp_lcd_panel_dpi.c` calls it from the DMA completion interrupt, after the previous frame has been
  sent and the new frame buffer is installed;
- `components/esp_lcd/dsi/include/esp_lcd_mipi_dsi.h` declares the callback.

The applications use it to know when a frame buffer is free again. Apply it before building:

    git -C <ESP-IDF> apply <this repository>/patches/idf-6.0.2-fb-switch.patch
