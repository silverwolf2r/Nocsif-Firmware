/*
 * NocSif — Meshtastic protocol layer: packets, channels, names and the message list. No radio in here.
 *
 * lora.cpp owns the SX1262 and calls nocsif_mt_rx() with each received frame and nocsif_mt_tx_next() for the
 * next one to send. The UI and the USB bridge read the message list and queue texts. Interoperates with the
 * Meshtastic firmware (2.x) for channel text messages and node names:
 *
 *   on air   16-byte header (to, from, id, flags, channel hash, next hop, relay node; little-endian), then a
 *            protobuf `Data` message encrypted with AES-CTR. Nonce = packet id (64 bit) + sender (32 bit) + block
 *            counter (32 bit).
 *   channel  the header carries only a 1-byte hash of name + key, so a receiver tries each channel it knows with
 *            that hash. Channel 0 here is the public one (the preset's name + the published default key: anyone
 *            can read it), channel 1 an optional private one (own name + key).
 *
 * PASSIVE: nothing is sent unless the user sends a text. The node never forwards other nodes' packets (the
 * "client mute" role) and never answers on its own. This node's name goes out ahead of a text, at most every
 * 3 hours per channel.
 *
 * Not done: direct messages with public-key encryption (counted as "sealed"), forwarding, positions, telemetry.
 * All state is one PSRAM block; the message list is RAM only. Every call is task-safe (short spinlock).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_MT_HDR_LEN    16
#define NOCSIF_MT_FRAME_MAX  255
#define NOCSIF_MT_TEXT_MAX   200          /* what this watch sends at most (the protocol allows 233) */
#define NOCSIF_MT_TEXT_RX    233          /* what it can receive */
#define NOCSIF_MT_MSGS       24           /* message list depth (newest win) */
#define NOCSIF_MT_BROADCAST  0xFFFFFFFFu
#define NOCSIF_MT_SYNC_WORD  0x2B
#define NOCSIF_MT_PREAMBLE   16
#define NOCSIF_MT_NAME_MAX   11           /* channel name, characters */

/* ---- radio presets (US 902-928 MHz) ---- */
#define NOCSIF_MT_PRESETS    9
typedef struct { const char *name; float bw_khz; uint8_t sf, cr; } nocsif_mt_preset_t;
const nocsif_mt_preset_t *nocsif_mt_preset(int i);              /* clamped; 0 = LongFast, the default */
float    nocsif_mt_freq_us(int preset, const char *chan_name);  /* the slot a primary channel of this name uses, MHz */
uint32_t nocsif_mt_airtime_ms(int preset, int frame_len);

/* ---- setup ---- */
typedef struct {
    int  preset;            /* index into the presets */
    int  hops;              /* 0..7: how often others may pass a text on (0 = direct range only) */
    int  dbm;               /* transmit power, -9..22 */
    char priv_name[NOCSIF_MT_NAME_MAX + 1];   /* private channel name; "" = no private channel */
    char priv_key[48];      /* its key, base64 (16 or 32 bytes), as the Meshtastic apps show it */
} nocsif_mt_cfg_t;

/* Take a setup (copied). node = this node's number. False: no memory, or the private key is not valid base64 of
 * 16 or 32 bytes (the public channel still works then). */
bool  nocsif_mt_configure(const nocsif_mt_cfg_t *cfg, uint32_t node);
void  nocsif_mt_cfg_get(nocsif_mt_cfg_t *out);
float nocsif_mt_freq(void);                 /* MHz for the current setup; 0 = not configured */
bool  nocsif_mt_has_private(void);
/* Base64 of 1, 16 or 32 key bytes -> the key (a single byte selects a published default key). Length, 0 = the
 * "no encryption" key, -1 = not valid. */
int   nocsif_mt_key_parse(const char *b64, uint8_t key[32]);
void  nocsif_mt_key_make(char b64[48]);     /* a new random 16-byte key */
/* A key out of words that people can type on two watches: the first 16 bytes of their SHA-256. As good as the words
 * are hard to guess. */
