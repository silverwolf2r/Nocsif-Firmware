/*
 * NocSif — Bluetooth LE (on-SoC 2.4 GHz, NimBLE host) worker + UI glue (P1 observer · P2 GATT · P3 adv).
 *
 * A thin wrapper over ESP-IDF's NimBLE stack in the observer + central + broadcaster roles:
 * receive nearby BLE advertisements and list the devices in range (P1), connect to one and browse
 * its GATT attribute database (P2), and transmit our own advertisement/beacon (P3, described
 * further down). Mirrors the shape of wifi.{c,h}: every stack action runs on a dedicated worker
 * task, and LVGL callbacks only *request* an action (like scan on/off) rather than touching the
 * stack directly. NimBLE runs its own host task, and its GAP discovery callback (an advertisement
 * arrived) fires there — it does O(1) work, copies the parsed fields out under a short spinlock,
 * and publishes a snapshot the UI can read lock-free. Nothing here touches LVGL, and nothing here
 * ever blocks the LVGL task on the radio.
 *
 *   - Bring-up (nimble_port_init + the host task) is lazy, triggered by the first scan request, so
 *     boot stays fast and the coexistence risk (BLE controller RAM competing with the display-flush
 *     DMA path) is confined to first use.
 *   - Gated by reliability safe mode: after a boot loop the radio is skipped entirely and
 *     nocsif_ble_available() stays false.
 *   - Shares the single 2.4 GHz radio with WiFi via esp_coex software coexistence.
 *
 * Scope every use to devices you're authorized to test. This receives only the advertisements
 * nearby devices are already broadcasting — the same passive/active discovery a phone performs.
 *
 * The device-table getters below return cached, module-owned snapshots with no stack I/O, so
 * they're safe to call directly from the LVGL task (the scan screen, its live rows, the menu tag).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Max bytes of a legacy advertising / scan-response AD payload (one PDU = 31). */
#define NOCSIF_BLE_ADV_MAX 31

/* One discovered BLE device (a snapshot copy for the UI; no stack access). */
typedef struct {
    uint8_t  addr[6];      /* device address, as NimBLE delivers it (val[0] = LSB)                */
    uint8_t  addr_type;    /* 0=public 1=random 2=public-id 3=random-id (see nocsif_ble_addr_type_str) */
    char     name[32];     /* NUL-terminated local name from adv / scan-response; "" if none      */
    char     label[32];    /* the owner's own name for it (ble_labels.h); "" if none. Kept apart from
                            * `name`, which the skimmer / body-cam checks match on.                */
    int8_t   rssi;         /* last seen, dBm (negative; closer to 0 = stronger)                   */
    int8_t   tx_pwr;       /* advertised TX-power level, dBm (valid only when tx_pwr_ok)          */
    bool     tx_pwr_ok;
    uint16_t appearance;   /* GAP appearance code (0 = not advertised)                             */
    bool     appearance_ok;
    uint16_t company;      /* company identifier from manufacturer data (0xFFFF = none)            */
    bool     company_ok;
    uint16_t uuid16;       /* first advertised 16-bit service UUID (0 = none / only 128-bit)      */
    uint8_t  n_uuid;       /* count of advertised service UUIDs (16- + 32- + 128-bit)             */
    bool     connectable;  /* the advertisement invites a connection (from the PDU type)          */
    uint8_t  tracker;      /* item-tracker class if recognized (nocsif_ble_tracker_t; 0 = none)   */
    uint16_t frames;       /* advertisement reports seen from this device                         */
    uint32_t age_ms;       /* since last seen (staleness)                                         */
    /* Raw AD payloads (a device-detail decoder walks these as {len,type,value} structures, the same
     * full view a phone scanner shows). adv_* = the ADV_IND/NONCONN report; rsp_* = the SCAN_RSP
     * report (active scan). Either may be empty (len 0) if that PDU wasn't seen / was malformed. */
    uint8_t  adv_data[NOCSIF_BLE_ADV_MAX];
    uint8_t  adv_len;
    uint8_t  rsp_data[NOCSIF_BLE_ADV_MAX];
    uint8_t  rsp_len;
} nocsif_ble_dev_t;

/* What to call a device on screen: the owner's name for it, else the advertised one ("" if neither). */
static inline const char *nocsif_ble_dev_display(const nocsif_ble_dev_t *d)
{
    return d->label[0] ? d->label : d->name;
}

/* Create the idle worker task. Idempotent; safe to call from the LVGL task as the lazy trigger on
 * first BLE-screen entry. In reliability safe mode this is a no-op and nocsif_ble_available() stays
 * false. Returns ESP_OK once the task exists (or in safe mode). Does NOT bring the stack up — that
 * happens on the first scan request. */
esp_err_t nocsif_ble_init(void);

/* Starts/stops device discovery (the Scan screen's Start/Stop control). Non-blocking — just
 * signals the worker. The controller is already resident (claimed at boot), so this only toggles
 * scanning on it — no radio release, no bring-up race. Gated on reliability safe mode. */
void nocsif_ble_request_scan(bool on);
/* The background alert tick's request for the shared observer scan (tracker follow / drone / skimmer / body cam / glasses).
 * Unlike nocsif_ble_request_scan it is ignored while nocsif_ble_bg_hold(true), and a scan it started is stopped when the
 * hold starts; a scan a foreground screen asked for is never touched. */
void nocsif_ble_request_scan_bg(void);
/* Hold the background scan off (true: a phone is using the web remote — the scan makes the Wi-Fi driver doze the station
 * every beacon — or Signal Hunt is on WiFi, where it costs the monitor beacons) / allow it again (false). Idempotent;
 * callable from any task. */
void nocsif_ble_bg_hold(bool hold);
bool nocsif_ble_bg_held(void);
/* LITE background scan: while the web remote is in use (true) a background-owned scan runs a short window every few
 * hundred ms (~10 % duty) instead of NimBLE's 50 % default, so the alerts keep working beside the companion; false
 * restores the normal timing. Only applies when nocsif_ble_bg_lite_on() (mode 1, the default); mode 0 = the 2026-10
 * behaviour (the caller holds the scan off instead). Idempotent; any task. */
