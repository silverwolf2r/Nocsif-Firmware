/*
 * NocSif — NFC fusion features (J2 / J3 / J4 / J5). See docs/NFC-CHECKLIST.md § J.
 *
 * The "beyond-Flipper" layer that sits ON TOP of the read engine (nfc.cpp), the saved-tag store
 * (nfc_store.c, for durable persistence), the DuckyScript HID player (ducky.c) and the radios
 * (wifi.c / ble.c). Everything here is owner-authorized testing of the operator's OWN credentials.
 *
 *   J2  Tap-to-type credential / login token — bind a known tag UID to a stored credential string
 *       that is typed over USB / BLE HID when that tag is read.
 *   J3  Tap-to-fire macro deck            — bind a tag UID to a .txt DuckyScript macro on the SD
 *       card, played over HID when that tag is read.
 *   J4  Out-of-band pairing & handover    — decode a Wi-Fi (WSC) or Bluetooth (OOB) carrier a tapped
 *       tag carries and hand the parameters to the Wi-Fi / Bluetooth bring-up.
 *   J5  Geo + time-stamped access-audit    — on each NFC read (opt-in), append UID + GNSS fix + RTC
 *       time to a bounded, clearable SD log, exportable to .csv / .txt.
 *
 * WHERE IT RUNS: the bind table + audit RAM ring are module-owned caches in PSRAM (off the scarce
 * contiguous int-DMA pool). All functions here run on the LVGL task: the bind table persists through
 * nfc_store's NVS key/value (flash-safe), the audit log does short SD I/O under the sdfs-claim + FAT
 * lock (like nfc_store), and the "fire" paths only REQUEST a DuckyScript run (non-blocking). No radio
 * I/O and no long transceive — the actual tag reads are still the nfc.cpp worker's job.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "nfc.h"          /* nocsif_nfc_info_t / NOCSIF_NFC_UID_MAX */

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_NFC_BIND_MAX        12   /* tap-action bindings (small NVS blob in the "nfc" namespace) */
#define NOCSIF_NFC_BIND_LABEL_MAX  24   /* display name incl. NUL                                      */
#define NOCSIF_NFC_BIND_DATA_MAX   96   /* credential string OR macro path incl. NUL                   */

/* What a bound tag does when read. */
typedef enum {
    NOCSIF_NFC_BIND_NONE = 0,
    NOCSIF_NFC_BIND_CRED,     /* J2 — type a stored credential / login token over HID   */
    NOCSIF_NFC_BIND_MACRO,    /* J3 — run a .txt DuckyScript macro from SD over HID      */
} nocsif_nfc_bind_kind_t;

/* Which HID transport a fire plays over (mirrors nocsif_ducky_sink_t). */
typedef enum {
    NOCSIF_NFC_BIND_SINK_USB = 0,   /* USB HID (composite up + host)            */
    NOCSIF_NFC_BIND_SINK_BLE,       /* BLE HID (bonded, subscribed keyboard)    */
} nocsif_nfc_bind_sink_t;

/* One UID -> action binding (the whole record is persisted). */
typedef struct {
    uint8_t uid[NOCSIF_NFC_UID_MAX];
    uint8_t uid_len;
    uint8_t kind;      /* nocsif_nfc_bind_kind_t                                      */
    uint8_t sink;      /* nocsif_nfc_bind_sink_t                                      */
    uint8_t enter;     /* CRED only: press ENTER after typing (1) or not (0)          */
    char    label[NOCSIF_NFC_BIND_LABEL_MAX];
    char    data[NOCSIF_NFC_BIND_DATA_MAX];   /* CRED: the credential · MACRO: the SD path */
} nocsif_nfc_bind_t;

/* Load the bind table + the audit on/off flag from the store; allocate the PSRAM caches. Idempotent;
 * safe to call from the LVGL task on first fusion-screen entry. Degrades to a RAM-only / empty store
 * if PSRAM or NVS is unavailable (never crashes). */
void nocsif_nfc_fusion_init(void);

/* ---- J2 / J3 — tap-action bind table (LVGL-task-safe; mutators persist synchronously) ------------ */

