/*
 * USB mode server public API (UI-shell P4.5). Implementation lives in usb_gadget.c.
 *
 * The ESP32-S3 only has one internal USB PHY, shared between the ROM
 * USB-Serial/JTAG peripheral (the boot/dev console on COM7) and the USB-OTG
 * controller that TinyUSB drives. Calling tinyusb_driver_install() hands the PHY
 * over to USB-OTG, which means COM7 goes dark the moment it runs. To keep the usual
 * flash-then-read-COM7 workflow working, the install is deferred: a worker task
 * idles until the user actually picks a USB mode, and only then installs TinyUSB,
 * exactly once.
 *
 * As of P4.5, the device presents exactly one USB class at a time — detached, CDC
 * serial, or HID keyboard (MSC arrives in P4.5.2) — chosen at runtime. The driver
 * is installed once and never uninstalled again; switching between modes works by
 * rewriting a mutable descriptor in place and calling tud_disconnect()/tud_connect()
 * (see usb_gadget.c for the two on-device constraints that force this approach). The
 * ESP-IDF console is deliberately not redirected onto CDC, since that redirect
 * crashes on re-init, so log output during a gadget mode stays on the — now dark —
 * USB-Serial/JTAG port and only comes back after a reboot.
 *
 * History: P2 shipped bare CDC, P3 added CDC+MSC, P4 combined CDC+MSC+HID into one
 * always-on composite descriptor. P4.5 replaced that always-composite approach with
 * runtime single-class selection.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOCSIF_USB_GADGET_OFF = 0,   /* the host sees no device at all. Before the first mode is ever picked, TinyUSB
                                  * isn't installed and COM7 stays live; after the first pick, the PHY is
                                  * kept installed and COM7 doesn't come back until the next reboot. */
    NOCSIF_USB_GADGET_STARTING,  /* a mode switch is currently in progress */
    NOCSIF_USB_GADGET_ON,        /* a gadget class (CDC or HID) is enumerated and ready for use */
    NOCSIF_USB_GADGET_FAILED,    /* the switch failed; see the last USB-Serial/JTAG log line for why */
} nocsif_usb_gadget_state_t;

/* USB mode (UI-shell P4.5). The device only ever presents one class at a time; at
 * boot, DETACHED means nothing is installed and USB-Serial/JTAG stays live.
 * Switching modes re-enumerates the host by rewriting the active descriptor in
 * place and calling tud_disconnect()/tud_connect() — the driver is installed once
 * and never torn down again, since uninstalling and reinstalling recreates the OTG
 * PHY, which crashes (see usb_gadget.c). MSC (File Share) arrives in P4.5.2;
 * DETACHED/CDC/HID are already live as of the P4.5.1 spike. */
typedef enum {
    NOCSIF_USB_MODE_DETACHED = 0,   /* nothing installed; the host sees no device; COM7 stays available */
    NOCSIF_USB_MODE_CDC,            /* Console mode: USB CDC serial only */
    NOCSIF_USB_MODE_HID,            /* HID keyboard only */
    NOCSIF_USB_MODE_MSC,            /* File Share: USB mass-storage only (P4.5.2) */
    NOCSIF_USB_MODE_BOOTOS,         /* Bootable OS: serve an image FILE as a read-only bootable disk.
                                     * Unlike MSC/File Share it does NOT hand the raw card to the host —
                                     * the File-Share storage stays APP-owned (so /sd stays mounted for
                                     * the reader) and a second, read-only callback-backed LUN carries the
                                     * image's bytes. Card is never repartitioned; nothing is written back. */
} nocsif_usb_mode_t;

/* (RAM Phase A3) Claims the File-Share entry point's internal-DMA block
 * (NOCSIF_RADIO_MIN_DMA_USB, coex.h) from the pristine boot memory pool. Call this
 * from app_main right after the BLE and audio reserves, and before
 * nocsif_ui_init's esp_wifi_init call, so it lands alongside the other permanent
 * claims instead of fragmenting the memory left after WiFi comes up. It's released
 * again just before the one-time tinyusb_driver_install call. Safe to call more
 * than once; never fails loudly. */
void nocsif_usb_gadget_boot_reserve(void);