void nocsif_ble_bg_lite(bool lite);
bool nocsif_ble_bg_lite_on(void);
bool nocsif_ble_scan_lite(void);              /* a scan is running with the lite timing */
/* Bridge A/B (runtime, not saved): mode 0|1, window / interval in ms; -1 leaves one as it is. */
void nocsif_ble_bg_lite_tune(int mode, int win_ms, int itvl_ms);

/* Leaves a BLE screen: quiesces the screen's transient scan/recon but keeps the controller
 * resident — it's never torn down at runtime, since the reserved block can't be re-claimed once
 * WiFi is up. Any persistent phone link is preserved or re-armed. Call this when a BLE screen is
 * left. Non-blocking. */
void nocsif_ble_request_release(void);

/* ---- published state (no stack I/O; safe on the LVGL task) -------------------------- */

/* False in safe mode, or if NimBLE failed to initialize; true once the host stack is synced and
 * up. Stays false before the first scan request too, since bring-up is lazy. */
bool nocsif_ble_available(void);

/* True while discovery is running. */
bool nocsif_ble_scan_active(void);

/* True during bring-up (releasing WiFi and initializing NimBLE) — the ~2-5 s window before the
 * first scan actually starts. Lets the UI show "starting…" instead of "off". */
bool nocsif_ble_starting(void);

/* Compact status string for the Scan screen header ("off" / "scanning…" / "N seen" / "safe mode" / "err"). */
const char *nocsif_ble_status_str(void);

/* Compact live tag for the BLE-menu "Scan Devices" row ("ready" / "scan" / "N seen"). Module-owned. */
const char *nocsif_ble_scan_tag_str(void);

/* ---- discovered-device snapshot (lock-free for the reader) -------------------------- */

/* Number of devices currently in the table (0 before the first advertisement is seen). Entries
 * keep their first-seen order for stable rows; the stalest one is evicted once the table fills. */
int nocsif_ble_dev_count(void);

/* A generation counter that bumps only on a STRUCTURAL change (a device appears or is evicted), so
 * the list screen only rebuilds its rows when the set actually changes — field-only updates don't
 * force a rebuild. */
uint32_t nocsif_ble_dev_gen(void);

/* Copies device `idx` (0..count-1) into `out`. Returns false if idx is out of range. The copy is
 * made under a short spinlock, so the worker/host task is never blocked for long by a reader. */
bool nocsif_ble_dev_get(int idx, nocsif_ble_dev_t *out);

/* ---- lookups (keep NimBLE + the company table inside ble.c) ------------------------- */

/* Human-readable label for an address type ("public" / "random" / "public-id" / "random-id"). */
const char *nocsif_ble_addr_type_str(uint8_t addr_type);

/* Best-effort short vendor name for a Bluetooth SIG company identifier ("Apple", "Google", "Tile",
 * …), or "" when unknown. Backed by a small built-in table of the identifiers seen most often. */
const char *nocsif_ble_company_str(uint16_t company);

/* Best-effort human label for a GAP appearance code ("Phone" / "Watch" / "Earbuds" / "Tag" / …), or
 * "" when 0 / unknown. Lets a device be categorized (phone vs watch vs tag) the way a scanner's icon
 * does — decoded from the top-level appearance category. */
const char *nocsif_ble_appearance_str(uint16_t appearance);

/* ---- Omit list (hide your own / known devices) ------------------------------------- *
 * A persisted set of BLE addresses DROPPED at ingestion: an omitted device never enters the discovered-
 * device table, so it disappears from every BLE screen at once (Scan / Signal Hunt / GATT / Trackers)
 * "so it isn't seen again". Keyed by address + type; persisted in the settings NVS. All calls are safe
 * from the LVGL task (the mutators persist to flash on the caller's task, never in an ISR). */
#define NOCSIF_BLE_OMIT_MAX 32

typedef struct {
    uint8_t addr[6];
    uint8_t addr_type;
    char    name[32];      /* friendly label captured when omitted ("" if it had none) */
} nocsif_ble_omit_t;

/* True if this address is on the omit list. Cheap (a short spinlock over a small RAM set). */
bool nocsif_ble_omit_contains(const uint8_t addr[6], uint8_t addr_type);
/* Add an address to the omit list (idempotent), persist it, AND drop any live table entry + hunt target
 * for it so it vanishes immediately. `name` is an optional label for the manage screen (may be NULL). */
void nocsif_ble_omit_add(const uint8_t addr[6], uint8_t addr_type, const char *name);
/* Remove one address from the omit list + persist (it can be discovered again). */
void nocsif_ble_omit_remove(const uint8_t addr[6], uint8_t addr_type);
/* Empty the omit list + persist. */
void nocsif_ble_omit_clear(void);
/* Count / copy the omit entries (for a manage screen). Snapshot semantics, LVGL-task-safe. */
int  nocsif_ble_omit_count(void);
bool nocsif_ble_omit_get(int i, nocsif_ble_omit_t *out);

/* ---- item-tracker detection (M7-P4·1) ---------------------------------------------- *
 * Recognizes the advertisement signatures common item trackers use, so a "who's following me" view
 * can surface them. Purely a receive-side classification of adverts the tracker is already
 * broadcasting. */
typedef enum {
    NOCSIF_BLE_TRACKER_NONE = 0,
    NOCSIF_BLE_TRACKER_FINDMY,     /* Apple Find My / AirTag (offline-finding beacon)    */
    NOCSIF_BLE_TRACKER_TILE,       /* Tile                                              */
    NOCSIF_BLE_TRACKER_SMARTTAG,   /* Samsung Galaxy SmartTag                           */
} nocsif_ble_tracker_t;

/* Short label for a tracker class ("Find My" / "Tile" / "SmartTag"), or "" for NONE. */
const char *nocsif_ble_tracker_str(uint8_t tracker);

/* Number of discovered devices classified as a tracker — a filtered view over the device table. */
int nocsif_ble_tracker_count(void);

/* Copies the `idx`-th tracker device (0..nocsif_ble_tracker_count()-1) into `out`. Returns false
 * if out of range. Same snapshot semantics as nocsif_ble_dev_get. */
bool nocsif_ble_tracker_get(int idx, nocsif_ble_dev_t *out);