void  nocsif_mt_key_from_words(const char *words, char b64[48]);

/* ---- receive (LoRa worker) ---- */
typedef enum {
    NOCSIF_MT_RX_BAD = 0,   /* not a Meshtastic frame */
    NOCSIF_MT_RX_DUP,       /* a copy of one already seen (another node passed it on) */
    NOCSIF_MT_RX_ECHO,      /* our own text, passed on by another node */
    NOCSIF_MT_RX_SEALED,    /* a channel or a direct message we have no key for */
    NOCSIF_MT_RX_TEXT, NOCSIF_MT_RX_NAME, NOCSIF_MT_RX_OTHER,
} nocsif_mt_rx_t;
nocsif_mt_rx_t nocsif_mt_rx(const uint8_t *frame, int len, int rssi, int snr_x4, int64_t now_us);
void nocsif_mt_rx_crc_error(void);

/* ---- send ---- */
/* Queue a text on channel 0 (public) or 1 (private). Its list number, 0 = refused (empty, no such channel, queue full). */
uint32_t nocsif_mt_send(const char *text, int chan, int64_t now_us);
/* Worker: the next frame that is due -> a handle >= 0 with the frame in out, or -1. Report what became of it. */
int  nocsif_mt_tx_next(uint8_t out[NOCSIF_MT_FRAME_MAX], int *len, int64_t now_us);
void nocsif_mt_tx_result(int handle, bool ok, int64_t now_us);
bool nocsif_mt_tx_pending(void);             /* something waits, now or for its repeat */
bool nocsif_mt_tx_due(int64_t now_us);       /* something should go out now */

/* ---- message list ---- */
typedef enum {
    NOCSIF_MT_RECEIVED = 0,
    NOCSIF_MT_QUEUED,       /* waits for the radio or a free channel */
    NOCSIF_MT_SENT,         /* went out; no other node was heard passing it on */
    NOCSIF_MT_RELAYED,      /* went out and another node passed it on: the mesh has it */
    NOCSIF_MT_FAILED,       /* never went out */
} nocsif_mt_state_t;
typedef struct {
    uint32_t seq;           /* running number, 1 = the first */
    uint32_t from, to, id;
    int64_t  us;            /* esp_timer time */
    int16_t  rssi;          /* dBm; 0 for our own */
    int8_t   snr_x4;
    uint8_t  hops;          /* times it was passed on before we heard it */
    uint8_t  chan;          /* 0 public, 1 private */
    uint8_t  state;         /* nocsif_mt_state_t */
    char     who[26];       /* the sender's name, or !1234abcd */
    char     text[NOCSIF_MT_TEXT_RX + 1];   /* plain ASCII, ready to show */
} nocsif_mt_msg_t;
int      nocsif_mt_msg_count(void);
bool     nocsif_mt_msg_get(int i, nocsif_mt_msg_t *out);        /* 0 = newest */
bool     nocsif_mt_msg_by_seq(uint32_t seq, nocsif_mt_msg_t *out);
uint32_t nocsif_mt_msg_last_seq(void);
void     nocsif_mt_msg_clear(void);
const char *nocsif_mt_state_str(int state);

/* ---- counters (RAM only) ---- */
typedef struct {
    uint32_t rx, crc_bad, bad, dup, sealed, text, names, other;     /* frames received, and what they were */
    uint32_t tx, tx_fail, relayed;
    int      nodes;                      /* names known */
    int64_t  last_us;                    /* the last good frame */
    int      last_rssi, last_snr_x4;
    uint32_t last_from;
} nocsif_mt_stats_t;
void nocsif_mt_stats(nocsif_mt_stats_t *out);

/* Show-able ASCII of a UTF-8 text: curly quotes and dashes become plain ones, anything else that the watch's
 * fonts lack becomes one '?', control characters a space. */
void nocsif_mt_text_clean(char *out, size_t n, const uint8_t *in, size_t len);

#ifdef __cplusplus
}
#endif