/* Release the shared boot entry-reserve now; returns true if it was held (and is now freed), false if it
 * was already spent. The reserve is one contiguous NOCSIF_RADIO_MIN_DMA_USB internal block: the first
 * USB-mode install frees it so tinyusb's allocations land in the hole, and the OTA installer does the same
 * so its 8 KB INTERNAL task stack does (ota.c) — both are rare one-off internal-block needs the fragmented
 * runtime pool cannot otherwise satisfy (coex.h: steady-state largest free int-DMA is only a few KB). The
 * block is reclaimed only at boot, so after this the File-Share install gates live until a reboot. */
bool nocsif_usb_gadget_release_boot_reserve(void);

/* Create the idle worker task that installs TinyUSB on request. Idempotent; call once
 * at boot. Does NOT touch USB by itself — the PHY stays on USB-Serial/JTAG until a
 * start request arrives. */
esp_err_t nocsif_usb_gadget_init(void);

/* Requests a switch to `mode`. Non-blocking and safe to call from an LVGL
 * callback — it only records the target mode and wakes the worker task, which
 * does the actual (blocking) disconnect, descriptor rewrite, and reconnect off
 * the UI thread (no driver teardown or reinstall involved). Requesting the mode
 * that's already active is a no-op. Switching between two gadget modes causes a
 * brief re-enumeration, so the host sees an unplug/replug. */
void nocsif_usb_gadget_request_mode(nocsif_usb_mode_t mode);

/* Bootable OS (see NOCSIF_USB_MODE_BOOTOS). Records an application reader + the served disk geometry
 * and asks the worker to enumerate a READ-ONLY bootable disk backed by read_cb — a second MSC LUN, while
 * the File-Share storage stays APP-owned (so /sd remains mounted for the reader). The reader's signature
 * matches esp_tinyusb's callback medium. Non-blocking and safe from an LVGL callback. Enter from DETACHED;
 * exit with nocsif_usb_gadget_request_mode(NOCSIF_USB_MODE_DETACHED). Typically driven via bootos.c. */
typedef esp_err_t (*nocsif_bootimg_read_t)(void *ctx, uint32_t lba, uint32_t offset, size_t size, void *dest);
void nocsif_usb_gadget_bootos_request(nocsif_bootimg_read_t read_cb, void *ctx,
                                      uint32_t total_sectors, uint32_t sector_size);

/* The active USB mode (what is currently enumerated). LVGL-safe (a plain read). */
nocsif_usb_mode_t nocsif_usb_gadget_mode(void);

/* The mode a switch is currently heading toward — only meaningful while
 * nocsif_usb_gadget_state() returns STARTING; lets the UI show a "switching..."
 * hint on the specific target row. Safe to call from the LVGL task. */
nocsif_usb_mode_t nocsif_usb_gadget_target_mode(void);

/* The current state, for the UI to poll. */
nocsif_usb_gadget_state_t nocsif_usb_gadget_state(void);

/* A short, user-facing phrase describing why the last switch failed (e.g. "needs
 * memory", "install failed"), or "" if no failure is recorded. Under RAM Phase
 * A3, the entry point's memory is reserved at boot, so "needs memory" should only
 * ever show up if that reservation itself couldn't be claimed (safe mode, or a
 * boot allocation failure). Safe to call from the LVGL task. */
const char *nocsif_usb_gadget_fail_reason(void);

/* True once the composite has enumerated and the HID keyboard endpoint is ready
 * to accept data — this is the precondition for playing back a macro. */
bool nocsif_usb_gadget_hid_ready(void);

/* File Share (MSC) host state, for the P4.5.4 switching indicator. The drive is usable on the PC only
 * once the host OS has mounted it, and Windows's FAT32 mount reads the volume's WHOLE first FAT first
 * (tens of MB on a big card with small clusters — Explorer waits on it). The (vendored) MSC storage layer
 * counts the host's reads and learns the FAT's size from the host's own boot-sector reads, so:
 *   NONE      not sharing, or no host has enumerated the drive yet       -> "waiting for host";
 *   SETTLING  enumerated; the host is still reading its way to a mount   -> "preparing… NN%";
 *   READY     the FAT scan finished, or the host read and went quiet     -> "/sd on host".
 * A host that reads nothing is READY after ~5 s (the old settle window). Meaningful only while
 * mode()==MSC && state()==ON. LVGL-safe: a telemetry snapshot + latches. Poll it from the UI. */
typedef enum {
    NOCSIF_USB_MSC_HOST_NONE = 0,
    NOCSIF_USB_MSC_HOST_SETTLING,
    NOCSIF_USB_MSC_HOST_READY,
} nocsif_usb_msc_host_t;
nocsif_usb_msc_host_t nocsif_usb_gadget_msc_host(void);