/* Compact live tag for the BLE-menu "Nearby Trackers" row ("scan" / "N found" / "clear" / "—"). */
const char *nocsif_ble_tracker_tag_str(void);

/* Anti-stalk follow check: if a tracker has been present (same address) >= min_present_ms and is still in range, alert once. */
bool nocsif_ble_tracker_following(uint32_t min_present_ms, char *label, size_t len,
                                  uint8_t addr_out[6], uint8_t *atype_out);

/* Alert-omit set: suppress the anti-stalk follow ALERT for one address WITHOUT hiding it from the trackers list */
bool nocsif_ble_alert_omit_contains(const uint8_t addr[6], uint8_t addr_type);
void nocsif_ble_alert_omit_add(const uint8_t addr[6], uint8_t addr_type);

/* Card-skimmer detection (passive heuristic) */
int  nocsif_ble_skimmer_count(void);
/* Copy the idx-th flagged device (0..count-1). Same snapshot semantics as nocsif_ble_dev_get. */
bool nocsif_ble_skimmer_get(int idx, nocsif_ble_dev_t *out);
/* Why a device was flagged ("serial module name" / "serial svc 0xFFE0" / "Nordic UART"), or "" if nothing matched. */
const char *nocsif_ble_skimmer_reason(const nocsif_ble_dev_t *d);
/* Compact live tag for the BLE-menu "Card Skimmers" row ("scan" / "N found" / "clear" / "—"). */
const char *nocsif_ble_skimmer_tag_str(void);
/* Background alert check (mirrors nocsif_ble_tracker_following): the first flagged device in range for
 * >= min_present_ms that has not yet alerted — marks it (one alert per device), fills a label + its
 * address. Drives the optional "skimmer nearby" background alert. LVGL-task-safe. */
bool nocsif_ble_skimmer_nearby(uint32_t min_present_ms, char *label, size_t len,
                               uint8_t addr_out[6], uint8_t *atype_out);

/* ---- Body-worn-camera detection (passive heuristic) -------------------------------- *
 * Match the published BLE signatures of body-worn cameras / field recorders: the Axon Enterprise
 * (TASER) IEEE OUI 00:25:DF, the MAC-independent "BWCDEVICE" service-data tag, and known advertised
 * device-name prefixes (Axon Body / WatchGuard / Digital Ally FirstVu). A receive-side classifier over
 * the scan table, like the skimmer view. HEURISTIC — low-false-positive signals only; a hit means
 * "worth a look", not proof. Receive-side only; own / authorized use. */
int  nocsif_ble_cam_count(void);
bool nocsif_ble_cam_get(int idx, nocsif_ble_dev_t *out);
/* Why a device was flagged ("body-cam tag" / "Axon (OUI)" / "Axon name" / "WatchGuard" / "Digital
 * Ally"), or "" if the snapshot matches nothing. Pass a device from nocsif_ble_cam_get / _dev_get. */
const char *nocsif_ble_cam_reason(const nocsif_ble_dev_t *d);
/* Compact live tag for the BLE-menu "Body Cameras" row ("scan" / "N found" / "clear" / "—"). */
const char *nocsif_ble_cam_tag_str(void);
/* Background alert check (see nocsif_ble_skimmer_nearby). */
bool nocsif_ble_cam_nearby(uint32_t min_present_ms, char *label, size_t len,
                           uint8_t addr_out[6], uint8_t *atype_out);

/* ---- Camera / smart-glasses detection (passive heuristic) -------------------------- *
 * "Am I being recorded by camera glasses?" Match the published BLE signatures of recording eyewear:
 * eyewear-specific manufacturer company ids (Luxottica/Ray-Ban Meta 0x0D53, Snap Spectacles 0x03C2,
 * Vuzix 0x060C) at high confidence, plus Meta's corporate id 0x01AB and the Meta/Snap 16-bit service
 * UUIDs (0xFEB7/0xFEB8/0xFE45). HEURISTIC — the generic Meta ids also appear on Quest headsets / earbuds,
 * so the eyewear-specific company ids are the strongest tell. Receive-side only; own / authorized use. */
int  nocsif_ble_glass_count(void);
bool nocsif_ble_glass_get(int idx, nocsif_ble_dev_t *out);
/* Why a device was flagged ("Ray-Ban Meta" / "Snap Spectacles" / "Vuzix" / "Meta glasses"), or "" if the
 * snapshot matches nothing. Pass a device from nocsif_ble_glass_get / _dev_get. */
const char *nocsif_ble_glass_reason(const nocsif_ble_dev_t *d);
/* Compact live tag for the BLE-menu "Camera Glasses" row ("scan" / "N found" / "clear" / "—"). */
const char *nocsif_ble_glass_tag_str(void);
/* Background alert check (see nocsif_ble_skimmer_nearby). */
bool nocsif_ble_glass_nearby(uint32_t min_present_ms, char *label, size_t len,
                             uint8_t addr_out[6], uint8_t *atype_out);

/* ---- Signal Hunt (M7-P4·2): live-RSSI proximity hunt ------------------------------- *
 * Pins one scanned device as the hunt target; its smoothed RSSI drives a proximity gradient that
 * strengthens as you close in ("warmer / colder"). Receive-side only — the same signal-strength
 * reading a phone would show. The haptic (eyes-free) and IMU rotation-sweep bearing layers arrive
 * with M11. */
typedef struct {
    bool     active;    /* a target is pinned                                */
    int16_t  rssi;      /* last raw RSSI, dBm                                */
    int16_t  smoothed;  /* EMA-smoothed RSSI, dBm (the gradient value)       */
    int16_t  peak;      /* strongest (closest) RSSI seen since pinned, dBm   */
    uint32_t age_ms;    /* time since the target was last heard (staleness)  */
    uint16_t frames;    /* adverts heard from the target since pinned        */
} nocsif_ble_hunt_t;

/* Pins/unpins the hunt target by address (`name` is just a label copy, and may be ""). */
void nocsif_ble_hunt_set_target(const uint8_t addr[6], uint8_t addr_type, const char *name);
void nocsif_ble_hunt_clear(void);
bool nocsif_ble_hunt_active(void);

