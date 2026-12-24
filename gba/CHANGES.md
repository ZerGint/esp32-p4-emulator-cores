# Changes

Changes made to the code of this directory after it was taken from its origin (see `LICENSING.md`), newest first.
The dates are those of the changes in the development repository.

- 2026-12-24: a frame is written back from the cache in 32 KB pieces: interrupts stay off for a shorter time, which removes one cause of a single blue frame on the screen
- 2026-12-24: gamepad: a connect attempt ends when the controller drops the link before the connection is reported; before, the automatic reconnect stayed blocked until a restart
- 2026-12-24: sound on Bluetooth headphones of the optional ESP32 Bluetooth module, when the assistant left them connected (common/game_bt_audio.h)
- 2026-12-19: sound on the external I2S amplifiers when they are selected in the service menu (common/game_ext_amp.h)
- 2026-11-29: the partition table of the board is kept inside this directory (`partitions.csv`)
- 2026-11-29: gamepad reconnection: a failed automatic reconnect is retried, a stale bond is replaced, and the user is asked to switch on pairing mode when that fails
- 2026-11-20: SNES, MD, GBA, GBC: cached touch controls, RESTART GAME by core reset, YES/NO before load state and restart
- 2026-11-14: Apps gallery, calculator PAPP, PAPP touch service, stick volume reaches the codec
- 2026-11-14: Stick control: one step per flick, ignore unconnected/zero pad, live status bar in menu
- 2026-11-14: Right stick controls volume (up/down) and brightness (left/right, min 5%)
- 2026-11-14: Xbox BLE: accept the 15-byte input report of the older Xbox One S / Nano family
- 2026-11-14: Touch controls as outlines only; A/B(/C) in a column at the right edge
- 2026-11-14: Touch controls: D-pad 2x, face buttons 1.5x, theme colours for controls and in-game menus
- 2026-11-10: GBA: ESP-Hosted transport buffers in PSRAM
- 2026-11-08: GBA: keep the console quiet during play
- 2026-11-08: GBA: keep IWRAM in internal RAM
- 2026-11-08: GBA: cut cache pressure, keep 16 MiB ROMs resident, fix display tearing
- 2026-11-08: Add sharp pixel scaling option to the GBA in-game menu
- 2026-11-07: Add direct emulator return routing and release binaries
- 2026-11-03: Add GBA BLE standby controller failover
- 2026-11-03: Archive DivArm compatibility firmware builds
- 2026-11-03: Add DivArm zero divisor compatibility
- 2026-11-02: Return to last game library after emulator exit
- 2026-11-02: Reconnect GBA Xbox controller using NimBLE bonds
- 2026-11-01: GBA: finalize RV32 JIT release with permanent SMC bitmap
- 2026-11-01: feat(gba): integrate optimized RV32 JIT and SMC bitmap
- 2026-11-01: gba: preserve tested RV32 SMC dirty bitmap recovery
- 2026-11-01: gba: checkpoint RV32 JIT SMC diagnostics before bitmap experiment
- 2026-10-31: Add GBA JIT diagnostics and SDIO defaults
- 2026-10-31: Use Game OS menu and adaptive frameskip in GBA OTA
- 2026-10-31: Add adaptive GBA frame skip profiling
- 2026-10-31: Show SNES-style touch controls in GBA OTA
- 2026-10-31: Add GBA OTA firmware source
