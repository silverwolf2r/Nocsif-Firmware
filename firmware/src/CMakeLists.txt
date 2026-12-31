idf_component_register(SRCS "main.c" "i2c_scan.c" "xl9555.c" "power.c" "display.c" "touch.c" "ui.c" "sdcard.c"
                            # UI languages: the lookup (i18n.c) + the generated packs (i18n_data.c, built from
                            # firmware/i18n/*.po by the pre-build hook in platformio.ini). See docs/I18N.md.
                            "i18n.c" "i18n_data.c"
                            # SD bounce-crash fix — static pool that serves spi_master's per-transfer DMA
                            # bounce buffers for the SD transaction in flight, via the --wrap linker flags
                            # in platformio.ini (docs/LESSONS.md 2026-09-23; RAM-BUDGET conflict #6).
                            "sd_bounce.c"
                            # §4.8a companion mirror — PSRAM-first wrappers for the prebuilt esp_new_jpeg
                            # encoder's internal-first allocators (--wrap flags in platformio.ini), so a
                            # live mirror cannot starve the WiFi driver's internal buffer pool.
                            "jpeg_mem.c"
                            # Internal-RAM diagnostics — failed-allocation ring (size / caps / task /
                            # backtrace, PSRAM) + heap walk + the live malloc internal-first threshold.
                            "memdiag.c"
                            # RAM-BUDGET row 4a — flash-safe shim: NVS / partition / otadata ops from a
                            # PSRAM-stacked task run on one shared internal (RTC-fast) stack, so taskLVGL
                            # and the weather worker can live on PSRAM stacks (flash_safe.h).
                            "flash_safe.c"
                            # Travel Router mode — one boot flag; Wi-Fi gets the radio memory, other features pause.
                            "trmode.c"
                            # Travel Router traffic — per-device usage + calls-first priority (WMM marking, no caps).
                            "qos.c"
                            # RAM remediation Phase A1 — NocSif QSPI panel IO: DMAs the LVGL PSRAM draw
                            # buffers straight to the panel (SPI_TRANS_DMA_USE_PSRAM), retiring the
                            # ~29.5 KB internal flush stage (docs/RAM-BUDGET.md remake #15).
                            "display_io.c"
                            # WiFi power policy: activity leases over the resident driver
                            # (stop/start + modem-sleep, never a full deinit).
                            "governor.c"
                            # Sun / moon almanac (pure math) for the watch-peek countdowns.
                            "almanac.c"
                            # Build-time guard: #error if a load-bearing coexistence sdkconfig
                            # key silently reverts.
                            "coex_guard.c"
                            # Shared read-only radio-state accessor used by the CC tiles,
                            # Connectivity hub, and status labels.
                            "radio_state.c"
                            # Reliability hardening: task-WDT panic + core-dump crash record +
                            # boot-loop safe mode + UI-liveness watchdog, plus a persistent
                            # rolling log to the 'logs' flash partition with ESP_LOG tee.
                            "reliability.c"
                            "logbook.c"
                            "usb_gadget.c" "nocsif_usb_desc.c" "hid_kbd.c" "ducky.c"
                            # Bootable OS — serve an OS image file (.iso/.img) on the shared card to a
                            # PC as a read-only bootable USB disk (vendored esp_tinyusb callback medium).
                            "bootos.c"
                            # M-OTA — A/B over-the-air update worker (esp_ota_* to the inactive slot,
                            # source = firmware.bin on microSD). Rollback-confirm wired to the main
                            # heartbeat's healthy dwell. Reads /sd via the same claim_sd path as ducky.
                            "ota.c"
                            # Shared /sd file-service rules (jail / claim / short locks /
                            # provision / format) used by both the companion browser and the
                            # desktop bridge.
                            "sdfs.c"
                            # WiFi "Networks folder" — per-SSID key=value profiles under
                            # /sd/nocsif/Networks (clone AP / save probe / import from a host; merge by
                            # SSID; pair with a captive-portal page). Small text files via sdfs claim+lock.
                            "netstore.c"
                            # Per-device Bluetooth names + notes: one small text file per address under
                            # /sd/nocsif/ble/labels (same claim+lock as netstore.c).
                            "ble_labels.c"
                            # #4 — WEP (RC4) key recovery: portable Klein/PTW + FMS statistics core.
                            # Pure computation (no platform deps); fed IV+keystream samples by the WiFi
                            # capture/replay path, runs the recovery pass on a PSRAM-stack worker.
                            "wep_recover.c"
                            # §4.15 — desktop bridge: JSON-lines seam on the USB-Serial/JTAG console for
                            # the computer-side tool (tools/nocsif_bridge): version, health, files, control.
                            "bridge.c"
                            # NFC (ST25R3916 / RFAL) worker + UI glue. C++ (drives the 'rfal'
                            # component's classes); its public API is extern "C".
                            "nfc.cpp"
                            # UL — MIFARE Ultralight / NTAG21x parallel path: GET_VERSION/SAK family
                            # detection, full page dump, PWD_AUTH (0x1B) password recovery (dictionary +
                            # bounded brute, captures the PACK) and the EEPROM tear-off (write-interrupt).
                            # Hardware-agnostic (ops vtable); nfc.cpp supplies the transceive + tear.
                            "nfc_ul.c"
                            # WR5/6/7/8/19 — NDEF record composition (URI / Text / Wi-Fi / Bluetooth
                            # OOB / vCard / email / phone / geo). Pure byte assembly, no platform
                            # deps; the compose UI builds, nfc.cpp wraps + writes + verifies.
                            "ndef.c"
                            # NFC TL2 / mfkey32 P3 — on-watch MIFARE Classic sector-key recovery
                            # (compact crapto1). Pure computation, PSRAM scratch; nfc.cpp drives it.
                            "mfkey32.c"
                            # Fudan FM11RF08S / FM11RF08 backdoor-auth dump + static-nested real-key
                            # recovery. Pure C orchestration; reuses nocsif_nested_solve (mfkey32.c);
                            # RF driven through extern "C" shims in nfc.cpp. No new CRYPTO1 math.
                            "nfc_fm11rf08s.c"
                            # TL16 — darkside card-only key recovery: crapto1 lfsr_common_prefix
                            # solver for the NACK-parity oracle (Courtois dark-side-of-PRNG).
                            # Pure computation, PSRAM scratch; nfc.cpp drives the RF collection.
                            "nfc_darkside.c"
                            # NFC TL5 — hardnested nonce COLLECTION + Proxmark3 nonce-file serialization
                            # (hardened cards; the ciphertext-only recovery runs OFF-watch on a PC/pm3).
                            # Pure data/format, no CRYPTO1 math; nfc.cpp drives the RF capture into it.
                            "nfc_hardnested_collect.c"
                            # PC1/PC2/PC7 — iCLASS / PicoPass crypto (iClass CRC + hash0 key
                            # diversification + reader MAC + self-contained single-DES). Pure C,
                            # extern "C" API consumed by nfc.cpp.
                            "iclass_crypto.c"
                            # SV16 — durable saved-tag store: compact NVS index + per-tag
                            # /sd/nfc/<id>.bin raw dump + portable .nfc export/import. NVS via the
                            # flash-safe shim, SD via sdfs claim+lock (callable from the LVGL task).
                            "nfc_store.c"
                            # TL6 — MIFARE Classic key-dictionary manager: built-in standard/extended
                            # sets in flash + an operator custom list persisted to NVS (small blob) +
                            # an /sd/nfc/keys/custom.dic mirror. nfc.cpp's dictionary attack + nested /
                            # autopwn anchor search query the active set (classic_find_key).
                            "keydict.c"
                            # T4 — Saflok / dormakaba MIFARE Classic 1K supported-card decoder: UID->key
                            # KDF + record decrypt/unshuffle + field parse. Pure computation (no RF/flash);
                            # nfc.cpp derives the sector-0 key, reads the record, and drives this decode.
                            "saflok.c"
                            # #5 — supported-cards framework: pure detector chain that names the card
                            # SYSTEM (hotel / access / MAD / payment) for the read-result headline.
                            # Leaf module (no RF/flash); add new per-system parsers here + to the chain.
                            "nfc_cards.c"
                            # J2-J5 — NFC fusion features: tap-to-type credential (J2) + tap-to-fire
                            # macro deck (J3) over HID, out-of-band Wi-Fi/BT handover decode (J4), and a
                            # bounded geo+time access-audit log (J5). Bind table via nfc_store's NVS kv;
                            # audit SD I/O under the sdfs claim+lock. Reuses ndef.c / ducky.c / wifi.c.
                            "nfc_fusion.c"
                            # M5-P1 — WiFi (on-SoC 2.4 GHz, STA) worker + UI glue. esp_wifi on a
                            # worker task; lazy safe-mode-gated bring-up; NVS-persisted creds.
                            "wifi.c"
                            # WiFi sector #6 — on-LAN network tooling (ping sweep / connect-scan /
                            # targeted ping / nmap+masscan presets) over lwIP sockets on the STA link.
                            "nettools.c"
                            # NocSif network gateway — travel-router subsystem (share STA uplink to a
                            # SoftAP via lwIP NAPT + SD-backed DNS blocklist + WireGuard tunnel + sign-in
                            # splash + DNS-transport fallback). Rides wifi.c's STA driver (APSTA); owns
                            # the SoftAP while sharing. See gateway.h + docs/design/network-gateway.md.
                            "gateway.c"
                            # Wi-Fi sign-in pages (captive portals), both modes: the engine (signin.c) and
                            # its pure-C page parser (portal_form.c, host-tested in tools/portal_testbed).
                            "signin.c" "portal_form.c"
                            # Travel Router "Portal to phone": the venue's page relayed to a phone, HTTPS included.
                            "relay.c"
                            # M7-P1 — BLE (on-SoC 2.4 GHz, NimBLE observer) worker + UI glue. NimBLE
                            # host on its own task; lazy safe-mode-gated bring-up; device scan.
                            "ble.c"
                            # LoRa (SX1262) worker via RadioLib (components/RadioLib) through a
                            # custom ESP32-S3 HAL (nocsif_esp_hal.h) on the shared SPI3 bus. C++.
                            # Lazy safe-mode-gated bring-up; boot self-test = radio bring-up + TX test.
                            "lora.cpp"
                            # Meshtastic: its packets, channels and message list (no radio; tools/meshtastic_test)
                            "meshtastic.c"
                            # M8 — GNSS (u-blox MIA-M10Q / LS550G) worker. Dedicated UART; lazy
                            # safe-mode-gated bring-up. Proof-of-life = BLDO1 + baud/pin sweep for
                            # NMEA/UBX framing (this unit's GPS was reported dead — instrumented recheck).
                            "gnss.c"
                            # BHI260AP inertial sensor hub worker (accelerometer bring-up).
                            # Drives the vendored Bosch BHY2 API (firmware/components/bhy2) over
                            # I2C; lazy safe-mode-gated bring-up on a worker task.
                            "imu.c"
                            # Audio output (MAX98357A I2S speaker on BLDO2). Worker task owns
                            # the I2S TX channel + amp rail; synthesizes tones / named cues.
                            "audio.c"
                            # M11-A2 — haptic (DRV2605L ERM motor on I2C 0x5A, enable XL9555 IO6).
                            # Lazy register init on first play; NVS "haptic_en" master switch.
                            # The on-wrist touch-feedback sibling of audio.c's speaker cues.
                            "haptic.c"
                            # M11-E1·2 — PDM microphone (I2S_NUM_0 PDM RX, GPIO17/18). Worker task
                            # reads PCM + publishes a cached level for the Microphone meter screen.
                            "mic.c"
                            # Weather: HTTP client that fetches Open-Meteo (HTTPS) for a
                            # GNSS-captured home location and publishes a cached record for the
                            # Weather screen and the watchface peek chip.
                            "weather.c"
                            # grab-bag batch — WiFi "Download to SD": a URL -> /sd/storage downloader
                            # worker (esp_http_client + CA bundle). Mirrors ota.c's web worker.
                            "webdl.c"
                            # M11 power — CPU dynamic frequency scaling (esp_pm); gated by "dfs_en".
                            "pm.c"
                            # Routes LVGL's heap to PSRAM (CONFIG_LV_USE_CUSTOM_MALLOC) to free
                            # internal RAM so the IMU coexists with the BLE controller / WiFi.
                            "lv_mem_psram.c"
                            # Physical-button input service (PWR/AXP2101 PWRKEY + FN/GPIO0).
                            "buttons.c"
                            # PCF85063A real-time clock (header clock + Time readout).
                            "rtc.c"
                            # Persistent settings store (NVS) + button-action bindings.
                            "settings.c"
                            "ui_theme.c"
                            # Orrery/star background (bottom layer) + corner masks.
                            "ui_background.c"
                            # Menu-first navigation shell (screen stack + widgets).
                            "ui_nav.c"
                            # UI apps framework — per-screen state in PSRAM only while the screen is open
                            # (ui_app.h); migrated screens live one app per file under apps/ (docs/UI-APPS-PLAN.md)
                            "ui_app.c"
                            "apps/omit.c" "apps/tuner.c" "apps/hunt.c" "apps/hunt_lte.c" "apps/lora_survey.c" "apps/cellmon.c"
                            "apps/sigalert.c" "apps/mesh.c"
                            # LTE Mode — the boot mode (its receiver: components/nomodem), the way into it, and its tools
                            "ltemode.c" "ltewatch.c" "apps/ltescan.c" "apps/lte.c" "apps/lte_watch.c"
                            # UI-shell P1/P3.2 — embedded LVGL fonts (generated 4bpp, see fonts/README.md)
                            "fonts/nocsif_serif_30.c" "fonts/nocsif_serif_21.c"
                            "fonts/nocsif_serif_23.c" "fonts/nocsif_serif_26.c"
                            # Larger type-scale steps: full-charset serif 28 / 30 + mono 20 / 22.
                            "fonts/nocsif_serif_28.c" "fonts/nocsif_serif_30f.c"
                            "fonts/nocsif_mono_20.c" "fonts/nocsif_mono_22.c"
                            "fonts/nocsif_serif_13i.c" "fonts/nocsif_serif_16i.c"
                            "fonts/nocsif_serif_20i.c"
                            "fonts/nocsif_mono_11.c" "fonts/nocsif_mono_12.c" "fonts/nocsif_mono_13.c"
                            "fonts/nocsif_mono_14.c" "fonts/nocsif_mono_15.c" "fonts/nocsif_mono_16.c"
                            "fonts/nocsif_mono_18.c"
                            # Watchface hero: big numeric time (num_64) + larger italic date;
                            # peek variant: smaller numeric time (num_48) + bigger peek date (serif_20i).
                            "fonts/nocsif_num_64.c" "fonts/nocsif_num_48.c"
                            # Generated A8 image assets (see img/README.md).
                            "img/nocsif_img_star.c"
                            # P8 v2.6 — engraved celestial planet icons (A8, resvg-traced; Home ring)
                            "img/nocsif_cel_sun_flame.c" "img/nocsif_cel_sun_ray.c"
                            "img/nocsif_cel_moon_full.c" "img/nocsif_cel_moon_crescent.c" "img/nocsif_cel_moon_stars.c"
                            "img/nocsif_cel_star_spark.c" "img/nocsif_cel_star_burst.c"
                            # Menu icon font (generated 4bpp, see icons/README.md), plus a large
                            # celestial-motif cut for the Home-hub circles and a lighter 48px cut
                            # for the Control-Center toggles.
                            "icons/nocsif_icons.c" "icons/nocsif_icons_lg.c" "icons/nocsif_icons_cc.c" "icons/nocsif_icons_xl.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_driver_i2c esp_driver_spi esp_driver_gpio esp_lcd
                                     # W5-E1 — hardware-timer alarm ISR for the card-emulation listen-path
                                     # interrupt-dispatch-jitter measurement (nfc.cpp nfc_timing_probe)
                                     esp_driver_gptimer
                                     # M8 — GNSS receiver on a dedicated UART (gnss.c)
                                     esp_driver_uart
                                     # LoRa SX1262 via vendored RadioLib (components/RadioLib),
                                     # driven by lora.cpp through the custom S3 HAL (nocsif_esp_hal.h).
                                     RadioLib
                                     # I2S standard-mode TX for the MAX98357A speaker (audio.c).
                                     esp_driver_i2s
                                     fatfs sdmmc esp_driver_sdspi esp_tinyusb wear_levelling
                                     # USB-Serial/JTAG console driver (bridge.c reads host lines).
                                     esp_driver_usb_serial_jtag
                                     nvs_flash mbedtls esp_hw_support
                                     # esp_task_wdt + esp_reset_reason live in esp_system;
                                     # esp_core_dump_* live in espcoredump; the persistent
                                     # logbook's raw ring uses esp_partition.
                                     esp_system espcoredump esp_partition
                                     # esp_ota_* (A/B slot write + rollback) live in app_update.
                                     app_update
                                     # The vendored RFAL / ST25R3916 driver (C++ component in
                                     # firmware/components/rfal); nfc.cpp calls it.
                                     rfal
                                     # The vendored Bosch BHY2 sensor-hub API (C component in
                                     # firmware/components/bhy2); imu.c calls it.
                                     bhy2
                                     # LTE Mode — the receive-only 4G / 5G scanner (ltemode.c).
                                     nomodem
                                     # Phase B — minimp3 (header-only, CC0) for the Carts MP3 path (audio.c).
                                     minimp3
                                     # M5-P1 — WiFi station: esp_wifi driver + esp_netif + the
                                     # default event loop (wifi.c). NVS is already required above.
                                     # M5-P5·4 — captive portal: esp_http_server (landing page) +
                                     # lwip sockets (the UDP:53 DNS redirector, via lwip below).
                                     # nettools.c reads the lwIP ARP cache (etharp.h) + raw ICMP /
                                     # TCP sockets directly; esp_netif pulls lwip transitively but we
                                     # name it for the direct etharp_get_entry use.
                                     # NocSif gateway — lwIP raw sockets (the DNS resolver + upstream
                                     # forward). NAPT is esp_netif_napt_enable (esp_netif, already above).
                                     # The WireGuard-over-lwIP tunnel is the managed component
                                     # trombik/esp_wireguard (idf_component.yml) — the manager auto-adds it
                                     # to REQUIRES like mdns, and gateway.c compiles the tunnel path only
                                     # when esp_wireguard.h is present (__has_include), so removing that
                                     # dependency drops the feature without breaking the build.
                                     esp_wifi esp_netif esp_event esp_http_server lwip
                                     # §4.8a Companion (L4) — mDNS responder (espressif/mdns,
                                     # managed) so the companion web UI resolves at nocsif.local.
                                     mdns
                                     # Weather: the first HTTP client (weather.c). esp_http_client
                                     # pulls esp-tls transitively; the mbedTLS CA bundle
                                     # (esp_crt_bundle_attach) ships in the already-required mbedtls
                                     # component; json = cJSON for the small forecast document.
                                     esp_http_client json
                                     # Bluetooth LE: the NimBLE host + BLE controller live in the
                                     # 'bt' component (ble.c). NVS is already required above.
                                     bt)