/* Copies the live hunt snapshot. Returns false (and zeroes *out) if no target is pinned. */
bool nocsif_ble_hunt_snapshot(nocsif_ble_hunt_t *out);

/* One received advert from the pinned target: raw RSSI (dBm) + arrival time (esp_timer ms). */
typedef struct {
    int16_t  rssi;
    uint32_t ms;
} nocsif_ble_hunt_sample_t;

/* Copy out every advert from the pinned target received since *cursor (oldest first, at most `max` — the
 * newest that fit) and advance *cursor. Never returns adverts from before the current target was pinned.
 * Backed by a 16-entry ring: drain at least every ~16 adverts or the oldest are dropped. */
int nocsif_ble_hunt_drain(uint32_t *cursor, nocsif_ble_hunt_sample_t *out, int max);

/* Label of the pinned target (name or address), and the BLE-menu row tag. */
const char *nocsif_ble_hunt_target_str(void);
const char *nocsif_ble_hunt_tag_str(void);

/* ---- advert PCAP export (M7-P4·3): record adverts to microSD ------------------------ *
 * While the observer scans, writes every received advertisement to
 * /sd/nocsif/ble/adv-NNN.pcap as a Bluetooth LE link-layer frame with a pseudo-header
 * (LINKTYPE_BLUETOOTH_LE_LL_WITH_PHDR = 256), so the file opens natively in Wireshark with
 * address, RSSI, and the parsed AD structures intact. Receive-side only; the card is retrieved
 * over USB File Share. Fidelity note: since the observer hands us the already-assembled adv
 * report rather than the raw over-the-air bits, the channel is recorded as nominal and the CRC is
 * left unchecked. */
void nocsif_ble_request_pcap(bool on);      /* arms / stops recording (idempotent)              */
bool     nocsif_ble_pcap_active(void);      /* true while a file is open and capturing           */
uint32_t nocsif_ble_pcap_frames(void);      /* adverts written this session                      */
uint32_t nocsif_ble_pcap_bytes(void);       /* bytes written, including headers                  */
uint32_t nocsif_ble_pcap_dropped(void);     /* adverts dropped because the ring was full          */
const char *nocsif_ble_pcap_path(void);     /* current/last file path ("" until first record)    */
const char *nocsif_ble_pcap_status_str(void);  /* "rec" / "off" / "no card" / "file share" / "err" */
const char *nocsif_ble_pcap_tag_str(void);     /* BLE-menu row tag                               */

/* ---- Drone Detection (M7-P4·4): OpenDroneID / ASTM F3411 Remote ID reception -------- *
 * A compliant drone publicly broadcasts a Remote ID — its own identity and position, plus the
 * operator (pilot) position. Over Bluetooth it rides a Service Data AD (UUID 0xFFFA); a
 * BT4-legacy advert carries one 25-byte ODID message at a time, cycling through identity /
 * location / operator, which are accumulated here per drone. Receive-side airspace awareness
 * only — no transmit, no interaction. */
typedef struct {
    uint8_t  addr[6];
    int8_t   rssi;
    uint32_t age_ms;             /* time since last heard                               */
    uint16_t msgs;               /* ODID messages parsed from this drone                */
    /* Basic ID */
    bool     has_basic;
    uint8_t  id_type;            /* 1=serial 2=CAA reg 3=UTM(UUID) 4=session            */
    uint8_t  ua_type;            /* UA category (nocsif_ble_ua_type_str)                */
    char     uas_id[21];         /* UAS ID (serial / registration), ASCII               */
    /* Location / Vector — the drone's own position + motion */
    bool     has_loc;
    int32_t  lat_e7, lon_e7;     /* deg * 1e7                                           */
    int16_t  alt_m;              /* geodetic altitude, m                                */
    uint16_t speed_x10;          /* ground speed, m/s * 10                              */
    uint16_t track_deg;          /* course over ground, 0-359                           */
    /* System — the operator (pilot) position */
    bool     has_operator_loc;
    int32_t  op_lat_e7, op_lon_e7;
    /* Operator ID */
    bool     has_operator_id;
    char     operator_id[21];
} nocsif_ble_drone_t;

int  nocsif_ble_drone_count(void);
bool nocsif_ble_drone_get(int i, nocsif_ble_drone_t *out);   /* snapshot by index; false if none exists */
uint32_t nocsif_ble_drone_gen(void);
const char *nocsif_ble_drone_tag_str(void);                  /* BLE-menu row tag (drone count)   */
const char *nocsif_ble_ua_type_str(uint8_t ua_type);         /* "Multirotor" etc.                */
/* Background alert check: the first drone in range for >= min_present_ms that has not yet alerted —
 * marks it (one alert per drone), fills a label + its address + address type. Drives the optional
 * "drone nearby" background alert; the address+type let a tapped alert open the device-detail page
 * (the drone also lives in the scan table). LVGL-task-safe. `atype_out` may be NULL. */
bool nocsif_ble_drone_nearby(uint32_t min_present_ms, char *label, size_t len, uint8_t addr_out[6],
                             uint8_t *atype_out);

/* ============================ Phone Notifications (M7, ANCS, PERIPHERAL role) ============= *
 * Mirrors the phone's notifications over Apple's Notification Center Service. The watch
 * advertises as a connectable peripheral soliciting ANCS; the phone connects and bonds (paired
 * once from iOS Bluetooth settings — the bond persists in NVS) and exposes ANCS; the watch, now
 * the GATT client, subscribes to the Notification Source and Data Source characteristics and
 * fetches each notification's app / title / message. Receive-only in this phase (no dismiss or
 * actions). Foreground-only: the single radio is held while the screen is open (like GATT
 * explore), so notifications only mirror while the notifications screen is on-screen. */
typedef enum {
    NOCSIF_ANCS_IDLE = 0,       /* not started                                     */
    NOCSIF_ANCS_ADVERTISING,    /* waiting for the phone to connect                */
    NOCSIF_ANCS_CONNECTED,      /* linked; pairing + discovering ANCS               */
    NOCSIF_ANCS_READY,          /* subscribed; mirroring notifications              */
    NOCSIF_ANCS_FAILED,         /* pairing / discovery failed                       */
    NOCSIF_ANCS_LINKED,         /* bonded + linked, but the host has no ANCS (an Android phone, a
                                 * computer, or an iPhone not sharing notifications): controllers and
                                 * media keys work, nothing to mirror. Not a failure.                   */
} nocsif_ble_ancs_state_t;

