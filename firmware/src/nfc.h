/*
 * NocSif — public API for the NFC (ST25R3916) worker task.
 *
 * C-callable wrapper around the C++ RFAL driver. A background worker task owns all
 * SPI traffic; callers only post a request and poll cached status/readout strings —
 * safe to call from the LVGL task since nothing here touches hardware directly.
 * Bring-up is lazy (deferred to the first read) and is skipped entirely in safe mode.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "nfc_ul.h"   /* UL path result types (nocsif_ul_pwd_result_t / nocsif_ul_tear_result_t) */

#ifdef __cplusplus
extern "C" {
#endif

/* Start the worker task if it isn't already running. Idempotent. Under safe mode this
 * does nothing (no task created), so nocsif_nfc_available() stays false. */
esp_err_t nocsif_nfc_init(void);

/* Boot-reserve the ST25R3916 SPI DMA bounce (~520 B int-DMA) from the pristine pool, before
 * esp_wifi_init fragments it. Call once from app_main's reserve block (beside the ble/audio/usb/
 * mic reserves). Cheap, no hardware access — just claims the buffer NFC's SPI transfers stage
 * through, so a later Read never fails its lazy claim under fragmentation. See docs/RAM-BUDGET.md. */
void nocsif_nfc_boot_reserve(void);

/* Request one NFC-A discovery cycle: non-blocking and LVGL-callback-safe (only signals the
 * worker). The first request also performs the lazy chip bring-up. Ignored while a read is
 * already in progress. Results land in the status/readout strings within ~a scan. */
void nocsif_nfc_request_read(void);

/* Ask the worker to run the antenna/RF hardware self-test (no tag required) before its
 * next scan, then log a pass/fail verdict over serial. Returns immediately. */
void nocsif_nfc_request_selftest(void);

/* Request the ST25R3916 AAT antenna-tuning sweep (diagnostic for weak-coupling cards): with a tag held
 * on the antenna, sweeps ANT_TUNE_A/B across their range logging amplitude+phase per step, then runs
 * RFAL's hill-climb tuner — telling whether the board's tuning varactors are populated/effective (a
 * real lever for marginal cards) or flat (AAT is a hardware dead end). Serial-log output; non-blocking /
 * LVGL-callback-safe. Trigger over the desktop bridge with `{"c":"test","t":"aat"}`. */
void nocsif_nfc_request_aat_sweep(void);

/* NFC range diagnostics (serial-log output; non-blocking / LVGL-callback-safe; bridge `test` commands):
 *  - aat_grid   (`test aat2`): 5x5 ANT_TUNE_A x B grid with register read-backs and long-settle extremes —
 *                is the board's AAT varactor network (ST reference topology) actually being driven?
 *  - reg_sweep  (`test nfcreg`): carrier on, auto vs manual VDD_RF regulator 3.1..3.4 V, logging VDD_RF,
 *                current limiting and antenna amplitude/phase.
 *  - field_meter(`test fieldmeter`, s=3..60): a READER's field strength at the watch via the external field
 *                detector, bracketed in mVpp at RFI1 (our own transmitter stays off). */
void nocsif_nfc_request_aat_grid(void);
void nocsif_nfc_request_reg_sweep(void);
void nocsif_nfc_request_field_meter(unsigned secs);

/* Runtime analog overrides for range testing (bridge `test tune`). NOT persisted: a reboot restores ST's stock
 * analog table. Pass NOCSIF_NFC_TUNE_KEEP to leave a field unchanged.
 *   rxboost 0|1        reader RX first gain stage +5.5 dB (RX_CONF3 code 7)
 *   reg_mv  0|3100..3400  0 = automatic regulator (stock), else manual VDD_RF in 100 mV steps
 *   lrx     0|1|2      card-emulation RX gain: 0 inherited (stock), 1 full gain, 2 full gain + 5.5 dB
 *   trg_mv  0|75..800  card-emulation reader-detect threshold (peer detection); 0 = stock 105 mV
 *   ptm     -1|0..15   card-emulation load-modulation resistance, modulated state; -1 = stock 5
 * Returns false (msg = reason) on a bad value without changing anything; else msg = the new state. */
#define NOCSIF_NFC_TUNE_KEEP (-2)
bool nocsif_nfc_set_tune(int rxboost, int reg_mv, int lrx, int trg_mv, int ptm, char *msg, size_t msglen);

/* Request the TL1 MIFARE Classic nested-attack feasibility probe (diagnostic). With a Classic tag whose
 * sector 0 + sector 1 keys are in the dictionary (an all-FFFFFFFFFFFF test card is ideal), it measures
 * whether the tag nonce is predictable through this hardware's transceive path — the precondition for a
 * real on-watch nested key recovery — and logs a plain verdict (viable / static-nonce / not predictable)
 * over serial. Does not dump or modify the tag. Non-blocking / LVGL-callback-safe. Trigger over the
 * desktop bridge with `{"c":"test","t":"nested"}`. */
void nocsif_nfc_request_nested_probe(void);

/* Request the reader-auth capture (mfkey32 P1, diagnostic). Puts the ST25R3916 into NFC-A LISTEN mode
 * emulating a MIFARE Classic 1K and logs the frames a real reader sends after it selects the emulated
 * UID, up to its first CRYPTO1 AUTH — the foundation for recovering a sector key from a reader's
 * authentication. Passive (no field radiated); serial-log + bridge readout only, nothing stored.
 * Non-blocking / LVGL-callback-safe. Trigger over the desktop bridge with `{"c":"test","t":"capture"}`. */
void nocsif_nfc_request_reader_capture(void);

/* False in safe mode or if the chip failed to initialise; true once rfalNfcInitialize has
 * succeeded. (Before the first read it is false — bring-up is lazy.) No hardware access. */
bool nocsif_nfc_available(void);

/* Short status string for the NFC row (e.g. "tap", "scan", a UID, "none", "err", "off").
 * Cached, hardware-free — safe to call from the LVGL task. */
const char *nocsif_nfc_status_str(void);

/* Longer status line with the last scan's detail (UID, or the current error/state).
 * Cached, hardware-free — safe to call from the LVGL task. */
const char *nocsif_nfc_readout_str(void);

/* RF front-end / antenna self-test verdict, set by the worker's hw_selftest (triggered by
 * nocsif_nfc_request_selftest). PENDING until a self-test produces a verdict; the rest are the
 * plain-English outcomes the serial log already prints. The desktop-bridge hardware check reads this to
 * VERIFY the NFC RF path. The verdict is driven by RFAL's own field-on handshake (APON+CAT) and by a
 * live tag read, NOT by the AUX tx_on bit / amplitude delta (those read flat even on a known-good unit
 * — see hw_selftest). A cached int — no hardware access, safe from any task. */
typedef enum {
    NOCSIF_NFC_TEST_PENDING = 0,  /* requested but no verdict yet (or never run)                        */
    NOCSIF_NFC_TEST_OK,           /* field-on handshake completed (or a tag was read) — front-end radiates */
    NOCSIF_NFC_TEST_SHORTED,      /* over-current while driving — shorted antenna / matching (HW fault)  */
    NOCSIF_NFC_TEST_OPEN,         /* (legacy; not emitted) open antenna / broken match                   */
    NOCSIF_NFC_TEST_TX_DEAD,      /* field-on handshake never completed (no APON/CAT) — TX driver fault  */
    NOCSIF_NFC_TEST_DIGITAL,      /* chip not answering on SPI (wiring / power)                          */
} nocsif_nfc_test_t;
nocsif_nfc_test_t nocsif_nfc_selftest_result(void);

/* ---- Universal reader (M6-P2): clone-grade read result + auto-detect scan ----------
 *
 * The read flow is a small state machine the UI drives: nocsif_nfc_scan_start() turns the
 * field on and auto-detects a tag (WAITING "place tag" -> READING -> DONE); the worker then
 * gathers EVERYTHING it can and publishes it as a clone-grade snapshot (identity bytes +
 * geometry + raw memory image) for the on-screen detail view and the later save/copy step.
 * The ST25R3916 is 13.56 MHz HF only — 125 kHz LF tags cannot be read on this hardware.
 * All getters are module-owned and take no hardware access (safe on the LVGL task). */

typedef enum {
    NOCSIF_NFC_FAM_NONE = 0,
    NOCSIF_NFC_FAM_A,       /* ISO14443A (NFC-A)          */
    NOCSIF_NFC_FAM_B,       /* ISO14443B (NFC-B)          */
    NOCSIF_NFC_FAM_F,       /* FeliCa / ISO18092 (NFC-F)  */
    NOCSIF_NFC_FAM_V,       /* ISO15693 (NFC-V)           */
    NOCSIF_NFC_FAM_ST25TB,  /* ST25TB / ISO14443-2B'      */
    NOCSIF_NFC_FAM_PICOPASS,/* iCLASS / PicoPass (ISO15693 PHY, iClass protocol) */
} nocsif_nfc_family_t;

typedef enum {
    NOCSIF_NFC_SCAN_IDLE = 0, /* not scanning                                   */
    NOCSIF_NFC_SCAN_WAITING,  /* field on, waiting for a tag ("place tag")      */
    NOCSIF_NFC_SCAN_READING,  /* tag detected, gathering its contents           */
    NOCSIF_NFC_SCAN_DONE,     /* read complete; nocsif_nfc_last_info() is valid */
    NOCSIF_NFC_SCAN_ERROR,    /* bring-up / bus error                           */
} nocsif_nfc_scan_state_t;

#define NOCSIF_NFC_UID_MAX   10
#define NOCSIF_NFC_VER_MAX   8

typedef struct {
    bool                present;      /* a tag was activated on the last read            */
    nocsif_nfc_family_t family;
    char                tech[8];      /* "NFC-A" / "NFC-B" / "NFC-F" / "NFC-V"            */
    char                standard[48]; /* human protocol, e.g. "ISO14443-3A / Type 2"     */
    char                model[48];    /* best-effort chip model, e.g. "NTAG215"          */

    uint8_t  uid[NOCSIF_NFC_UID_MAX]; /* active device UID / NFCID                        */
    uint8_t  uid_len;

    bool     has_atqa_sak;            /* NFC-A only                                       */
    uint8_t  atqa[2];                 /* SENS_RES                                         */
    uint8_t  sak;                     /* SEL_RES                                          */

    uint8_t  version[NOCSIF_NFC_VER_MAX]; /* raw GET_VERSION (NFC-A), if the tag answered */
    uint8_t  version_len;

    bool     has_dsfid;               /* NFC-V only                                       */
    uint8_t  dsfid;

    uint32_t mem_bytes;               /* total user memory, 0 = unknown                   */
    uint16_t block_count;             /* 0 = unknown                                      */
    uint8_t  block_size;              /* bytes per block/page, 0 = unknown                */
    uint16_t read_blocks;             /* blocks actually read into the dump               */

    int8_t   writable;                /* -1 unknown, 0 locked/no, 1 yes/partial           */

    /* T7 — MIFARE Classic dictionary dump outcome (set only for the Classic family). */
    uint8_t  mf_sectors_total;        /* sectors in the tag (16 = 1K, 40 = 4K, 5 = Mini)  */
    uint8_t  mf_sectors_found;        /* sectors whose key the dictionary recovered       */

    /* #4 — Saflok/dormakaba MFC 1K: the UID-derived sector-0 key opened the "basic access" record,
     * decrypted into saflok_decoded[17] (ui.c parses the fields at render). RAM only (not persisted). */
    bool     saflok_present;          /* a Saflok 1K record was derived + decrypted        */
    bool     saflok_checksum_ok;      /* the decoded record's checksum validated           */
    uint8_t  saflok_decoded[17];      /* decrypted basic-access record (nocsif_saflok_parse) */

    /* T18 — Type-4 (ISO-DEP) NDEF message, read straight off the tag's NDEF file and placed in
     * the last-read dump at [ndef_off, ndef_off+ndef_len). ndef_present marks that the UI should
     * decode those bytes with the shared NDEF record renderer (not the T2T/NFC-V CC+TLV walk). */
    bool     ndef_present;
    uint16_t ndef_off;
    uint16_t ndef_len;

    /* EMV (contactless payment card) read-out — set when a Type-4 / ISO-DEP card answered the EMV
     * application flow (SELECT PPSE -> SELECT AID [-> GPO -> READ RECORD]). The owner authorised a
     * FULL read of their OWN cards for testing, so beyond scheme/label/AID we also run GET PROCESSING
     * OPTIONS + READ RECORD and parse the account data (PAN / expiry / name). DEVICE-LOCAL: these
     * fields exist to DISPLAY on-screen only — the card data is never logged, exported over the
     * bridge, or sent anywhere. Module-owned, runs on the NFC worker under the SD lock. */
    bool     emv_present;
    char     emv_scheme[16];          /* "Visa" / "Mastercard" / "Amex" / ... from the AID (RID)      */
    char     emv_label[24];           /* Application Label (TLV 50 / 9F12), e.g. "VISA CREDIT"        */
    uint8_t  emv_aid[16];             /* the selected application AID (RID + PIX) — public, non-account */
    uint8_t  emv_aid_len;             /* 0 = none captured                                            */
    uint8_t  emv_app_count;           /* application entries (4F) the PPSE directory listed (0/1 = one)*/
    uint16_t emv_fci_tags[8];         /* data-object tag IDs the SELECT-AID FCI advertised (IDs only)  */
    uint8_t  emv_fci_tag_count;       /* how many of emv_fci_tags[] are populated                      */
    bool     emv_full;                /* GPO + READ RECORD completed and account data was parsed       */
    char     emv_pan[24];             /* PAN digits, no separators (UI groups 4-4-4-4). Owner's card.  */
    char     emv_expiry[8];           /* "MM/YY"                                                       */
    char     emv_name[28];            /* cardholder name (5F20 / Track 1), printable-ASCII only        */

    /* iCLASS / PicoPass (PC1/PC2/PC7) — set only when the PicoPass probe activated a card
     * (family == NOCSIF_NFC_FAM_PICOPASS). The ST25R3916 reads these over the ISO15693 PHY with
     * the iClass protocol. The 8-byte CSN lands in uid[0..7]; readable identity/config blocks are
     * gathered unconditionally into the dump (block N at offset N*8, block_size 8), and the
     * application area is read only after a standard/elite dictionary key unlocks it. */
    bool     iclass_present;
    char     iclass_type[24];     /* "iCLASS Legacy" / "iCLASS SE · needs SAM" / "iCLASS SR"        */
    uint8_t  iclass_pagemap;      /* key-state (fuses>>3)&3: 0 RA-only,1 non-secured,2 locked,3 open */
    bool     iclass_se;           /* SE/SEOS (AIA != FF*8) — out of scope, needs external HID SAM    */
    int8_t   iclass_key_idx;      /* dictionary slot that authed (-1 = none / not attempted)        */
    bool     iclass_elite;        /* the authing key came from the elite keytable                   */
    bool     iclass_authed;       /* a dictionary key unlocked the application area                 */
    uint8_t  iclass_app_read;     /* application-area blocks (6..) read after auth (0 if none)       */

    /* HID Wiegand credential decoded from the application area (legacy, encryption == None). */
    bool     hid_present;         /* a HID credential was decoded                                   */
    bool     hid_secured;         /* app block is DES/3DES-wrapped & no transport key loaded        */
    char     hid_format[20];      /* "H10301" / "H10304" / "Corporate 1000" / "raw"                 */
    uint32_t hid_fc;              /* facility code                                                  */
    uint32_t hid_cn;              /* card number                                                    */
    uint16_t hid_bits;            /* Wiegand bit length                                             */

    /* RD23 — magic / UID-changeable tag class, auto-probed at the end of an NFC-A read (gen1a is the
     * only one checked inline, since it is cheap + non-destructive). 0 (NONE) = not magic / not probed.
     * The Magic screen confirms the heavier classes. Value is a nocsif_nfc_magic_class_t. */
    uint8_t  magic_class;

    /* ---- RD7 deeper reads (T6 / T8 / T9): keyless follow-on probes after the universal read
     * identifies the chip. All are module-owned cached fields; the getters take no hardware access.
     * Zero-initialised by the worker, so a field left at 0/false simply means "not applicable" and
     * the result card omits its row. ----------------------------------------------------------- */

    /* T8 — MIFARE DESFire application / file directory over ISO-DEP (no authentication): wrapped
     * GET_VERSION identifies it, then SelectApplication(000000) -> GetApplicationIDs -> (first app)
     * SelectApplication -> GetFileIDs -> GetFileSettings. Counts + the first AID/file settings. */
    bool     desfire_present;
    char     desfire_model[24];   /* "DESFire EV1 \xC2\xB7 4K" from GET_VERSION hw/sw                */
    uint8_t  desfire_apps;        /* applications listed (0 = card-master only / none)              */
    uint8_t  desfire_files;       /* files in the first enumerated application (0xFF = auth needed) */
    uint32_t desfire_aid0;        /* first application id (24-bit, 0 = none)                        */
    char     desfire_file0[28];   /* first file settings, e.g. "f00 data 256B read:free"           */

    /* T9 — MIFARE Plus security level (keyless, best-effort). Detected from GET_VERSION product
     * type (0x02/0x82) over ISO-DEP, or a Plus SL2 SAK (0x10/0x11). sl: 1/2/3; 0xFF = Plus but the
     * level can't be pinned without a key. plus_present stays false on a plain Classic. */
    bool     plus_present;
    uint8_t  plus_sl;             /* 1,2,3 security level; 0xFF = Plus, SL undetermined             */

    /* T6 — Ultralight-C 3DES AUTHENTICATE outcome, NTAG read counter, READ_SIG.
     * ulc_auth:   0 n/a, 1 UL-C present but neither the factory nor a dictionary key opened it,
     *             2 the factory default key completed the mutual authenticate,
     *             3 a known DICTIONARY key (not the factory default) completed it — ulc_key_idx says which.
     * ulc_key_idx: KD_ULC index of the key that authenticated when ulc_auth==3, else -1.
     * ntag_counter: 24-bit NFC read counter (READ_CNT 0x39), valid when ntag_counter_present.
     * sig_state:  0 n/a, 1 blank/absent signature, 2 a 32-byte originality signature was returned
     *             (surfaced as present/well-formed — NOT an EC public-key chain verify). */
    uint8_t  ulc_auth;
    int16_t  ulc_key_idx;
    bool     ntag_counter_present;
    uint32_t ntag_counter;
    uint8_t  sig_state;

    /* T15 — ST25TB / SRIx deep read (set only when family == NOCSIF_NFC_FAM_ST25TB). The 8-byte UID
     * sits in uid[0..7]; the 4-byte data blocks are dumped into the last-read image at block N*4, and
     * the system/OTP block (0xFF) is captured here. block_count / block_size / mem_bytes describe the
     * data-block geometry so the shared memory map renders them like a T2T / NFC-V dump. */
    uint8_t  st25tb_chip_id;      /* session Chip_ID returned by Initiate / Select                  */
    bool     st25tb_sys_valid;    /* the system / OTP block (0xFF) was read into st25tb_system       */
    uint8_t  st25tb_system[4];    /* ST25TB system / OTP block (block 0xFF)                          */

    /* T5 — FeliCa / NFC-F deep read (set only when family == NOCSIF_NFC_FAM_F). Block data from an
     * open (no-encryption) service is dumped into the last-read image as 16-byte blocks; the poll /
     * system-code identifiers land here. felica_sys_count > 0 means a system-code probe answered. */
    uint8_t  felica_pmm[8];       /* PMm (IC manufacturer parameters) from the SENSF_RES             */
    uint16_t felica_syscode;      /* primary system code (SENSF_RES request data; 0 = none)         */
    uint16_t felica_service;      /* open read-w/o-encryption service the block read used (0 = none) */
    uint8_t  felica_sys_count;    /* system codes discovered (0..4)                                 */
    uint16_t felica_systems[4];   /* enumerated system codes                                        */
} nocsif_nfc_info_t;

/* Begin / cancel the auto-detect read flow. Idempotent; no-ops in safe mode. */
void nocsif_nfc_scan_start(void);
void nocsif_nfc_scan_stop(void);

/* Current read-flow state (the UI drives its screen off this). No hardware access. */
nocsif_nfc_scan_state_t nocsif_nfc_scan_state(void);

/* W4b card-present hint while WAITING: -1 unknown (no failed cycle yet), 0 nothing answered any HF
 * technology, 1 a card answered a tech but the read did not complete (positioning / unsupported).
 * The failure-path presence probe also surfaces the detail on the Read screen text. No hardware access. */
int nocsif_nfc_card_present(void);

/* Clone-grade snapshot of the last completed read. Never NULL; .present stays false until
 * the first successful activation. No hardware access — safe on the LVGL task. */
const nocsif_nfc_info_t *nocsif_nfc_last_info(void);

/* Raw memory image captured on the last read (T2T pages / NFC-V blocks), for the hex view
 * and the upcoming save/copy step. Returns the byte count; *buf is module-owned and valid
 * while the result screen is up. */
size_t nocsif_nfc_last_dump(const uint8_t **buf);

/* ---- Reader-auth capture + key recovery (mfkey32 P1/P2/P3): UI-pollable state + result ----
 *
 * nocsif_nfc_request_reader_capture() opens a listen-mode window emulating a MIFARE Classic;
 * the Capture Reader screen polls nocsif_nfc_capture_state() to swap its panel (listening ->
 * done / error) and reads nocsif_nfc_last_capture() for the live counters + the AUTH outcome.
 * The result struct updates live during the window, so the screen can show progress and a
 * countdown. No hardware access on the getters — safe on the LVGL task.
 *
 * P2 (reply + {nr}{ar} capture): after the reader's AUTH, the worker replies with a chosen tag
 * nonce `nt` and tries to capture the reader's encrypted {nr}{ar}. The card-side response deadline
 * (~86 us) is far shorter than this firmware's polled-IRQ model can service (see nfc.cpp /
 * docs/research/mfkey32.md), so `resp_latency_us` records the measured firmware turnaround for the
 * record, and `pair_count` is how many {nr}{ar} pairs a (lenient) reader actually completed.
 * P3 (solve): nocsif_nfc_request_solve() runs the on-watch mfkey32 solver over the captured pairs
 * (>= 2) and fills `key` / `solved`; the screen polls nocsif_nfc_solve_state(). */
typedef enum {
    NOCSIF_NFC_CAP_IDLE = 0,    /* never run / finished and cleared                 */
    NOCSIF_NFC_CAP_LISTENING,   /* emulating a Classic card, waiting for a reader    */
    NOCSIF_NFC_CAP_DONE,        /* window finished; nocsif_nfc_last_capture() valid  */
    NOCSIF_NFC_CAP_ERROR,       /* NFC not ready / listen (card-emulation) unavailable */
} nocsif_nfc_cap_state_t;

/* On-watch solver state for the Capture Reader result card (polled by the UI). */
typedef enum {
    NOCSIF_NFC_SOLVE_IDLE = 0,  /* no solve run yet                                    */
    NOCSIF_NFC_SOLVE_RUNNING,   /* mfkey32 recovery in progress (a few seconds)        */
    NOCSIF_NFC_SOLVE_DONE,      /* key recovered -> capture->key valid                 */
    NOCSIF_NFC_SOLVE_NONE,      /* ran but no unique key (capture another pair)         */
    NOCSIF_NFC_SOLVE_NOMEM,     /* PSRAM scratch unavailable (free memory, retry)      */
    NOCSIF_NFC_SOLVE_NODATA,    /* fewer than 2 captured pairs to solve from           */
} nocsif_nfc_solve_state_t;

#define NOCSIF_NFC_CAP_MAX_PAIRS 4   /* mirrors NOCSIF_MFKEY_MAX_PAIRS */

typedef struct {
    uint8_t  uid[4];        /* emulated UID presented to the reader                 */
    int      activations;   /* times a reader anticollided + selected our UID       */
    int      frames;        /* reader command frames logged                         */
    bool     saw_auth;      /* a CRYPTO1 AUTH command was captured                  */
    uint8_t  auth_cmd;      /* 0x60 = Key A, 0x61 = Key B (valid when saw_auth)     */
    uint8_t  auth_block;    /* block the reader authenticated (valid when saw_auth) */
    int8_t   auth_sector;   /* sector derived from auth_block (-1 = unknown)        */
    uint16_t elapsed_ms;    /* time spent in the listen window so far / at finish   */
    uint16_t window_ms;     /* total capture window length                          */

    /* P2 — reply + reader-response capture */
    uint32_t nt;            /* tag nonce the emulator replied with (0 = none sent)  */
    bool     nt_sent;       /* a nonce reply was transmitted to the reader          */
    uint16_t resp_latency_us; /* measured firmware AUTH->reply turnaround (timing)   */
    uint8_t  pair_count;    /* captured {nr}{ar} pairs (0..NOCSIF_NFC_CAP_MAX_PAIRS) */
    uint32_t nr_enc[NOCSIF_NFC_CAP_MAX_PAIRS]; /* encrypted reader nonce, big-endian */
    uint32_t ar_enc[NOCSIF_NFC_CAP_MAX_PAIRS]; /* encrypted reader answer, big-endian*/

    /* P3 — on-watch mfkey32 solve result */
    bool     solved;        /* key[] holds a recovered sector key                   */
    uint8_t  key[6];        /* recovered 6-byte key, MSB first (valid when solved)  */
} nocsif_nfc_capture_t;

/* Current capture-flow state (the Capture Reader screen drives its panel off this). */
nocsif_nfc_cap_state_t nocsif_nfc_capture_state(void);

/* Live + final result of the last reader-auth capture. Never NULL. No hardware access. */
const nocsif_nfc_capture_t *nocsif_nfc_last_capture(void);

/* Run the on-watch mfkey32 solver over the last capture's {nr}{ar} pairs (P3). Non-blocking /
 * LVGL-callback-safe (signals the worker); the solve itself is pure computation on the worker. The
 * screen polls nocsif_nfc_solve_state() and, on DONE, reads nocsif_nfc_last_capture()->key. */
void nocsif_nfc_request_solve(void);

/* On-watch solver state (idle / running / done / none / nomem / nodata). No hardware access. */
nocsif_nfc_solve_state_t nocsif_nfc_solve_state(void);

/* Run the mfkey32 solver's built-in known-answer self-test (P3 on-device proof, no reader needed).
 * Non-blocking; the verdict is logged over serial and reflected in nocsif_nfc_solve_state(). Trigger
 * over the desktop bridge with `{"c":"test","t":"solve"}`. */
void nocsif_nfc_request_solve_selftest(void);

/* W5-E2 — run the transparent-mode CRYPTO1 responder's known-answer self-test on-device (no reader,
 * no RF): a full handshake + encrypted READ in memory between the reader auth math and the responder
 * decrypt/encrypt math, proving the inverted cipher is correct on this silicon. Non-blocking; PASS/FAIL
 * is logged over serial and shown in the readout. Trigger over the desktop bridge with
 * `{"c":"test","t":"emu"}`. */
void nocsif_nfc_request_emulate_selftest(void);

/* ---- Nested / static-nested sector-key recovery (TL3 / TL4): UI-pollable state + result ----
 *
 * Once one sector key is known, nocsif_nfc_request_nested_recover() drives the on-watch nested attack
 * over the MIFARE Classic card in the field: it anchors on a dictionary-known sector, characterises the
 * card's nonce (static vs weak free-running PRNG), and recovers the keys of sectors the dictionary
 * missed via nocsif_nested_solve (the crapto1 core shared with mfkey32). Bounded to a few keys / a wall
 * budget per run (each solve is multi-second), and it fails safe — the solver verifies every candidate,
 * so a mispredicted nonce yields no key rather than a wrong one. Recovered keys are spliced into the
 * read dump's sector trailers. Honest timing limits (polled SPI3, no NFC IRQ): docs/research/nested.md.
 *
 * nocsif_nfc_request_nested_selftest() runs the solver's baked known-answer self-test (no card needed).
 * The Key Recovery screen polls nocsif_nfc_nested_state() and, on DONE, reads nocsif_nfc_last_nested().
 * Both are non-blocking / LVGL-callback-safe (they signal the worker); the work runs on the worker. */
typedef enum {
    NOCSIF_NFC_NESTED_IDLE = 0,   /* no run yet / cleared                                   */
    NOCSIF_NFC_NESTED_RUNNING,    /* driving the exchange + solving (several seconds)       */
    NOCSIF_NFC_NESTED_DONE,       /* finished — see result counts + verdict                 */
    NOCSIF_NFC_NESTED_NOCARD,     /* no Classic card, or no dictionary key on any sector    */
    NOCSIF_NFC_NESTED_NOMEM,      /* PSRAM solver scratch unavailable (free memory, retry)  */
} nocsif_nfc_nested_state_t;

typedef struct {
    bool     static_nonce;        /* card answers with a fixed (static) nonce               */
    bool     predictable;         /* weak PRNG with a stable distance (classic nested viable)*/
    int8_t   anchor_sector;       /* dictionary-known sector used as the auth anchor (-1)   */
    uint8_t  sectors_total;       /* sectors on the card                                    */
    uint8_t  sectors_recovered;   /* NEW keys recovered by the nested attack this run       */
    int8_t   last_sector;         /* sector the key[] below belongs to (-1 = none)          */
    uint8_t  key[6];              /* last recovered 6-byte key, MSB first                   */
    char     verdict[56];         /* short device-class verdict for the screen              */
    bool     no_card;             /* NOCARD because no Classic engaged (wait + re-arm) vs. a reason
                                     that must not loop, e.g. a card with no anchor key (false)   */
} nocsif_nfc_nested_t;

/* Current nested-recovery state (the Key Recovery screen drives its panel off this). No HW access. */
nocsif_nfc_nested_state_t nocsif_nfc_nested_state(void);

/* Live + final result of the last nested recovery run. Never NULL. No hardware access. */
const nocsif_nfc_nested_t *nocsif_nfc_last_nested(void);

/* Drive the on-watch nested recovery over the Classic card in the field (needs one dictionary key). */
void nocsif_nfc_request_nested_recover(void);

/* Run the nested solver's baked known-answer self-test (TL3/TL4 proof, no card). Verdict logged over
 * serial and reflected in nocsif_nfc_nested_state(). Trigger over the bridge with `test nested-solve`. */
void nocsif_nfc_request_nested_selftest(void);

/* Run the darkside (TL16) solver's baked known-answer self-test (no card). Pure compute — dispatched to
 * the NFC worker (like solve / nested-solve) so the ~105 s key search never blocks the bridge/LVGL/UI
 * task and trips the task-watchdog. Verdict logged over serial. Trigger with `test darkside-solve`. */
void nocsif_nfc_request_darkside_selftest(void);

/* ---- TL5 — hardnested nonce COLLECTION (hardened cards; recovery runs off-watch) ----
 *
 * A HARDENED MIFARE Classic answers with an unpredictable nonce, so the weak-PRNG classic nested attack
 * (above) cannot recover its keys — only the ciphertext-only Meijer–Verdult "hardnested" attack can, and
 * that solve is infeasible on the ESP32-S3 (~1.4 GB working set, SIMD bit-slicing). So, exactly like a
 * Flipper Zero, the watch only COLLECTS the encrypted nonces and the owner cracks them off-watch on a
 * PC / Proxmark3. Given ONE known sector key (from the dictionary or a prior recovery), the worker
 * repeatedly authenticates to that anchor block and issues a nested auth to a chosen target block,
 * capturing the target's encrypted nonce + its raw parity bits, and serializes them into a byte-for-byte
 * Proxmark3 "hardnested" nonce file (`hf mf hardnested ... -w` / `-r`; see nfc_hardnested_collect.h). NO
 * on-watch cracking and NO CRYPTO1 math. Non-blocking: the setter signals the worker; poll the state and,
 * on DONE, fetch the file via nocsif_nfc_hardnested_blob() (the desktop bridge streams it out as base64).
 * Both the collection and the fetch are driven over the bridge (`nfc.hardnested`). */
typedef enum {
    NOCSIF_NFC_HARDNESTED_IDLE = 0,   /* no run yet / cleared                                   */
    NOCSIF_NFC_HARDNESTED_RUNNING,    /* capturing nonces (the field loop is live)              */
    NOCSIF_NFC_HARDNESTED_DONE,       /* finished — the nonce file is ready to fetch            */
    NOCSIF_NFC_HARDNESTED_NOCARD,     /* no MIFARE Classic in the field / bad UID               */
    NOCSIF_NFC_HARDNESTED_NOKEY,      /* the supplied known key did not open the anchor block   */
    NOCSIF_NFC_HARDNESTED_NOMEM,      /* could not allocate the PSRAM nonce buffer              */
    NOCSIF_NFC_HARDNESTED_ERR,        /* ran but captured no usable nonces (coupling / target)  */
} nocsif_nfc_hardnested_state_t;

/* Drive hardnested nonce collection over the Classic card in the field. `anchor_block` is a block of a
 * sector whose key is already known; `anchor_keytype` 0=KeyA / 1=KeyB, `anchor_key` the 6-byte key.
 * `target_block` / `target_keytype` name the hardened key to capture nonces for. `count` nonces are
 * collected (rounded to even, clamped to [2, NOCSIF_HARDNESTED_MAX_NONCES]). Non-blocking. */
void nocsif_nfc_request_hardnested_collect(uint8_t anchor_block, uint8_t anchor_keytype,
                                           const uint8_t anchor_key[6],
                                           uint8_t target_block, uint8_t target_keytype,
                                           uint32_t count);

/* Current hardnested collection state (no hardware access). */
nocsif_nfc_hardnested_state_t nocsif_nfc_hardnested_state(void);

/* Nonces captured so far (live) and the requested total. No hardware access. */
uint32_t nocsif_nfc_hardnested_collected(void);
uint32_t nocsif_nfc_hardnested_target(void);

/* The serialized Proxmark3 nonce file. Valid only when the state is DONE; returns false otherwise.
 * The buffer is owned by the NFC module (PSRAM) and stays valid until the next collection is armed. */
bool nocsif_nfc_hardnested_blob(const uint8_t **out, size_t *len);

/* ---- TL18 — Auto-recover orchestration ("autopwn"): UI-pollable state + result ----
 *
 * One action chains the key-recovery solvers that EXIST on-watch against a presented MIFARE Classic:
 *   1) a dictionary attack across all sectors with the active key set (TL6 — classic_dump);
 *   2) for the sectors the dictionary could NOT open, the nested / static-nested solver (TL3/TL4),
 *      anchored on a dictionary-recovered sector;
 *   3) the full recovered key set spliced into the read image's sector trailers (clone-grade dump).
 * Darkside (TL16) and hardnested (TL5) are NOT implemented on this hardware; autopwn detects their
 * absence and says so honestly in the verdict ("dictionary + nested only; darkside/hardnested not
 * on-watch yet") — it never fakes a step. Each run is bounded (the dump's wall budget + the nested key
 * cap / wall budget) and fails safe: every nested key is forward-verified, so a mispredicted nonce
 * yields no key, never a wrong one; the nested phase honours the TL1 predictability caveat (a card whose
 * polled-SPI3 nonce distance isn't stable is reported, not looped on). Run it from the Key Recovery
 * screen with a Classic card held to the back. Getters are module-owned, NO hardware access. */
typedef enum {
    NOCSIF_NFC_AUTOPWN_IDLE = 0,   /* no run yet / cleared                                    */
    NOCSIF_NFC_AUTOPWN_RUNNING,    /* dictionary + (maybe) nested in progress (several seconds)*/
    NOCSIF_NFC_AUTOPWN_DONE,       /* finished — see the sector counts + verdict              */
    NOCSIF_NFC_AUTOPWN_NOCARD,     /* no MIFARE Classic in the field                          */
    NOCSIF_NFC_AUTOPWN_NOMEM,      /* nested solver PSRAM scratch unavailable (free + retry)  */
} nocsif_nfc_autopwn_state_t;

typedef struct {
    uint8_t sectors_total;     /* sectors on the card (16 = 1K, 40 = 4K, 5 = Mini)            */
    uint8_t dict_sectors;      /* sectors the dictionary opened (phase 1)                     */
    uint8_t nested_sectors;    /* ADDITIONAL sectors the nested solver recovered (phase 2)    */
    uint8_t sectors_found;     /* total recovered keys (dict + nested)                        */
    uint8_t sectors_scanned;   /* #6 LIVE progress: sectors processed so far (drives the bar) */
    uint32_t keys_tried;       /* #6 LIVE progress: dictionary auth attempts so far           */
    bool    nested_ran;        /* the nested phase was attempted                              */
    bool    complete;          /* every sector's key recovered                                */
    char    verdict[112];      /* plain-English outcome + the honest darkside/hardnested note */
} nocsif_nfc_autopwn_t;

/* Current autopwn state (the Key Recovery screen drives its panel off this). No hardware access. */
nocsif_nfc_autopwn_state_t nocsif_nfc_autopwn_state(void);

/* Live + final result of the last autopwn run. Never NULL. No hardware access. */
const nocsif_nfc_autopwn_t *nocsif_nfc_last_autopwn(void);

/* Drive autopwn over the Classic card in the field (dictionary -> nested -> dump). Non-blocking /
 * LVGL-callback-safe (signals the worker). Trigger over the bridge with `test autopwn`. */
void nocsif_nfc_request_autopwn(void);

/* Fire the TL16 darkside (parity-oracle) recovery STRAIGHT at the Classic card in the field, skipping
 * autopwn's big-dictionary grind — a fast, repeatable way to exercise the attack on-card. On success
 * the recovered key is learned into the dictionary. Non-blocking (signals the worker). Trigger over
 * the bridge with `test darkside`. */
void nocsif_nfc_request_darkside(void);

/* Drive the Fudan FM11RF08S / FM11RF08 backdoor-auth dump + attempted real-key recovery against
 * the Classic card in the field. Non-blocking / LVGL-callback-safe. Trigger over the bridge
 * with `nfc fm11`. If the card is NOT a Fudan clone, the handler falls back to the normal
 * dictionary dump path inside the worker (so the readout still reflects whatever was in field).
 * The result lands in nocsif_nfc_last_fm11(). Orchestration: nfc_fm11rf08s.c (reuses the
 * existing nocsif_nested_solve static path; no new CRYPTO1 math). */
void nocsif_nfc_request_fm11(void);

struct nocsif_fm11_result_s;   /* defined in nfc_fm11rf08s.h (nocsif_fm11_result_t) */
const struct nocsif_fm11_result_s *nocsif_nfc_last_fm11(void);

/* ---- K2 — recovered-key auto-fold ("backend automatic") -------------------------------------------
 *
 * Every CRYPTO1 key the on-watch solvers recover (dictionary dump, nested, mfkey32) is folded into the
 * active key dictionary so future reads try it, and — when the current work is bound to a saved tag —
 * written onto that record's key blob (nfc_store) so the keys reload with the tag. This is backend-only
 * and automatic; the recovery screens need no extra calls. Two small hooks let the UI (K1/E3) show it.
 *
 * Bind the saved slot the current recovery/capture belongs to, so its keys attach to that record (pass
 * NOCSIF_NFC_STORE_NO_ID to unbind — a fresh read then folds into the dictionary only, and the keys
 * still land on a record when it is saved, since nocsif_nfc_store_put() lifts them from the dump). */
void nocsif_nfc_set_key_record(uint8_t id);

/* Tally of the last recovery/solve's auto-fold, for a brief "learned N new key(s)" UI signal. Module-
 * owned, never NULL, no hardware access. `new_keys` is how many were NOT already in the dictionary;
 * `total` is how many were folded this run (incl. dups / already-known). */
typedef struct {
    uint8_t new_keys;
    uint8_t total;
} nocsif_nfc_learned_t;
const nocsif_nfc_learned_t *nocsif_nfc_last_learned(void);

/* ---- Tag write engine (WR12 / WR13 / WR17) -----------------------------------------
 *
 * The UI stages a write (target family + a contiguous span of blocks/pages + their new
 * bytes) and triggers the worker the same way the read flow does: a volatile request +
 * an xTaskNotifyGive, consumed in do_write() under nocsif_sdcard_lock(). The worker
 * re-activates whatever tag is in the field, issues the WRITE commands (T2T WRITE 0xA2 /
 * NFC-V Write Single Block 0x21), reads each block back to confirm it (WR17), and
 * publishes a UI-pollable result. All getters are module-owned and take NO hardware
 * access, so the LVGL task can poll them. Only the two families that have a block dump
 * on the read side are writable here: NFC-A T2T (NTAG / Ultralight page write) and
 * NFC-V (ISO15693 block write). Magic-UID write, NDEF compose-write and lock/OTP commits
 * are owned by other increments — see docs/NFC-CHECKLIST.md. */

#define NOCSIF_NFC_WR_MAX_BLOCKS  16   /* blocks/pages a single staged write may span          */
#define NOCSIF_NFC_WR_BLOCK_MAX   32   /* max bytes per block (T2T page = 4; NFC-V up to 32)    */

typedef enum {
    NOCSIF_NFC_WR_IDLE = 0,  /* no write requested / result cleared                 */
    NOCSIF_NFC_WR_BUSY,      /* worker is activating + writing + verifying           */
    NOCSIF_NFC_WR_DONE,      /* finished; nocsif_nfc_last_write() holds the outcome  */
    NOCSIF_NFC_WR_ERROR,     /* bring-up / no-tag / wrong-family / bus error         */
} nocsif_nfc_wr_state_t;

typedef struct {
    bool     present;     /* a tag was activated for the write                       */
    int      requested;   /* blocks the UI asked to write                            */
    int      written;     /* blocks whose WRITE command the tag ACKed                */
    int      verified;    /* blocks whose read-back matched the written bytes (WR17) */
    int8_t   fail_block;  /* first block that failed write or verify (-1 = none)     */
    bool     verify;      /* whether a read-back verify was requested                */
    bool     all_ok;      /* every requested block written (and verified, if asked)  */
    uint8_t  uid[NOCSIF_NFC_UID_MAX];
    uint8_t  uid_len;
    char     message[64]; /* plain-English outcome for the result panel              */
} nocsif_nfc_wr_result_t;

/* Stage + launch a write. `family` must be NOCSIF_NFC_FAM_A (T2T / NTAG, blockSize forced
 * to 4) or NOCSIF_NFC_FAM_V (ISO15693, blockSize = the tag's block size). `data` is
 * nBlocks*blockSize bytes for blocks [firstBlock, firstBlock+nBlocks). Copies the bytes into
 * a module buffer and notifies the worker (non-blocking, LVGL-callback-safe). Returns false
 * (and does nothing) in safe mode, on a bad request, or while a write is already running.
 * verify = do the WR17 read-back. Poll nocsif_nfc_write_state() and read the outcome from
 * nocsif_nfc_last_write(). */
bool nocsif_nfc_write_blocks(nocsif_nfc_family_t family, uint8_t firstBlock, uint8_t nBlocks,
                             uint8_t blockSize, const uint8_t *data, bool verify);

/* Current write-flow state (the Write editor drives its result panel off this). No hw access. */
nocsif_nfc_wr_state_t nocsif_nfc_write_state(void);

/* Outcome of the last staged write. Never NULL; .present stays false until a write runs.
 * No hardware access — safe on the LVGL task. */
const nocsif_nfc_wr_result_t *nocsif_nfc_last_write(void);

/* ---- NDEF compose-write (WR5 / WR6 / WR7 / WR8 / WR19) ------------------------------
 *
 * Stage + launch a write of a composed NDEF message. `msg`/`len` is the raw NDEF message the UI
 * built with the ndef.c serialisers (one record, Message-Begin + Message-End set); this engine
 * adds the target's wrapper and writes it:
 *   - FAM_A (T2T / NTAG / Ultralight): wraps as the NDEF-Message TLV (03 len .. FE) and page-writes
 *     it into the NDEF data area (from page 4), synthesising a Capability Container if the tag has
 *     none, then (verify) reads each page back.
 *   - FAM_V (ISO15693 / Type-5): the same TLV, block-written after the tag's CC.
 *   - FAM_NONE: auto — whatever writable tag (T2T or NFC-V) is in the field.
 * It reuses the block-write result surface: poll nocsif_nfc_write_state() and read the outcome from
 * nocsif_nfc_last_write(). Copies the bytes into a module buffer and notifies the worker
 * (non-blocking, LVGL-callback-safe). Returns false (and does nothing) in safe mode, on an empty /
 * oversized message, or while a write is already running. A Type-4 (DESFire / NTAG424) target is
 * handled over ISO-DEP when FAM_A is requested and the tag answers the NDEF application (WR19). */
bool nocsif_nfc_ndef_write(const uint8_t *msg, uint16_t len, nocsif_nfc_family_t target, bool verify);

/* ---- RD23 / WR9-WR11 — magic (UID-changeable) tag detect + UID write / clone / wipe ----------
 *
 * "Magic" tags are blank reprogrammable cards whose normally read-only manufacturer block (block 0:
 * UID / BCC / SAK / ATQA) can be rewritten, so a read or saved dump can be copied onto them for
 * authorized testing of the operator's own credentials. The classes differ only in HOW block 0 opens:
 *   - gen1a   : a backdoor wake (7-bit 0x40 -> 0x43) unlocks direct, un-authenticated block R/W.
 *   - gen2    : block 0 is writable directly after an ordinary CRYPTO1 sector-0 auth (CUID / FUID).
 *   - gen3    : a plain NFC-A "APDU" (no backdoor wake) rewrites block 0 directly; an optional,
 *               caller-only, irreversible UID lock is a separate request (see below).
 *   - gen4 GTU: a configurable shadow driven by the CF <pwd> ... command set (detect + report only).
 *   - gen4 GDM: a CRYPTO1 "magic auth" (like a sector auth, but command 0x80 / block 0 / key all-
 *               zero) opens the backdoor, then the ordinary encrypted WRITE drives block 0 (and,
 *               sector by sector, the rest of the card); the class's own extended config/hidden-
 *               block commands are left to the desktop tools, like gen4 GTU.
 *   - super   : a password-less raw-frame UID burn (knock + per-byte UID + a HLTA that commits it);
 *               one-time, no unlock/relock pair to drive.
 * gen1a / gen2 / gen3 / gen4 GDM / super all drive UID write, clone (gen1a/gen2/gen4-GDM only — the
 * others' backdoor only ever touches block 0) and wipe; gen4 GTU is detected + reported only (the
 * heavier config path is left to the desktop tools). All getters are module-owned and take NO
 * hardware access (safe on the LVGL task). */
typedef enum {
    NOCSIF_NFC_MAGIC_NONE = 0,    /* not a magic tag / not yet probed                        */
    NOCSIF_NFC_MAGIC_GEN1A,       /* backdoor (0x40 / 0x43) — direct block read/write        */
    NOCSIF_NFC_MAGIC_GEN2,        /* CUID / FUID — block 0 writable after a normal auth       */
    NOCSIF_NFC_MAGIC_GEN3,        /* manufacturer-command UID write                          */
    NOCSIF_NFC_MAGIC_GEN4_GTU,    /* gen4 GTU shadow (CF config command set)                 */
    NOCSIF_NFC_MAGIC_GEN4_GDM,    /* gen4 GDM magic-auth variant                             */
    NOCSIF_NFC_MAGIC_SUPER,       /* Supercard (ISO-DEP / APDU configurable)                 */
    NOCSIF_NFC_MAGIC_UNKNOWN,     /* answered a probe but the class could not be pinned      */
} nocsif_nfc_magic_class_t;

typedef enum {
    NOCSIF_NFC_MAGIC_OP_UID = 0,  /* WR9 — rewrite block 0 (UID / manufacturer block) only   */
    NOCSIF_NFC_MAGIC_OP_CLONE,    /* copy a whole dump (block 0 + data blocks) onto a blank   */
    NOCSIF_NFC_MAGIC_OP_WIPE,     /* WR11 — revert to a factory-blank image                   */
} nocsif_nfc_magic_op_t;

typedef enum {
    NOCSIF_NFC_MAGIC_IDLE = 0,    /* no probe run / result cleared                            */
    NOCSIF_NFC_MAGIC_BUSY,        /* worker is probing the tag in the field                   */
    NOCSIF_NFC_MAGIC_DONE,        /* probe finished; nocsif_nfc_last_magic() is valid         */
    NOCSIF_NFC_MAGIC_ERROR,       /* bring-up / no-tag / bus error                            */
} nocsif_nfc_magic_state_t;

typedef struct {
    bool     present;                     /* a probe has completed                               */
    nocsif_nfc_magic_class_t cls;         /* detected class (NONE = nothing magic answered)       */
    bool     uid_writable;                /* a UID / block-0 write path exists (all but gen4 GTU)  */
    char     name[16];                    /* short badge text: "gen1a" / "gen2" / "gen4 GTU" ...  */
    char     detail[72];                  /* one-line plain description for the Magic screen       */
    uint8_t  uid[NOCSIF_NFC_UID_MAX];     /* UID the probe ran against (UI matches it to a read)  */
    uint8_t  uid_len;
} nocsif_nfc_magic_t;

#define NOCSIF_NFC_MAGIC_MAX_BLOCKS 256   /* MIFARE 4K = 256 blocks; a clone source is capped here */

/* Run a non-destructive magic-class probe on the NFC-A tag in the field (the bridge `test magic`
 * command triggers it too). Non-blocking / LVGL-callback-safe. Poll nocsif_nfc_magic_probe_state();
 * read nocsif_nfc_last_magic() on DONE. */
void nocsif_nfc_request_magic_probe(void);

/* Current magic-probe state (the Magic screen drives its panel off this). No hardware access. */
nocsif_nfc_magic_state_t nocsif_nfc_magic_probe_state(void);

/* Result of the last magic probe. Never NULL; .present stays false until a probe runs. No hw access. */
const nocsif_nfc_magic_t *nocsif_nfc_last_magic(void);

/* Stage a magic write / clone / wipe and wake the worker (non-blocking / LVGL-callback-safe). `cls`
 * is the class to drive (from a probe; NONE = auto-detect in the worker). `blocks` is the source
 * image, block 0 first, 16 bytes per block: for OP_UID the single manufacturer block (nBlocks = 1);
 * for OP_CLONE the whole card; for OP_WIPE pass NULL/0 to use the built-in factory-blank image over
 * the detected geometry. The bytes are copied into a module buffer. Reuses the write-engine result —
 * poll nocsif_nfc_write_state() and read nocsif_nfc_last_write(). Returns false in safe mode, on a
 * bad request, or while a write is already running. */
bool nocsif_nfc_magic_write(nocsif_nfc_magic_op_t op, nocsif_nfc_magic_class_t cls,
                            const uint8_t *blocks, uint16_t nBlocks, bool verify);

/* Permanently lock a gen3 (APDU) magic tag's UID (90 FD 11 11 00) — irreversible. A request of its
 * own, separate from nocsif_nfc_magic_write(): a UID write never auto-locks, so this only runs when
 * a caller (the bridge's `magic-gen3-lock` test verb) asks for it by name. Non-blocking / LVGL-
 * callback-safe; reuses the write-engine result — poll nocsif_nfc_write_state() and read
 * nocsif_nfc_last_write(). Returns false in safe mode or while a write is already running. */
bool nocsif_nfc_request_magic_gen3_lock(void);

/* ---- Card emulation / listen-mode engine (EM2/EM3/EM4/EM7/EM8) ----------------------
 *
 * Serves a saved (or just-read) tag to a real reader with the ST25R3916 in NFC-A LISTEN mode
 * (the same rfalListenStart(RFAL_LM_MASK_NFCA,...) path the reader-auth capture uses). This is a
 * continuous worker loop (emu_loop, like scan_loop) the Emulating screen starts on entry and stops
 * on exit; getters return a cached, module-owned snapshot with NO hardware access (LVGL-task-safe).
 *
 * HARDWARE SCOPE: the ST25R3916 listens for NFC-A (and NFC-F) only — it CANNOT emulate NFC-B or
 * NFC-V. This engine implements NFC-A; a non-NFC-A tag is rejected by nocsif_nfc_emulate_start().
 *
 * WHAT THE POLLED (no-ISR) MODEL MEETS — the honest finding (see docs/research/card-emulation.md):
 *   - EM2 (UID / ATQA / SAK): FULLY met. The chip's PASSIVE_TARGET engine answers REQA->ATQA,
 *     anticollision->UID and SELECT->SAK autonomously IN HARDWARE from the loaded config — no
 *     firmware timing is involved, so a reader reads the identity reliably.
 *   - EM3/EM4/EM7/EM8 (application-layer responses: T2T READ, CRYPTO1 AUTH, ISO-DEP APDU): the
 *     frame is delivered to firmware (RXE IRQ, polled over the shared SPI3 bus — no IRQ line/ISR),
 *     which must SPI-read the FIFO, craft the reply and SPI-issue the transceive within the
 *     ISO14443A frame-delay grid (~86 us). The polled turnaround is ~1-2 orders of magnitude past
 *     that, so a STRICT reader abandons the exchange; a LENIENT reader (software stacks, phones in
 *     reader mode with a generous receive window) may still complete. resp_latency_us records the
 *     measured firmware turnaround and responded_in_time whether any reply landed inside the grid.
 *   - EM4 Classic: presents the Classic identity, detects + counts the reader's CRYPTO1 AUTH and
 *     replies best-effort; the FULL encrypted sector handshake is NOT serviceable under the polled
 *     model (same deadline as the mfkey32 P2 reply — see docs/research/mfkey32.md).
 */
typedef enum {
    NOCSIF_NFC_EMU_IDLE = 0,    /* not emulating                                          */
    NOCSIF_NFC_EMU_LISTENING,   /* armed in listen mode, presenting — no reader yet       */
    NOCSIF_NFC_EMU_SELECTED,    /* a reader anticollided + selected our UID (ACTIVE_A)    */
    NOCSIF_NFC_EMU_ERROR,       /* bring-up / listen-mode (card-emulation) unavailable    */
} nocsif_nfc_emu_state_t;

typedef enum {
    NOCSIF_NFC_EMU_MODE_UID = 0, /* EM2: NFC-A UID / ATQA / SAK only (hardware anticollision)   */
    NOCSIF_NFC_EMU_MODE_T2T,     /* EM3/EM8: + answer T2T READ / GET_VERSION from the image     */
    NOCSIF_NFC_EMU_MODE_CLASSIC, /* EM4: + detect / count the CRYPTO1 AUTH, best-effort reply   */
    NOCSIF_NFC_EMU_MODE_ISODEP,  /* EM7: + answer RATS with an ATS, static APDU replies         */
} nocsif_nfc_emu_mode_t;

typedef struct {
    bool     active;             /* the engine is running (armed or presenting)            */
    nocsif_nfc_emu_mode_t mode;  /* resolved from the tag's SAK/family at start            */
    uint8_t  uid[NOCSIF_NFC_UID_MAX];
    uint8_t  uid_len;
    uint8_t  atqa[2];            /* SENS_RES presented                                     */
    uint8_t  sak;               /* SEL_RES presented                                      */
    char     label[40];          /* model / name presented, for the screen                 */
    int      selections;         /* times a reader anticollided + selected our UID         */
    int      frames;             /* reader application frames seen (post-SELECT)           */
    int      reads_served;       /* T2T READ / APDU responses transmitted                  */
    int      auth_seen;          /* CRYPTO1 AUTH commands observed (Classic)              */
    uint16_t resp_latency_us;    /* measured firmware frame->reply turnaround (the finding) */
    uint16_t nt_dispatch_us;     /* W5-E3: breakdown of the fastest nonce — RX dispatch     */
    uint16_t nt_crypto_us;       /* W5-E3: ... crypto + key resolve                         */
    uint16_t nt_build_us;        /* W5-E3: ... frame build + set-FDT                        */
    uint8_t  max_lm_state;       /* W5-E3: highest rfalLmState reached (0x02/0x03/0x06)     */
    int      reached_nrar;       /* W5-E4: AUTHs where the reader sent {nr}{ar} => our nonce
                                  *        landed in its FDT grid (wall #1 cleared), accumulated */
    int      reached_follow;     /* W5-E5: exchanges where the reader framed after our {at} => {at}
                                  *        ACCEPTED (wall #2 cleared), accumulated */
    uint16_t at_real_us;         /* W5-E5: min REAL {at} turnaround ({nr}{ar} RX-done edge -> {at} on-air);
                                  *        the number that must fit the 86.4 us FDT at a real door */
    uint16_t at_lat_us;          /* W5-E5: paired atLatencyUs (tNrAr-based; omits the dispatch gap)   */
    uint16_t at_compute_us;      /* W5-E5: paired cipher-only portion of the turnaround              */
    uint16_t at_dispatch_us;     /* W5-E5: paired worker->emuAuth dispatch gap                        */
    uint8_t  at_fast;            /* W5-F: {at} reply path of the last exchange — 2=transparent/RMT
                                  *       (Flipper), 1=FIFO fast arm, 0=transceiveBits               */
    uint16_t follow_bits_raw;    /* W5-H diag: raw bit count of the post-{at} follow frame
                                  *       (36 = 9x4 hold held, 32 = 8x4 no_rx_par lapsed)            */
    int16_t  follow_err;         /* W5-H diag: err code of the post-{at} follow receive (0=NONE)     */
    uint8_t  cmd_clen;           /* W5-H diag: followBytes handed to the serve loop                  */
    uint8_t  cmd0;               /* W5-H diag: first decoded post-auth cmd (0x30 READ / 0x60-61 nested / 0x50 HALT) */
    uint8_t  cmd1;               /* W5-H diag: second decoded post-auth byte                          */
    bool     responded_in_time;  /* a reply landed inside the ~86 us FDT grid (best-effort) */
    char     message[64];        /* plain-English summary for the panel                    */
} nocsif_nfc_emu_t;

/* Stage + launch listen-mode emulation of a tag. `info` supplies the identity to present (UID /
 * ATQA / SAK); it MUST be NFC-A (family NOCSIF_NFC_FAM_A) or the call is rejected (returns false).
 * `image`/`image_len` is the tag's memory dump the T2T / Classic modes answer READs from (may be
 * NULL / 0 for UID-only). The mode is auto-resolved from the SAK. Copies what it needs and notifies
 * the worker; non-blocking / LVGL-callback-safe. Returns false in safe mode, for a non-NFC-A tag,
 * or while the read / scan / probe / capture path holds the radio. Poll nocsif_nfc_emulate_state()
 * and read nocsif_nfc_emulate_data() for the live snapshot. */
bool nocsif_nfc_emulate_start(const nocsif_nfc_info_t *info, const uint8_t *image, size_t image_len);

/* Leave the emulation loop (the Emulating screen calls this on exit). The loop notices within a
 * cycle, drops the field, re-inits the poller and goes IDLE. Idempotent. */
void nocsif_nfc_emulate_stop(void);

/* W5-E2 — stage the recovered CRYPTO1 sector keys (K2 per-record blob) for the NEXT Classic
 * emulation; call immediately before nocsif_nfc_emulate_start(). The transparent-mode responder uses
 * them to answer a reader's sector AUTH; when none are staged it falls back to the keys carried in the
 * emulated dump's sector trailers. Copies what it needs (lazy PSRAM, no static-DRAM cost); pass NULL to
 * clear. Consumed per session (cleared on stop). No hardware access — safe on the LVGL task. */
struct nocsif_nfc_keys_s;   /* defined in nfc_store.h (nocsif_nfc_keys_t) */
void nocsif_nfc_emulate_set_keys(const struct nocsif_nfc_keys_s *keys);

/* Current emulation state (the Emulating screen drives its panel off this). No hardware access. */
nocsif_nfc_emu_state_t nocsif_nfc_emulate_state(void);

/* Cached snapshot of the emulation session (identity presented + live counters). Never NULL.
 * No hardware access — safe on the LVGL task. */
const nocsif_nfc_emu_t *nocsif_nfc_emulate_data(void);

/* W5-E3: the LAST finished emulation session's stats, latched at session end. Unlike emulate_data()
 * (live, zeroed when the next session arms), this survives re-arm and heartbeat log churn, so a bridge
 * reader can fetch a door-tap result after the watch was unplugged to reach the reader. */
const nocsif_nfc_emu_t *nocsif_nfc_emulate_last(void);

/* W5-G: runtime-tunable FDT gate for the Classic-emu transparent {at} reply (bridge `atgate`).
 * us = spin-exit target measured from the {nr}{ar} RX-done edge; the on-air SOF lands ~3 us later.
 * Default 84 (on-air near the 1172/fc = 86.4 us PICC frame-delay grid). Sweep toward follow>0. */
void nocsif_emu_at_gate_set(int us);
int  nocsif_emu_at_gate_get(void);
/* W5-G3: grid-phase sweep of the transparent {at} fire placement (bridge `atsweep`). One door tap =
 * ~200 auth attempts, so cycling the gate across [lo,hi] us within a tap tests a whole 9.44 us grid
 * period; the gate of each reply that wins a CLEAN follow is latched as the reader's accept window. */
void nocsif_emu_at_gate_sweep_set(int on, int lo, int hi);
void nocsif_emu_at_gate_sweep_get(int *on, int *lo, int *hi, int *won,
                                  int *wonLo, int *wonHi, unsigned *wonCount, int *thisUs);
/* W5-G4 follow diagnostic (bridge `atdiag` + `atfollow`). The sweep now latches on reachedFollow
 * (fBits>0 == the firmware's accept rule), not err==ERR_NONE. atdiag: last/won follow bits+err + the
 * follow timing vs our fire (rearmUs = RX-armed-fire, rxDoneUs = RX-done-fire). atfollow: the RAW
 * follow bytes of the representative auth, to decode short-frame/NAK vs truncated-accept off-watch. */
void nocsif_emu_at_diag_get(int *lastFBits, int *lastFErr, int *wonFBits, int *wonFErr,
                            int *rearmUs, int *rxDoneUs);
void nocsif_emu_last_follow_get(uint8_t *buf, int buflen, int *bits, int *err);
/* W5-G4 multi-frame capture (bridge `atcap`): on!=0 arms per-reply follow-sequence capture; get copies up
 * to maxN frames (bits/errs/doneUs = RX-done - fire us) and returns the count. A ~36-bit frame before a
 * 7-bit one = READ-then-repoll (accepted); a lone late 7-bit frame = reject. */
void nocsif_emu_at_cap_set(int on);
int  nocsif_emu_at_cap_get(int *on, int *bits, int *errs, int *doneUs, int maxN);
/* W5-G phase 2: FDT gate for the FIFO READ reply (us since the READ command's RX-done edge).
 * Default 88 (on-air near the ~91 us grid the reader accepted {at} on). Sweep toward served>0. */
void nocsif_emu_read_gate_set(int us);
int  nocsif_emu_read_gate_get(void);
/* W5-H: chip-FDT {at} (at-mode 2) MASK_RX_TIMER value in 64/fc steps (bridge `atmrt`). Default 0x0E =
 * on-air near 1172/fc = 86.4us; lower = earlier hardware edge. Sweep across door taps without reflashing. */
void nocsif_emu_at_mrt_set(int reg);
int  nocsif_emu_at_mrt_get(void);

/* W5-F3: bare-metal deterministic {at} fire toggle (bench `atfire`). set 1 = bare-metal register
 * tx_start (jitter-free); 0 = IDF rmt_transmit fallback. available() reports whether the hardware
 * path came up (channel + full-block memory); get() is the effective state (available && enabled). */
void nocsif_emu_at_fire_set(int bare);
int  nocsif_emu_at_fire_get(void);
int  nocsif_emu_at_fire_available(void);

/* Bench `attime`: split the {at} transport cost (waveform build vs RMTMEM load, us) with synthetic
 * data — no reader needed. Writes 0s when the RMT path isn't up. Idle-only (shares build buffers). */
void nocsif_emu_at_profile(unsigned *build_us, unsigned *load_us, unsigned *nsym);

/* Bench `atseg`: last transparent {at} reply's post-cipher window split (us) — transparent-mode command
 * issue vs prepare() (build+load+int-ops+pad route) vs the FDT gate spin + TX-issue stamp. Captured on a
 * REAL reply, so run a door exchange first; reads 0s until one has happened. Diagnostic only. */
void nocsif_emu_at_seg_us(unsigned *cmd_us, unsigned *prep_us, unsigned *gate_us);

/* W5-F: select the Classic-emu {at} reply path — 1 = Flipper transparent-mode + RMT waveform (default),
 * 0 = FIFO fast arm (software FDT gate), 2 = FIFO + chip-FDT hardware edge placement (nonce mechanism).
 * Applied at the next emu session start (safe to call any time). Get returns the configured mode (not
 * whether the RMT channel actually came up; the log/emustat atFast shows that). */
void nocsif_nfc_set_emu_at_mode(int mode);
int  nocsif_nfc_get_emu_at_mode(void);

/* ---- W5-E1: listen-path timing instrumentation (card-emulation RF foundation) --------------
 *
 * The single most important unknown for a compliant application-layer card emulator is whether
 * this platform can place a listen-mode response edge inside the ISO 14443-3A frame-delay-time
 * grid: FDT = 1172/fc ≈ 86.4 µs after the reader's command, with a ±400 ns placement tolerance.
 * A compliant PICC answers from a tight hardware-timed ISR; NocSif historically POLLS the
 * ST25R3916 IRQ register over the shared SPI3 bus (no ISR — see nfc.cpp header + Arduino.h shim).
 *
 * E1 lays the RF foundation: a real GPIO5 posedge ISR (so the chip can drive a timed response off
 * a hardware edge rather than a poll cycle) and a measurement harness that reports, under the
 * realistic ambient load an Emulating session runs in (Wi-Fi + BLE live, PSRAM in use, SPI3
 * contended), the numbers E2 (the CRYPTO1 responder) needs to know the real margin:
 *
 *   - dj_*_ns   : interrupt DISPATCH jitter — |actual − expected| spacing of a hardware-timer
 *                 alarm ISR, same-core CPU cycle-count clock (~4 ns resolution). This is the
 *                 direct answer to "can the S3 hold ±400 ns under load": if dj_max_ns > 400 the
 *                 CPU cannot even enter an ISR with that repeatability, before any SPI or crafting.
 *   - stall_max_us : worst preemption gap seen on the worker core across the window — the jitter a
 *                 *task*-driven (non-ISR) responder would additionally suffer.
 *   - spi_*_us  : one ST25R3916 register round-trip over SPI3 under load — the unavoidable per-
 *                 response bus cost; a timed reply needs at least an IRQ read + a FIFO read + a
 *                 transceive arm, so ~3×spi_mean_us is a *floor* on edge→response.
 *
 * meets_400ns is the honest verdict bit (dj_max_ns ≤ 400). The harness runs once at the start of
 * every emulation session and logs over serial; this snapshot caches the last run. No hardware
 * access in the getter — safe on the LVGL task. Numbers are produced on the worker; when E1 is
 * validated only by a host build they await on-hardware confirmation (noted in the PR). */
typedef struct {
    bool     valid;            /* a measurement completed at least once this session              */
    uint32_t cpu_mhz;          /* CPU frequency the cycle-count clock was calibrated at           */
    /* interrupt dispatch jitter (hardware-timer alarm ISR, same-core cycle count) — ±400 ns test */
    uint32_t dj_samples;
    uint32_t dj_min_ns;
    uint32_t dj_mean_ns;
    uint32_t dj_max_ns;
    bool     meets_400ns;      /* dj_max_ns ≤ 400 — the ISO 14443-3A FDT placement tolerance       */
    /* worst worker-core preemption gap over the window (task-level jitter)                        */
    uint32_t stall_max_us;
    /* single ST25R3916 register round-trip over the shared SPI3 bus, under load                   */
    uint32_t spi_samples;
    uint32_t spi_min_us;
    uint32_t spi_mean_us;
    uint32_t spi_max_us;
    /* ambient-load proxy at measurement time: contiguous internal-DMA headroom (bytes)            */
    uint32_t free_intdma;
    uint32_t edge_count;       /* GPIO5 posedge ISR firings observed during the session            */
} nocsif_nfc_timing_t;

/* Cached snapshot of the last listen-path timing measurement. Never NULL; `valid` is false until a
 * measurement has run. No hardware access — safe on the LVGL task. */
const nocsif_nfc_timing_t *nocsif_nfc_timing_data(void);

/* ---- Shared emulation-feasibility verdict (read result + saved-tag screen) -----------------
 *
 * How far a presented COPY of a given tag can actually get against a real reader on THIS hardware
 * (ST25R3916, polled no-ISR listen model). This is the single honest source of truth behind the
 * red "emulate" notices: it keeps the Read-result screen and the Saved-tag screen showing the exact
 * same level + wording, so the UI never implies more than the radio can do. Pure, no hardware access
 * (LVGL-task-safe). Mirrors the EMU-mode capability notes above and docs/research/card-emulation.md.
 *
 * Two independent facts the UI must keep distinct (the owner's paramount item):
 *   - keys_incomplete : a sector-keyed card whose sectors/keys are not all recovered yet. MORE of the
 *                       tag can still be opened (a reader and/or a longer read and/or a dictionary key
 *                       check), so this is a "read deeper" notice.
 *   - handshake_limited: the live application exchange an ISO-DEP (DESFire / EMV / Type-4) reader runs is
 *                       NOT serviceable under the polled model, so such a card answers identity only.
 *                       (MIFARE Classic's CRYPTO1 sector handshake IS served now — bare-metal ISR reply,
 *                       door-validated — so the Classic branch no longer sets this.)
 *
 * NOTE: the canonical DEFINITION lives in ui.c (next to the Read-result wording it feeds), not in
 * nfc.cpp — it produces the UI notice text. Declared here so the Saved-tag screen links the identical
 * verdict. */
typedef enum {
    NOCSIF_NFC_EMU_FEAS_NONE = 0, /* cannot be presented on this radio at all (not NFC-A)          */
    NOCSIF_NFC_EMU_FEAS_UID,      /* EM2: UID / ATQA / SAK only — identity answers reliably         */
    NOCSIF_NFC_EMU_FEAS_PARTIAL,  /* identity + served content (T2T pages, MIFARE Classic CRYPTO1); strict readers timing-dependent */
    NOCSIF_NFC_EMU_FEAS_FULL,     /* identity + full stored image served (static NFC Forum tag)      */
} nocsif_nfc_emu_feasibility_t;

typedef struct {
    nocsif_nfc_emu_feasibility_t level;
    bool        keys_incomplete;   /* sector-keyed card: not every sector/key is recovered yet       */
    bool        handshake_limited; /* a live reader handshake is not serviceable (polled-model limit) */
    const char *reason;            /* one neutral line for the red notice (NULL when nothing to warn) */
} nocsif_nfc_emu_feas_t;

/* Compute the emulation-feasibility verdict for a read / saved tag identity. `info` must be non-NULL;
 * no hardware access. Defined in ui.c. */
nocsif_nfc_emu_feas_t nocsif_nfc_emulation_feasibility(const nocsif_nfc_info_t *info);

/* ---- MP: Material / metal probe (inductive / eddy-current antenna-loading sensor) ----
 *
 * Re-purposes the ST25R3916 as a crude eddy-current probe: with the carrier on, repeatedly
 * read the chip's Measure Amplitude / Measure Phase against a tared (hold-away-from-metal)
 * baseline. Metal touched to the watch back loads the antenna -> the amplitude drops (coupling
 * strength) and the phase shifts (its sign leans ferrous vs non-ferrous). All chip I/O runs on
 * the NFC worker behind the volatile probe flags (mirrors the self-test / AAT-sweep paths); the
 * getters return a cached, module-owned snapshot with NO hardware access (LVGL-task-safe).
 *
 * HONEST BY DESIGN (surfaced in the UI): one fixed frequency (13.56 MHz) + a coarse 8-bit ADC
 * makes this qualitative; the skin depth is ~2-20 um so it reads only the surface (plating
 * fools it); contact size / pressure confound the magnitude. The class guess is a lean, not an
 * assay, and gets far better once the owner calibrates against known samples (MP8, later).
 *
 * WHAT IT IS NOT: a magnetism / ferrous meter. This board has no magnetometer (the BHI260AP runs
 * accel+gyro only; nothing else on I2C), so nothing here senses a magnetic field. At 13.56 MHz every
 * bulk metal — steel included — loads the antenna mainly through eddy currents (lowers its
 * inductance); iron / steel differ by dissipating far more (LOSS). So the dial (`coupling`) is
 * loading strength from ANY conductive or ferrous mass — a large copper / aluminum piece reads as
 * strongly as steel — and the class is a loss-vs-detune character ("steel / iron-like" vs
 * "copper / aluminum-like"), a proxy for ferrous that non-magnetic lossy metals (stainless, lead,
 * titanium) and plating can fool. */
typedef enum {
    NOCSIF_NFC_PROBE_IDLE = 0,  /* not probing                                             */
    NOCSIF_NFC_PROBE_WARMUP,    /* field on, settling — no baseline captured yet           */
    NOCSIF_NFC_PROBE_TARING,    /* capturing the away-from-metal baseline (hold clear)     */
    NOCSIF_NFC_PROBE_LIVE,      /* baseline set — the loading readout is valid             */
    NOCSIF_NFC_PROBE_ERROR,     /* bring-up / bus error                                    */
    NOCSIF_NFC_PROBE_NEEDZERO,  /* Auto-zero off and no baseline yet — waiting for Re-zero */
} nocsif_nfc_probe_state_t;

/* Detection bar: something counts as "detected" once the loading reaches this multiple (x10) of the
 * noise floor measured at the zero (shared by the worker and the screen's caption). */
#define NOCSIF_NFC_PROBE_DET_X10 20

typedef enum {
    NOCSIF_NFC_METAL_NONE = 0,    /* inside the measured noise floor — nothing detected         */
    NOCSIF_NFC_METAL_LOSSY,       /* loss-dominated loading — "steel / iron-like" (see above)   */
    NOCSIF_NFC_METAL_LOWLOSS,     /* detune-dominated loading — "copper / aluminum-like"        */
    NOCSIF_NFC_METAL_UNCLEAR,     /* detected, but loss vs detune is inside the noise / mixed   */
} nocsif_nfc_metal_class_t;

typedef struct {
    bool     baseline_valid;    /* a baseline is set and this reading is relative to it    */
    bool     drift_track;       /* Auto-zero drift tracking nudged the baseline this cycle */
    uint8_t  samples;           /* ADC reads averaged per channel per cycle                */
    uint8_t  adc_pp;            /* within-cycle ADC spread at the zero, codes (0-1 = still ADC:
                                 * no sub-code gain, quantisation-safe floor in use)       */
    uint8_t  amp_raw;           /* last averaged Measure Amplitude, nearest code (0..255)  */
    uint8_t  phase_raw;         /* last averaged Measure Phase, nearest code (0..255)      */
    uint8_t  amp_base;          /* baseline amplitude, nearest code                        */
    uint8_t  phase_base;        /* baseline phase, nearest code                            */
    int16_t  amp_delta;         /* baseline - reading, 1/16 LSB (>0 = amplitude dropped)   */
    int16_t  phase_delta;       /* reading - baseline, 1/16 LSB (signed detune)            */
    uint16_t noise_q4;          /* combined noise floor measured at the zero, 1/16 LSB     */
    uint16_t snr_x10;           /* loading / noise floor, x10 (20 = the detection bar)     */
    uint8_t  coupling;          /* 0..100 dial: loading above the noise floor, sqrt-scaled */
    int8_t   loss_lean;         /* -100 detune-dominated .. +100 loss-dominated; 0 = n/a   */
    uint8_t  confidence;        /* 0..100 heuristic — how much to trust the class guess    */
    nocsif_nfc_metal_class_t metal_class;
} nocsif_nfc_probe_t;

/* Enter / leave the live probe loop. With Auto-zero on (default) probe_start captures a baseline
 * first (hold the watch away from metal); off, it reuses the last baseline taken this boot (state
 * NEEDZERO until a manual Re-zero if there is none). Idempotent; no-ops in safe mode (stays IDLE). */
void nocsif_nfc_probe_start(void);
void nocsif_nfc_probe_stop(void);
/* Re-capture the away-from-metal baseline (drift / temperature re-zero). */
void nocsif_nfc_probe_tare(void);
/* Auto-zero (the UI persists it and passes it in before probe_start; default on): on = zero on entry
 * + slow drift tracking while nothing is detected; off = keep the baseline until a manual Re-zero.
 * Flag-only, no hardware access — LVGL-task-safe; takes effect on the worker's next cycle. */
void nocsif_nfc_probe_set_autozero(bool on);

/* Current probe-flow state (the Live Probe screen drives its panel off this). No hardware access. */
nocsif_nfc_probe_state_t nocsif_nfc_probe_state(void);
/* Cached snapshot of the last probe cycle. Never NULL. No hardware access — safe on the LVGL task. */
const nocsif_nfc_probe_t *nocsif_nfc_probe_data(void);

/* ---- TL12: antenna field-power diagnostic (carrier + current-draw gauge) ------------
 *
 * Reader/antenna-health facing (NOT the eddy-current material probe): a continuous worker loop
 * (antpwr_loop, built on the same field-pulse-under-SD-lock pattern as probe_loop) drives OUR OWN
 * carrier each cycle and reads the ST25R3916's Measure Amplitude / Measure Phase plus the RF driver
 * rail (VDD_RF) and the regulator over-current (i_lim) bit. From those it derives a field-power /
 * coupling gauge (amplitude scaled) and a current-draw / loading indication (the RF-rail droop under
 * load, with the hard over-current flag), so the operator can tell a healthy radiating antenna from a
 * weak / shorted one. HONEST BY DESIGN: the chip has no true ammeter — the current-draw figure is the
 * regulated-rail droop as a proxy, surfaced alongside the raw mV + the i_lim flag. All getters are
 * module-owned and take NO hardware access (safe on the LVGL task). */
typedef enum {
    NOCSIF_NFC_ANTPWR_IDLE = 0, /* not running                                             */
    NOCSIF_NFC_ANTPWR_WARMUP,   /* field settling — no reading yet                         */
    NOCSIF_NFC_ANTPWR_LIVE,     /* the gauge readout is valid                              */
    NOCSIF_NFC_ANTPWR_ERROR,    /* bring-up / bus error                                    */
} nocsif_nfc_antpwr_state_t;

typedef struct {
    bool     valid;          /* a measurement cycle has completed                          */
    bool     field_up;       /* carrier handshake (APON+CAT) completed this cycle          */
    bool     over_current;   /* driver over-current (i_lim) tripped while driving          */
    uint8_t  amp;            /* averaged Measure Amplitude under our own carrier (0..255)  */
    uint8_t  phase;          /* averaged Measure Phase (0..255)                            */
    uint16_t vdd_rf_mv;      /* RF driver rail under load (mV)                             */
    uint16_t vdd_rf_idle_mv; /* RF driver rail field-off reference (mV)                    */
    uint8_t  tx_drive;       /* TX_DRIVER d_res drive-strength nibble (0 = strongest)      */
    uint8_t  field_power;    /* 0..100 field-power / coupling gauge (from amplitude)       */
    uint8_t  load;           /* 0..100 current-draw / loading indication (rail droop)      */
    char     verdict[48];    /* plain-English antenna-health line                          */
} nocsif_nfc_antpwr_t;

/* Enter / leave the live field-power loop. probe_start no-ops in safe mode (state stays IDLE). */
void nocsif_nfc_antpwr_start(void);
void nocsif_nfc_antpwr_stop(void);
/* Current field-power state (the Antenna Power screen drives its panel off this). No hardware access. */
nocsif_nfc_antpwr_state_t nocsif_nfc_antpwr_state(void);
/* Cached snapshot of the last measurement cycle. Never NULL. No hardware access — LVGL-task-safe. */
const nocsif_nfc_antpwr_t *nocsif_nfc_antpwr_data(void);

/* ---- TL8: reader-field & relay awareness monitor (passive external-field sense) ------
 *
 * A continuous worker loop (rdrmon_loop) that keeps OUR carrier OFF and senses an EXTERNAL reader's
 * field: it reads the chip's external-field-detector output (rfalIsExtFieldOn, AUX efd_o) and the RF
 * amplitude the external carrier couples onto the antenna (Measure Amplitude), against a quiescent
 * baseline captured on entry. So it answers "is a reader energizing the antenna?" and gives a rough
 * strength reading (passive — nothing is radiated), plus a running peak / detection-edge count so the
 * operator sees when an unexpected reader field appears (relay / skimming awareness). All getters are
 * module-owned and take NO hardware access (safe on the LVGL task). */
typedef enum {
    NOCSIF_NFC_RDRMON_IDLE = 0, /* not running                                             */
    NOCSIF_NFC_RDRMON_WARMUP,   /* capturing the quiescent baseline (keep clear of readers) */
    NOCSIF_NFC_RDRMON_LIVE,     /* the strength readout is valid                           */
    NOCSIF_NFC_RDRMON_ERROR,    /* bring-up / bus error                                    */
} nocsif_nfc_rdrmon_state_t;

typedef struct {
    bool     field_present;  /* an external reader field is sensed right now               */
    uint8_t  strength;       /* 0..100 rough external-field strength                       */
    uint8_t  peak;           /* max strength seen this session                             */
    uint8_t  amp_raw;        /* raw averaged Measure Amplitude (our field off)             */
    uint8_t  floor;          /* quiescent amplitude baseline captured on entry             */
    uint32_t detections;     /* rising edges (times a field appeared)                      */
    uint32_t present_ms;     /* cumulative time a field was sensed                         */
    char     status[48];     /* plain-English line                                         */
} nocsif_nfc_rdrmon_t;

/* Enter / leave the passive reader-field monitor. start no-ops in safe mode (state stays IDLE). */
void nocsif_nfc_rdrmon_start(void);
void nocsif_nfc_rdrmon_stop(void);
/* Current monitor state (the Field Monitor screen drives its panel off this). No hardware access. */
nocsif_nfc_rdrmon_state_t nocsif_nfc_rdrmon_state(void);
/* Cached snapshot of the last monitor cycle. Never NULL. No hardware access — LVGL-task-safe. */
const nocsif_nfc_rdrmon_t *nocsif_nfc_rdrmon_data(void);

/* ---- TL13: full contactless session trace capture -> SD ------------------------------
 *
 * A continuous worker loop (trace_loop) that arms NFC-A listen mode (the watch presents as a card —
 * the chip answers REQA / anticollision / SELECT in hardware) and logs the reader's command frames
 * and the card-side responses it serves, at the frame / APDU level, to an SD trace file. Each line is
 * timestamp (us) + direction (RDR>CARD / CARD>RDR) + length + hex. The watch answers T2T READ /
 * GET_VERSION from a small built-in image so a cooperative reader keeps talking and the trace shows a
 * fuller session.
 *
 * HONEST SCOPE: single-antenna HF hardware cannot passively sniff a third-party reader<->card link
 * (that is TL19); this traces a session in which the watch is the card.
 *
 * BOUNDED LOGGING (mandatory): the trace file is OPT-IN (only while this screen runs the capture),
 * truncated fresh at each start, HARD-CAPPED at nocsif_nfc_trace_data()->max_bytes (capture stops +
 * state goes CAPPED when the cap is hit), and CLEARABLE (nocsif_nfc_trace_clear deletes the file). All
 * getters are module-owned and take NO hardware access (safe on the LVGL task). */
typedef enum {
    NOCSIF_NFC_TRACE_IDLE = 0,  /* not capturing                                           */
    NOCSIF_NFC_TRACE_ARMED,     /* listening — no reader session yet                       */
    NOCSIF_NFC_TRACE_ACTIVE,    /* a reader selected us — tracing its session              */
    NOCSIF_NFC_TRACE_CAPPED,    /* hard size cap reached — capture stopped (clear to reset) */
    NOCSIF_NFC_TRACE_ERROR,     /* no SD / File-Share owns it / listen-mode unavailable    */
} nocsif_nfc_trace_state_t;

typedef struct {
    uint32_t frames;     /* frames logged (both directions)                                */
    uint32_t bytes;      /* bytes written to the trace file                                */
    uint32_t max_bytes;  /* hard size cap                                                  */
    int      sessions;   /* reader selections (anticollision + SELECT) seen                */
    bool     capped;     /* the hard cap was reached                                       */
    char     path[48];   /* trace file path                                                */
} nocsif_nfc_trace_t;

/* Enter / leave the session-trace capture. start no-ops in safe mode (state stays IDLE); it truncates
 * a fresh trace file. stop finalises + closes the file. */
void nocsif_nfc_trace_start(void);
void nocsif_nfc_trace_stop(void);
/* Delete the trace file and reset the counters (opt-in logging is clearable). Safe any time. */
void nocsif_nfc_trace_clear(void);
/* Current trace state (the Session Trace screen drives its panel off this). No hardware access. */
nocsif_nfc_trace_state_t nocsif_nfc_trace_state(void);
/* Cached counters + path for the last / running trace. Never NULL. No hardware access — LVGL-safe. */
const nocsif_nfc_trace_t *nocsif_nfc_trace_data(void);

/* ---- UL — MIFARE Ultralight / NTAG21x parallel path: detect + dump + attacks ---------------
 *
 * A protocol family separate from MIFARE Classic (no CRYPTO1): 4-byte pages, READ (0x30), and an
 * OPTIONAL 32-bit password checked with PWD_AUTH (0x1B -> 16-bit PACK). The UL logic lives in
 * nfc_ul.{c,h} (hardware-agnostic); nfc.cpp routes the activated tag to it from the read dispatch
 * when the SAK marks a Type-2 tag, and drives these two bridge-triggered attacks on the worker:
 *   (a) nocsif_nfc_request_ul_pwd — recover the 32-bit password by dictionary (built-in defaults)
 *       or an OPTIONAL bounded, interruptible brute walk; the PACK is captured on success.
 *   (b) nocsif_nfc_request_ul_tearoff — one EEPROM tear-off (write-interrupt) run against a target
 *       page: issue a WRITE (0xA2) and cut the field a parameterised number of microseconds later,
 *       to roll back a one-way counter / OTP page or clear a lock / config protection bit.
 * Both run exactly like the other NFC attacks (set a request flag, wake the worker, publish a
 * UI-pollable result). All getters are module-owned and take NO hardware access (LVGL-task-safe). */
typedef enum {
    NOCSIF_NFC_UL_IDLE = 0,    /* no run yet / cleared                                   */
    NOCSIF_NFC_UL_RUNNING,     /* driving the exchange on the worker (several seconds)   */
    NOCSIF_NFC_UL_DONE,        /* finished — read the result snapshot                    */
    NOCSIF_NFC_UL_NOCARD,      /* no UL / NTAG (Type-2) tag in the field                 */
    NOCSIF_NFC_UL_UNSUPPORTED, /* a Type-2 tag, but the family has no 32-bit PWD_AUTH     */
} nocsif_nfc_ul_state_t;

/* Attack (a): recover the 32-bit PWD_AUTH password. `brute` false = the built-in default dictionary;
 * true = a bounded, interruptible incremental walk of brute_count candidates from brute_start (clamped
 * to NOCSIF_UL_BRUTE_MAX). Non-blocking / LVGL-callback-safe. Hold a UL/NTAG tag to the front. Poll
 * nocsif_nfc_ul_pwd_state(); on DONE read nocsif_nfc_last_ul_pwd(). Bridge: `test ul-pwd`. */
void nocsif_nfc_request_ul_pwd(bool brute, uint32_t brute_start, uint32_t brute_count);

/* Attack (b): one EEPROM tear-off run. `page` is the target (e.g. the OTP / counter page, or a lock /
 * config page); `data` is the 4 bytes the torn WRITE carries; `tear_us` is the delay after the WRITE
 * command before the field is cut (the parameter to sweep); `cycles` is how many tear attempts (>=1).
 * Reads the page before + after and reports whether it moved. Non-blocking / LVGL-callback-safe. Poll
 * nocsif_nfc_ul_tear_state(); on DONE read nocsif_nfc_last_ul_tear(). Bridge: `test ul-tear`. */
void nocsif_nfc_request_ul_tearoff(uint8_t page, const uint8_t data[4], uint32_t tear_us, uint32_t cycles);

/* Ask a running UL attack (brute walk / multi-cycle tear) to stop at the next candidate / cycle. */
void nocsif_nfc_request_ul_cancel(void);

/* Current UL-password-recovery state (the UI / bridge polls this). No hardware access. */
nocsif_nfc_ul_state_t nocsif_nfc_ul_pwd_state(void);
/* Live + final PWD_AUTH recovery result. Never NULL. No hardware access — LVGL-task-safe. */
const nocsif_ul_pwd_result_t *nocsif_nfc_last_ul_pwd(void);

/* Current UL tear-off state (the UI / bridge polls this). No hardware access. */
nocsif_nfc_ul_state_t nocsif_nfc_ul_tear_state(void);
/* Live + final tear-off result. Never NULL. No hardware access — LVGL-task-safe. */
const nocsif_ul_tear_result_t *nocsif_nfc_last_ul_tear(void);

#ifdef __cplusplus
}
#endif