# esp_lcd_co5300 and esp_lvgl_port (which pulls lvgl) come from idf_component.yml
# (managed components); the component manager adds them to this component's
# requires automatically, so ui.c can #include "esp_lvgl_port.h" / "lvgl.h".

# Flash size: these files are not speed-critical, so they are compiled for size (-Os) instead of the build's -O2.
# Files NOT listed stay -O2: the display / touch path, SD, the background painter, the menu + theme code, audio
# and mic DSP, NFC (frame timing; nfc_store.c deepens the 6 KB NFC worker stack by 512 B at -Os) and the
# key-recovery crypto. The few per-pixel / per-packet functions inside a listed file are marked NOCSIF_HOT
# (hot.h) and stay -O2 too. A new file is -O2 until it is added here.
set(NOCSIF_COLD_SRCS
    ui.c wifi.c lora.cpp ble.c bridge.c portal_form.c gateway.c nettools.c signin.c gnss.c ota.c governor.c
    usb_gadget.c webdl.c almanac.c ducky.c power.c weather.c ndef.c imu.c relay.c i2c_scan.c
    netstore.c ble_labels.c haptic.c rtc.c main.c reliability.c settings.c hid_kbd.c xl9555.c buttons.c logbook.c bootos.c
    memdiag.c ltemode.c ltewatch.c apps/ltescan.c apps/lte.c apps/lte_watch.c apps/omit.c apps/tuner.c apps/hunt.c apps/hunt_lte.c apps/lora_survey.c apps/cellmon.c
    meshtastic.c apps/sigalert.c apps/mesh.c i18n.c i18n_data.c)
set_source_files_properties(${NOCSIF_COLD_SRCS} PROPERTIES COMPILE_OPTIONS "-Os")

# Static internal-RAM budget (docs/RAM-BUDGET.md "Static DRAM is the contiguous pool"): the link fails
# if IRAM + .data + .bss grow far enough to shrink the main internal heap region below 164 KiB — the
# silent ~41 KB static regression that starved WiFi/LoRa/mic on 2026-11. See coex_budget.ld.
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/coex_budget.ld")
# Keep LTE Mode's mailbox (top of RTC slow RAM) free of linked data. See cellscan_box.ld.
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/cellscan_box.ld")
# Keep static data out of the memory the receiver writes into. See lte_banks.ld.
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/lte_banks.ld")