typedef struct {
    uint32_t uid;               /* ANCS NotificationUID                            */
    uint8_t  category;          /* ANCS CategoryID (nocsif_ble_ancs_category_str)   */
    uint32_t age_ms;            /* time since received                             */
    bool     have_attrs;        /* app / title / message fetched from Data Source    */
    char     app[28];           /* app identifier (bundle id)                       */
    char     title[40];
    char     message[100];
} nocsif_ble_ancs_notif_t;

void nocsif_ble_ancs_request_start(void);   /* enters notifications mode (advertise + bond + mirror) */
void nocsif_ble_ancs_request_forget(void);  /* erases the bond (unpairs the phone)                  */
nocsif_ble_ancs_state_t nocsif_ble_ancs_state(void);
const char *nocsif_ble_ancs_status_str(void);
int  nocsif_ble_ancs_count(void);
bool nocsif_ble_ancs_get(int i, nocsif_ble_ancs_notif_t *out);   /* newest first */
uint32_t nocsif_ble_ancs_gen(void);
const char *nocsif_ble_ancs_category_str(uint8_t cat);           /* "Message" / "Email" / …        */
const char *nocsif_ble_ancs_tag_str(void);                       /* BLE-menu row tag               */

/* ============================ Media remote (M7, AMS) ====================================== *
 * Apple Media Service — the media-control sibling of ANCS, discovered on the SAME bonded phone
 * link (whichever screen first brings the link up gets both). The watch reads now-playing
 * information over Entity Update and drives playback over Remote Command. Rides the ANCS bond;
 * no separate pairing is needed. */
typedef struct {
    bool     connected;         /* AMS discovered + subscribed on the phone link   */
    bool     playing;           /* PlaybackInfo state == Playing                    */
    int      volume_pct;        /* 0..100, or -1 if unknown                         */
    char     title[64];         /* now-playing track title                          */
    char     artist[48];        /* now-playing artist                               */
    uint32_t gen;               /* bumps on any change (poll to refresh the UI)     */
} nocsif_ble_ams_t;

/* AMS Remote Command ids (pass to nocsif_ble_ams_cmd). */
#define NOCSIF_AMS_CMD_PLAY     0
#define NOCSIF_AMS_CMD_PAUSE    1
#define NOCSIF_AMS_CMD_TOGGLE   2   /* play/pause toggle */
#define NOCSIF_AMS_CMD_NEXT     3
#define NOCSIF_AMS_CMD_PREV     4
#define NOCSIF_AMS_CMD_VOL_UP   5
#define NOCSIF_AMS_CMD_VOL_DN   6

void        nocsif_ble_ams_cmd(int cmd_id);        /* sends a Remote Command (NOCSIF_AMS_CMD_*)     */
void        nocsif_ble_ams_set_volume(int pct);    /* steps the phone volume toward pct (0..100)    */
bool        nocsif_ble_ams_get(nocsif_ble_ams_t *out);   /* now-playing snapshot (LVGL-task-safe)   */
uint32_t    nocsif_ble_ams_gen(void);              /* change counter                                */
const char *nocsif_ble_ams_tag_str(void);          /* BLE-menu row tag ("—" / "playing" / "paused") */

/* Phone media button (NOCSIF_AMS_CMD_PLAY..VOL_DN) for whatever is linked: Apple Media Service when the
 * phone offers it (iPhone), else the standard HID Consumer media keys on the same link (Android phones and
 * computers take those natively). Never both, so no host gets a double action. LVGL-task-safe. */
void        nocsif_ble_media_cmd(int cmd_id);

/* ============================ Phone companion hub (M7, "Connect Phone" screen) ============= *
 * Lifecycle + persistence around the ONE bonded iOS link (ANCS notifications + AMS media ride it). The
 * watch is the BLE *peripheral*: "connect" means advertise soliciting ANCS so a bonded iPhone reconnects
 * (open re-arm — whichever saved phone is nearest, no directed advertising). A persisted "Bluetooth"
 * master governs whether the phone link auto-connects at all (boot + in-range); it does NOT gate the BLE
 * recon screens (scan / GATT / advertise / HID), which stay lazy. Up to NOCSIF_BLE_PHONE_MAX phones are
 * remembered (bond store holds MAX_BONDS); one live link at a time (MAX_CONNECTIONS=1). All getters are
 * LVGL-task-safe (RAM-cached; no stack I/O); the setters post to the worker. */
#define NOCSIF_BLE_PHONE_MAX 5      /* saved hosts we track metadata for (an iPhone + an Android phone +
                                     * computers; the bond store itself holds BT_NIMBLE_MAX_BONDS = 8) */

/* What the live link (or a saved host) is. Decides the per-link HID Report Map: a phone (iPhone or Android)
 * reads a map WITHOUT the keyboard collection unless keyboard mode (Controllers) is on, so the phone keeps
 * its own on-screen keyboard; anything else always reads the full map, exactly as before. */
typedef enum {
    NOCSIF_BLE_HOST_NONE = 0,   /* nothing linked                                                     */
    NOCSIF_BLE_HOST_OTHER,      /* a computer or an unrecognised host: always gets the keyboard        */
    NOCSIF_BLE_HOST_IPHONE,     /* an Apple handset (ANCS found on it)                                  */
    NOCSIF_BLE_HOST_ANDROID,    /* an Android phone/tablet (name/appearance match, or set by the user)  */
} nocsif_ble_host_kind_t;

/* Kind of the live link (NONE if nothing is linked). LVGL-task-safe. */
nocsif_ble_host_kind_t nocsif_ble_link_host_kind(void);
/* "iPhone" / "Android phone" / "computer" / "" — a short label for a kind. */
const char *nocsif_ble_host_kind_str(nocsif_ble_host_kind_t k);
/* User override from Saved devices for a non-Apple host: true = treat it as a phone (Android rule: keyboard
 * only in Controllers), false = a computer (always the keyboard). Applies live if it is the linked host.
 * Non-blocking (the NVS write runs on the BLE worker). */