/* How much of the volume's FAT the host has read this File Share session, 0..99 (%), or -1 while
 * unknown (not sharing, layout not learned yet, or the host has not started reading the FAT). This is
 * the Windows mount scan, so it is the PC's "drive not open yet" progress. LVGL-safe. */
int nocsif_usb_gadget_msc_progress(void);

/* Deterministically claim the microSD for app-side FAT access (USB-MSC ownership ->
 * MOUNT_APP), so firmware can read a file from /sd. Does NOT rely on a host eject (which is
 * unreliable — see the P3 handoff note). Blocks up to timeout_ms for the switch to confirm
 * via the mount-point getter. Returns:
 *   ESP_OK               claimed (FAT mounted for the app)
 *   ESP_ERR_INVALID_STATE MSC storage not up (CDC-only or gadget off)
 *   ESP_ERR_TIMEOUT      switch did not confirm in time
 * NOTE: while claimed, a connected host sees the drive as "no media" — expected. */
esp_err_t nocsif_usb_gadget_claim_sd(uint32_t timeout_ms);

/* Hands the microSD back to the host (moves USB-MSC ownership to MOUNT_USB). Best-effort. */
void nocsif_usb_gadget_release_sd(void);

/* Re-probe a microSD that was absent at boot / lost since, WITHOUT a reboot: power-cycle the card and
 * re-run card init (nocsif_sdcard_reprobe), then create the File-Share MSC storage over it if a card
 * appeared. So a reseated card becomes usable + File Share becomes available with no reboot. Refused
 * while File Share is active (the host owns the card). Blocks up to ~6 s; call OFF the LVGL task (the
 * bridge task calls this directly; the UI uses nocsif_usb_gadget_request_rescan). Returns NULL on success
 * (a card is up), else a short reason ("File Share has the card" / "no card found"). */
const char *nocsif_usb_gadget_sd_rescan(void);

/* Non-blocking: ask the USB worker to run nocsif_usb_gadget_sd_rescan() off the LVGL thread. Safe from an
 * LVGL callback (records a flag + notifies the worker). Poll nocsif_usb_gadget_rescanning() for progress
 * and nocsif_sdcard_card()!=NULL / the File Share row for the result. */
void nocsif_usb_gadget_request_rescan(void);

/* True while a requested SD re-probe is running on the worker. LVGL-safe (a plain read). */
bool nocsif_usb_gadget_rescanning(void);

/* §4.15 — reformat the microSD (fresh FAT). The MSC helper owns the FAT mount, so the format lives
 * here: hand the card to the (idle, non-enumerated) USB side to drop the app mount, run f_mkfs over a
 * throwaway disk registration, then hand it back so the helper remounts the new volume. Caller must
 * hold nocsif_sdcard_lock and have claimed the card (nocsif_usb_gadget_claim_sd) — i.e. not in File
 * Share. Returns NULL on success, else a short reason. Destroys everything on the card. */
const char *nocsif_usb_gadget_sd_format(void);

/* ---- live capture over CDC (M5-P5+) ---- *
 * A raw byte pipe to the host over the CDC serial port, used to stream a live
 * PCAP feed (frames captured in monitor mode) so a host tool (Wireshark, via the
 * bundled extcap) can read them in real time instead of pulling a .pcap file off
 * the card afterward. The ESP-IDF console is never routed onto CDC, so its TX
 * endpoint is free for arbitrary bytes. All three functions below are safe to
 * call from any task. */

/* True only when CDC is the enumerated class, the mode switch has settled
 * (state ON), and a host app actually has the port open (DTR asserted) — the
 * precondition for streaming. Poll it before, and while, feeding bytes. */
bool nocsif_usb_gadget_cdc_ready(void);

/* Queues up to `len` bytes into the CDC TX ring, returning how many bytes were
 * actually accepted (0..len). A short return means the host isn't draining fast
 * enough. Never blocks. Accepted bytes are already committed to the wire, so
 * callers should send whole records at a time to stay framed. Returns 0 if
 * cdc_ready() is false. */
size_t nocsif_usb_gadget_cdc_write(const uint8_t *buf, size_t len);

/* Pushes any queued CDC TX bytes toward the host, waiting up to timeout_ms for endpoint space to free up. */
void nocsif_usb_gadget_cdc_flush(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
