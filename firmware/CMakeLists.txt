cmake_minimum_required(VERSION 3.16.0)
# WiFi #6 Network Tools — Discover Hosts reads the lwIP ARP table to list every device on the /24
# (not just the few that answer ICMP echo). lwIP's ARP_TABLE_SIZE (lwip/opt.h) defaults to 10 with no
# Kconfig hook, so a .1->.254 sweep would LRU-evict earlier neighbours; raise it so a whole home LAN
# fits. Global so it reaches the lwip component (nettools.c also captures per-batch as a backstop).
add_compile_definitions(ARP_TABLE_SIZE=64)
# Travel Router NAT: lwIP frees an idle UDP mapping after 2 s (lwip_napt.h), far below RFC 4787's 2 min.
# Phone apps run QUIC (HTTP/3 over UDP): a server reply that comes after a 2 s pause (slow first byte, a
# paused stream) found no mapping and was dropped until the phone re-sent. 30 s keeps those flows mapped;
# the 512-entry table still evicts the oldest entry when full.
add_compile_definitions(IP_NAPT_TIMEOUT_MS_UDP=30000)
# File Share: components/fatfs overrides the SDK's fatfs to turn exFAT on (see its README.md). PlatformIO
# re-runs CMake only when files like this one change, so keep this note here: a pull that adds or changes
# that override must reconfigure, or the build keeps the SDK's FAT32-only component.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(firmware)

# Flash size: the build is -O2 (CONFIG_COMPILER_OPTIMIZATION_PERF); the SDK / vendor components below are not
# speed-critical, so they are compiled for size (-Os). The app's own cold files are listed in src/CMakeLists.txt.
# Deliberately NOT here, they stay -O2: lvgl + esp_lvgl_port + esp_lcd (drawing, flush), freertos, heap, hal,
# esp_timer, esp_pm, esp_ringbuf, esp_driver_spi / gpio / i2s (every task and interrupt), lwip, esp_wireguard
# and mbedtls (router throughput, crypto), fatfs, sdmmc, sdspi and tinyusb (File Share speed), rfal (NFC frame
# timing). A component missing from this list simply stays -O2.
# Do NOT list newlib: its CMakeLists sets -O2 per file, and PlatformIO appends each flag only once, so a
# "-O2 -Os -O2" chain would end in -Os there. For the same reason never set -O2 on top of these.
set(NOCSIF_COLD_COMPONENTS
    RadioLib app_update bhy2 bootloader_support bt efuse esp-tls esp_common esp_driver_gptimer esp_driver_i2c
    esp_driver_uart esp_driver_usb_serial_jtag esp_event esp_http_client esp_http_server esp_hw_support esp_mm
    esp_netif esp_partition esp_phy esp_psram esp_security esp_system espcoredump espressif__mdns http_parser
    json nvs_flash soc spi_flash tcp_transport usb vfs wpa_supplicant)
idf_build_get_property(nocsif_components BUILD_COMPONENTS)
foreach(comp ${NOCSIF_COLD_COMPONENTS})
    if(comp IN_LIST nocsif_components)
        idf_component_get_property(comp_lib ${comp} COMPONENT_LIB)
        target_compile_options(${comp_lib} PRIVATE -Os)
    else()
        message(WARNING "NOCSIF_COLD_COMPONENTS: no component named ${comp} in this build")
    endif()
endforeach()