void nocsif_ble_host_set_phone(const uint8_t addr[6], bool phone);
/* True while the linked phone is re-reading the HID map after a keyboard-mode change (controllers wait). */
bool nocsif_ble_hid_map_switching(void);
/* One-line JSON fragment (no braces) describing the phone link + remembered handsets, for the USB bridge
 * `ble` command. Returns the length written. LVGL/bridge-task-safe (RAM only). */
int  nocsif_ble_diag_json(char *buf, size_t n);

/* Bluetooth master (persisted, default ON). OFF releases the phone link + hands the radio back to WiFi
 * and disarms auto-connect; ON arms it (advertise + reconnect + boot-connect). */
bool nocsif_ble_bt_enabled(void);
void nocsif_ble_bt_set_enabled(bool on);

/* DEPRECATED — always returns false. The controller is reserved at boot and held resident for the
 * whole session, so turning Bluetooth on at runtime is an instant logical re-enable that never
 * needs a restart. Kept only so old call sites still link; the "restart the watch" UX is gone. */
bool nocsif_ble_needs_restart(void);

/* Manually (re)connects/drops the phone link. Connect turns the master switch ON if needed, then
 * advertises so the nearest saved phone reconnects. Disconnect terminates the current link (with
 * the master still ON, the disconnect handler re-advertises, so it reconnects once back in
 * range). Non-blocking. */
void nocsif_ble_phone_connect(void);
void nocsif_ble_phone_disconnect(void);

/* Boot hook (called from main.c): if the master switch is on and at least one phone is
 * remembered, arms + advertises so the last phone reconnects without the screen ever being
 * opened. Non-blocking; a no-op in safe mode or with the master off. */
void nocsif_ble_phone_boot_autostart(void);

/* Boot hook, called BEFORE nocsif_wifi_init(): claims the BT controller's ~30 KB contiguous
 * internal-DMA block while the heap is still unfragmented. Once WiFi has initialized, the largest
 * free hole stays around 27 KB no matter how much total memory is free, so BLE must come up FIRST
 * or not at all. Blocks for up to ~4 s (the ordering is the point). A no-op when the Bluetooth
 * master is off or in safe mode. */
void nocsif_ble_boot_reserve(void);

/* Travel Router boot with Bluetooth off: skip the reserve and leave the block to Wi-Fi (gateway buffer set).
 * Bluetooth then needs a restart to come on (nocsif_ble_needs_restart). Call instead of the reserve. */
void nocsif_ble_boot_skip_reserve(void);

/* True once nocsif_ble_boot_reserve has executed (the reserve step ran before WiFi). wifi.c bring_up
 * asserts this so a future init-order regression that brings WiFi up first is caught with a loud log. */
bool nocsif_ble_boot_reserve_ran(void);

/* Phone-notifications gate (persisted, default ON). OFF keeps the link and media working but
 * stops mirroring notifications (skips or unsubscribes the ANCS Notification Source). Applies
 * live while connected. */
bool nocsif_ble_notif_enabled(void);
void nocsif_ble_notif_set_enabled(bool on);


/* ---- saved phones (bonded peers + our recency / name metadata) ---------------------- */
typedef struct {
    uint8_t  addr[6];      /* identity address (as stored in the bond)                  */
    uint8_t  addr_type;    /* identity address type (0 public / 1 random)               */
    char     name[32];     /* friendly label (phone GAP name, best-effort) or "Phone …" */
    uint32_t seq;          /* recency rank (higher = more recently connected)           */
    bool     connected;    /* this peer is the live link right now                      */
    uint8_t  kind;         /* nocsif_ble_host_kind_t (OTHER unless known as a phone)      */
} nocsif_ble_phone_t;

/* Count of remembered phones (0..NOCSIF_BLE_PHONE_MAX). Doesn't need the radio stack up (reads
 * our own NVS metadata), so main.c can gate the boot auto-connect on it. */
int  nocsif_ble_phone_count(void);
/* Copies the i-th saved phone (0..count-1), ordered MOST-RECENT FIRST. Returns false if out of range. */
bool nocsif_ble_phone_get(int i, nocsif_ble_phone_t *out);
/* Forgets one phone: deletes its bond and our metadata, and drops the live link if it's this peer. */
void nocsif_ble_phone_forget(const uint8_t addr[6], uint8_t addr_type);

/* saved HID hosts (keyboards/computers bonded to the watch's HID keyboard) */
#define NOCSIF_BLE_HIDBOND_MAX 4
int  nocsif_ble_hid_saved_count(void);
bool nocsif_ble_hid_saved_get(int i, nocsif_ble_phone_t *out);   /* most-recent first */
void nocsif_ble_hid_saved_forget(const uint8_t addr[6], uint8_t addr_type);

/* ============================ GATT explore (M7-P2, CENTRAL role) ============================ *
 * Connects to one nearby device (chosen from the scan table) and walks its attribute database:
 * discovers every service, then the characteristics under each, then reads a value on request.
 * All NimBLE GATT-client work runs on the worker and host tasks; the LVGL side only *requests*
 * (connect / disconnect / read) and reads the flattened, lock-free snapshot below. This is
 * read-only exploration — the same discovery a phone's Bluetooth settings screen performs. Scope
 * it to devices you're authorized to test.
 *
 * The single-radio rule from P1 still holds: the GATT screen brings NimBLE up (releasing WiFi)
 * through the same request path, connects, explores, and hands the radio back on exit. */

/* Where the GATT screen currently sits in the connect->explore lifecycle. */
typedef enum {
    NOCSIF_BLE_GATT_IDLE = 0,     /* not connected — the device-pick list is live                */
    NOCSIF_BLE_GATT_CONNECTING,   /* central link establishment in progress                      */
    NOCSIF_BLE_GATT_DISCOVERING,  /* connected; discovering services + characteristics           */
    NOCSIF_BLE_GATT_READY,        /* connected; discovery complete — the tree is browsable       */
    NOCSIF_BLE_GATT_DISCONNECTING,/* tearing the link down                                       */
} nocsif_ble_gatt_state_t;

/* One row of the flattened GATT view — either a service header or a characteristic under it. The
 * UI renders these top-to-bottom, each service immediately followed by its characteristics. */