int  nocsif_nfc_bind_count(void);                            /* bindings currently stored (0..MAX)     */
bool nocsif_nfc_bind_get(int idx, nocsif_nfc_bind_t *out);   /* copy binding idx (0..count-1)           */

/* Add a binding, or overwrite the existing one with the same UID. Returns the slot index, or -1 when
 * the table is full / the record is invalid (no UID, empty data). Persists the whole table. */
int  nocsif_nfc_bind_put(const nocsif_nfc_bind_t *b);

/* Remove binding idx (0..count-1) and persist. No-op for an out-of-range index. */
void nocsif_nfc_bind_remove(int idx);

/* Find the binding whose UID matches these bytes (length + content), or -1. Family-agnostic — the UID
 * is the key, as a tapped tag presents it. */
int  nocsif_nfc_bind_find(const uint8_t *uid, uint8_t uid_len);

/* Fire binding idx: type the credential (J2) or run the macro file (J3) over the binding's HID sink.
 * Non-blocking — it only requests the DuckyScript run; poll nocsif_ducky_state() for the outcome.
 * Returns false for a bad index / empty binding. */
bool nocsif_nfc_bind_fire(int idx);

/* ---- J4 — out-of-band pairing & handover -------------------------------------------------------- */

typedef struct {
    bool     has_wifi;
    char     wifi_ssid[33];
    char     wifi_pass[64];
    char     wifi_auth[16];     /* "open" / "WEP" / "WPA" / "WPA2" / "WPA/WPA2" */
    bool     has_bt;
    uint8_t  bt_addr[6];        /* display order (MSB first)                   */
    char     bt_name[32];
} nocsif_nfc_handover_info_t;

/* Decode the connection carrier from the just-completed read (nocsif_nfc_last_info + _last_dump): a
 * bare Wi-Fi (WSC) / Bluetooth (OOB) record, or a Handover Select that nests them. Fills *out and
 * returns true if a carrier decoded. Reads module-owned snapshots only — LVGL-task-safe. */
bool nocsif_nfc_handover_from_last_read(nocsif_nfc_handover_info_t *out);

/* Hand the Wi-Fi carrier to the station bring-up: enable the radio and join (persisting the creds),
 * exactly like the Join screen. Non-blocking. No-op if h has no Wi-Fi carrier. */
void nocsif_nfc_handover_join_wifi(const nocsif_nfc_handover_info_t *h);

/* ---- J5 — geo + time-stamped access-audit trail (bounded, opt-in, clearable) -------------------- */

#define NOCSIF_NFC_AUDIT_RING 24   /* newest-N lines kept in RAM for the on-screen view */

void  nocsif_nfc_audit_set_enabled(bool on);   /* persisted ("audit" kv)                 */
bool  nocsif_nfc_audit_enabled(void);

/* Append one read to the audit log: RTC timestamp + UID + tech + model + GNSS fix (when a fix is
 * solved). A no-op when auditing is disabled or info is not present. Updates the RAM ring and appends
 * one CSV line to /sd/nfc/audit.csv (rotated once at the byte cap so the log stays bounded). Short SD
 * I/O under the claim + lock — call from the LVGL task on each read DONE. */
void  nocsif_nfc_audit_log_read(const nocsif_nfc_info_t *info);

int      nocsif_nfc_audit_ring_count(void);                        /* entries in the RAM ring        */
bool     nocsif_nfc_audit_ring_get(int idx, char *out, size_t len);/* idx 0 = newest                 */
uint32_t nocsif_nfc_audit_total(void);                             /* entries appended this session  */
uint32_t nocsif_nfc_audit_file_bytes(void);                        /* on-SD log size (cached)        */

/* Delete the SD log (both rotation generations) and wipe the RAM ring. The clearable half of the
 * bounded-logging rule. */
void  nocsif_nfc_audit_clear(void);

/* Export a snapshot of the log to /sd/nfc/audit-export.(csv|txt) (fmt 0 = csv, 1 = txt) and copy the
 * path into out_path. Returns ESP_OK, or an error (no card / nothing logged). */
esp_err_t nocsif_nfc_audit_export(int fmt, char *out_path, size_t out_len);

#ifdef __cplusplus
}
#endif
