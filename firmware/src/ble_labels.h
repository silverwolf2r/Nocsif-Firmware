/*
 * NocSif — per-device names + notes for Bluetooth devices ("labels").
 *
 * The owner can give a discovered device a name of their own and attach free-text notes. Both live on
 * the microSD, one small text file per device, so they can be read, edited, backed up or deleted from a
 * computer:
 *
 *     /sd/nocsif/ble/labels/<12 hex digits of the address, MSB first>_<address type>.txt
 *
 *     # NocSif Bluetooth device. Notes go below the --- line.
 *     addr=a4:c1:38:5f:bb:02
 *     type=public
 *     advertised=ATC_5FBB02
 *     label=Porch thermometer
 *     ---
 *     free text, any number of lines
 *
 * The ADDRESS (+ its type) is the identity — there is nothing else in an advertisement to key on. So a
 * device that changes its address (most phones, earbuds and tags do, on purpose) is a new device as far
 * as this store can tell, and its name does not follow it. nocsif_ble_addr_stability() says which kind an
 * address is, so the UI can tell the owner up front instead of letting a name silently vanish.
 *
 * The names are cached in PSRAM so the live lists never touch the card while drawing; notes are read only
 * when a device page opens. File access follows netstore.c: claim the card away from File Share, then hold
 * the short FAT lock.
 *
 * LVGL TASK ONLY, all of it: there is one reader and one writer, so the cache needs no lock. Never call
 * these from the BLE worker / host task.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_BLE_LABEL_DIR    "/sd/nocsif/ble/labels"
#define NOCSIF_BLE_LABEL_MAX    32      /* the owner's name for a device, incl. NUL (same as the advertised name) */
#define NOCSIF_BLE_NOTES_MAX    1024    /* notes the watch shows / edits, incl. NUL; a longer file is read-only   */
#define NOCSIF_BLE_LABELS_MAX   128     /* names cached for the lists; a device past this still has its page      */

/* How far an address can be trusted to mean the same device next time. */
typedef enum {
    NOCSIF_BLE_ADDR_FIXED = 0,   /* public, or an identity address: does not change                          */
    NOCSIF_BLE_ADDR_SEMI,        /* random static: normally kept until the device restarts or is reset       */
    NOCSIF_BLE_ADDR_ROTATING,    /* private (resolvable or not): changes by design, typically every ~15 min  */
} nocsif_ble_addr_stability_t;

nocsif_ble_addr_stability_t nocsif_ble_addr_stability(const uint8_t addr[6], uint8_t addr_type);

/* Re-read every saved name from the card into the cache. Call when a BLE list screen opens (so files edited
 * on a computer are picked up). If the card can't be read (none, or File Share has it) the names already
 * cached are kept. */
void nocsif_ble_labels_load(void);

/* The owner's name for a device, or "" if it has none. RAM only. Valid until the next load / save. */
const char *nocsif_ble_label_lookup(const uint8_t addr[6], uint8_t addr_type);

/* Read a device's notes from the card (and refresh its cached name from the same file). `notes` is always
 * terminated, "" when there are none; *too_long is set when the file holds more than fits, in which case the
 * notes must not be saved back. NULL = ok (including "no file"), else a short reason. */
const char *nocsif_ble_label_read(const uint8_t addr[6], uint8_t addr_type,
                                  char *notes, size_t notes_len, bool *too_long);

/* Save the name / the notes; the other one is kept as it is on the card. "" clears it, and a device with
 * neither left has its file removed. `advertised` (may be NULL) is recorded for whoever reads the file.
 * NULL = ok, else a short reason. */
const char *nocsif_ble_label_set_name(const uint8_t addr[6], uint8_t addr_type,
                                      const char *advertised, const char *name);
const char *nocsif_ble_label_set_notes(const uint8_t addr[6], uint8_t addr_type,
                                       const char *advertised, const char *notes);

#ifdef __cplusplus
}
#endif