typedef struct {
    bool     is_service;    /* true = service header; false = characteristic                      */
    uint8_t  svc_index;     /* owning service (0-based) — the same value on the header and its chrs */
    uint16_t handle;        /* service start-handle, or characteristic value-handle              */
    uint8_t  props;         /* characteristic properties bitfield (0 on a service header)         */
    bool     readable;      /* props includes READ, so "tap to read" applies                     */
    bool     writable;      /* props includes WRITE or WRITE-without-response                    */
    bool     notifiable;    /* props includes NOTIFY or INDICATE                                 */
    char     uuid[40];      /* formatted UUID ("0x180F" for 16-bit, full string for 128-bit)     */
    char     label[28];     /* well-known SIG name, or "" if not in the table                    */
    bool     has_value;     /* a read has completed for this characteristic                      */
    char     value[48];     /* formatted last-read value (decoded, else hex + printable ASCII)   */
} nocsif_ble_gatt_item_t;

/* Connects to scan-table device `dev_idx` (0..nocsif_ble_dev_count()-1) and explores its GATT
 * server. Cancels discovery and starts a central connection; non-blocking (the worker does the
 * actual work). */
void nocsif_ble_gatt_connect(int dev_idx);

/* Terminates the GATT connection and returns to the device-pick list, resuming discovery. Non-blocking. */
void nocsif_ble_gatt_disconnect(void);

/* Requests a read of the characteristic value at flattened item `idx`. A no-op if `idx` isn't a
 * readable characteristic. The value lands in that item's `value` field, flipping has_value true. */
void nocsif_ble_gatt_read(int idx);

/* Current lifecycle state, plus compact strings for the screen header and the connected peer's label. */
nocsif_ble_gatt_state_t nocsif_ble_gatt_state(void);
const char *nocsif_ble_gatt_state_str(void);
const char *nocsif_ble_gatt_target_str(void);

/* Flattened GATT view (services interleaved with their characteristics). Lock-free for the reader. */
int  nocsif_ble_gatt_item_count(void);
/* Bumps on any STRUCTURAL change — a service/characteristic appearing, a read completing, a
 * connect/disconnect — so the list screen refreshes only when the view actually changed. */
uint32_t nocsif_ble_gatt_gen(void);
/* Copies flattened item `idx` into `out` (short spinlock). Returns false if `idx` is out of range. */
bool nocsif_ble_gatt_item_get(int idx, nocsif_ble_gatt_item_t *out);

/* Compact live tag for the BLE-menu "GATT Explore" row ("connect" / "linking" / "N services" / "—"). */
const char *nocsif_ble_gatt_tag_str(void);

/* Best-effort short name for a well-known 16-bit SIG UUID (service or characteristic), or "" when
 * it isn't in the table (an unknown UUID just shows its raw value in the UI). */
const char *nocsif_ble_gatt_uuid_name(uint16_t uuid16);

/* ============================ Advertise / Beacon (M7-P3, BROADCASTER role) ============================ *
 * Transmits a non-connectable BLE advertisement — the watch itself becomes a beacon other
 * scanners can see. Two formats: a plain NAMED advertisement (a chosen local name, visible in any
 * BLE scanner or phone) and Apple's iBeacon (a fixed NocSif proximity UUID plus major/minor,
 * detectable by iBeacon apps). This is the first BLE *transmitting* operation — the same kind of
 * broadcast a fitness tag or store beacon emits. Scope it to your own space. Brings NimBLE up
 * (releasing WiFi) on start, the same way the scan path does (single radio). */

typedef enum {
    NOCSIF_BLE_ADV_CUSTOM = 0,   /* named non-connectable advertisement (the chosen local name)   */
    NOCSIF_BLE_ADV_IBEACON,      /* Apple iBeacon (fixed NocSif UUID + major/minor)               */
} nocsif_ble_adv_mode_t;

/* Starts/stops broadcasting with the current config. Start brings NimBLE up on first use
 * (releasing WiFi); non-blocking (the worker does the actual work). */
void nocsif_ble_adv_start(void);
void nocsif_ble_adv_stop(void);
bool nocsif_ble_adv_active(void);
/* True during the bring-up window (releasing WiFi + initializing NimBLE), before the advert
 * actually begins transmitting. */
bool nocsif_ble_adv_starting(void);

/* Config (persisted to NVS; applied the next time Start is pressed — change it, then Start). */
nocsif_ble_adv_mode_t nocsif_ble_adv_mode(void);
void        nocsif_ble_adv_set_mode(nocsif_ble_adv_mode_t mode);
const char *nocsif_ble_adv_name(void);              /* advertised local name (Custom mode)          */
void        nocsif_ble_adv_set_name(const char *name);

const char *nocsif_ble_adv_mode_str(void);          /* "named" / "iBeacon"                          */
const char *nocsif_ble_adv_status_str(void);        /* screen header                                */
const char *nocsif_ble_adv_tag_str(void);           /* BLE-menu "Advertise / Beacon" row tag        */

/* Advertisement Resilience Test (broadcaster, authorized bench): broadcast device pop-up adverts (Apple/Google/Samsung/MS) to assess how an owned/authorized target handles them; gated by a confirmation, a cadence floor and a bounded auto-stop — never for bystander devices. */
typedef enum {
    NOCSIF_BLE_RT_LOW = 0,      /* gentle cadence                                                         */
    NOCSIF_BLE_RT_MED,
    NOCSIF_BLE_RT_HIGH,         /* fastest cadence (floored — a bench tool, not saturation)               */
} nocsif_ble_rt_intensity_t;

/* Start / stop */
void nocsif_ble_restest_start(void);
void nocsif_ble_restest_stop(void);
bool nocsif_ble_restest_active(void);

/* Duration bounds (seconds) — the auto-stop cap is a keypad-entered number, clamped to this bench range. */
#define NOCSIF_BLE_RT_DUR_MIN_S 5
#define NOCSIF_BLE_RT_DUR_MAX_S 300

/* Config (persisted; applied on the next start). Duration is clamped to [MIN,MAX] seconds. */
bool        nocsif_ble_restest_connect(void);       /* "Connect to watch": pop-ups become connectable */
void        nocsif_ble_restest_set_connect(bool on);
nocsif_ble_rt_intensity_t nocsif_ble_restest_intensity(void);
void nocsif_ble_restest_set_intensity(nocsif_ble_rt_intensity_t i);
int  nocsif_ble_restest_duration_s(void);
void nocsif_ble_restest_set_duration_s(int s);   /* clamped to [NOCSIF_BLE_RT_DUR_MIN_S, _MAX_S] */

/* Live readouts (LVGL-task-safe). */
uint32_t    nocsif_ble_restest_emitted(void);       /* advert reconfigures this run                  */
int         nocsif_ble_restest_remaining_s(void);   /* countdown to auto-stop (0 when idle)          */
const char *nocsif_ble_restest_intensity_str(void); /* "low" / "medium" / "high"                     */
const char *nocsif_ble_restest_variant_str(void);   /* current variant label (e.g. "length overrun") */
const char *nocsif_ble_restest_status_str(void);    /* screen header                                 */
const char *nocsif_ble_restest_tag_str(void);       /* BLE-menu row tag                              */

/* ============================ BLE HID keyboard (M7, PERIPHERAL + GATT server) ============== *
 * Turns the watch into a Bluetooth keyboard (HID-over-GATT / HOGP): it advertises with the
 * keyboard appearance and HID service, a host (PC / Mac / phone) pairs and bonds (Just Works),
 * and the watch types by notifying 8-byte boot-keyboard reports — the wireless counterpart to the
 * M4 USB DuckyScript. The same DuckyScript engine (ducky.c plus the hid_kbd keymap) is reused
 * unchanged over a BLE transport sink instead.
 *
 * Single-radio and single-connection rule: MAX_CONNECTIONS=1, so the keyboard link is mutually
 * exclusive with the phone-companion (ANCS/AMS) link and with WiFi. Entering keyboard mode drops
 * the phone link and takes the radio; leaving the screen hands it back to WiFi. This is the
 * device's first GATT *server* role (ANCS/AMS make the watch a GATT client instead). Scope it to
 * hosts you own. */
typedef enum {
    NOCSIF_HID_IDLE = 0,       /* not started                                     */
    NOCSIF_HID_ADVERTISING,    /* advertising as a keyboard, waiting for a host    */
    NOCSIF_HID_CONNECTED,      /* linked; pairing / subscribing                    */
    NOCSIF_HID_READY,          /* bonded + subscribed — typing works              */
    NOCSIF_HID_FAILED,         /* pairing failed                                   */
} nocsif_ble_hid_state_t;

/* Enters keyboard mode: releases the phone link and WiFi, then advertises as a BLE keyboard.
 * Non-blocking (the worker does the bring-up). Gated on reliability safe mode. */
void nocsif_ble_hid_request_start(void);

nocsif_ble_hid_state_t nocsif_ble_hid_state(void);

/* True once a host is connected, bonded (encrypted), and subscribed to the input report — meaning
 * a keystroke sent right now would actually be delivered. The typing engine (the BLE HID sink)
 * polls this. */
bool nocsif_ble_hid_ready(void);

/* True while a Controllers screen is open (unified bond) */
bool nocsif_ble_controllers_active(void);

/* Notify one 8-byte boot-keyboard report ([modifier, 0, k1..k6]) to the subscribed host */
void nocsif_ble_hid_send_report(const uint8_t report[8]);

const char *nocsif_ble_hid_status_str(void);   /* screen header                                    */
const char *nocsif_ble_hid_tag_str(void);      /* BLE-menu "BLE Keyboard" row tag                  */

/* Controllers (composite HID: mouse / media / keys) */

/* Mouse button bits (for nocsif_ble_hid_mouse `buttons`). */
#define NOCSIF_HID_MOUSE_LEFT   0x01
#define NOCSIF_HID_MOUSE_RIGHT  0x02
#define NOCSIF_HID_MOUSE_MIDDLE 0x04

/* Consumer (media) usage IDs — USB HID Consumer Page (pass to nocsif_ble_hid_consumer). */
#define NOCSIF_HID_CC_PLAY_PAUSE 0x00CD
#define NOCSIF_HID_CC_SCAN_NEXT  0x00B5
#define NOCSIF_HID_CC_SCAN_PREV  0x00B6
#define NOCSIF_HID_CC_STOP       0x00B7
#define NOCSIF_HID_CC_MUTE       0x00E2
#define NOCSIF_HID_CC_VOL_UP     0x00E9
#define NOCSIF_HID_CC_VOL_DOWN   0x00EA
/* iOS on-screen-keyboard coexistence: AL Keyboard Layout (Consumer Page 0x01AE) */
#define NOCSIF_HID_CC_KBD_LAYOUT 0x01AE

/* Tap one keyboard keycode with a modifier mask (press + release) — the Keynote / Numpad controllers */
void nocsif_ble_hid_key(uint8_t modifier, uint8_t keycode);
/* Mouse: button bitmap (NOCSIF_HID_MOUSE_*) + relative dx/dy + wheel. */
void nocsif_ble_hid_mouse(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel);
/* Consumer/media tap (press + release) — pass a NOCSIF_HID_CC_* usage. */
void nocsif_ble_hid_consumer(uint16_t usage);

/* Manually toggle the iPhone's on-screen keyboard while the watch stays a connected HID keyboard, by
 * sending the AL Keyboard Layout usage (0x01AE) — the accessory-side equivalent of a real Bluetooth
 * keyboard's show-keyboard key. The unified companion+HID bond makes iOS treat the watch as a hardware
 * keyboard and hide its software one; the firmware nudges it back automatically once per link (when both
 * HID and ANCS are up on an Apple host), so this is the FALLBACK re-trigger for the rare drift — there is
 * no persisted on/off state. Sent whenever a HID link is up (the control lives on the phone-companion
 * screen); it also cancels a pending auto-nudge for this link. Returns true if the toggle was sent.
 * An Android phone has no such toggle: there the same "Show phone keyboard" action re-sends the HID-map
 * switch (and re-tries it on a phone that earlier kept its pairing-time map). A computer: no-op, false.
 * UI-task safe (NimBLE's API is internally locked). */
bool nocsif_ble_ios_kbd_toggle(void);

#ifdef __cplusplus
}
#endif
