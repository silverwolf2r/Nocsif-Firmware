/*
 * NocSif — hardnested nonce COLLECTION + Proxmark3 nonce-file serialization (NFC TL5, collect half).
 *
 * The ON-WATCH half of a Meijer–Verdult "hardnested" (ciphertext-only) recovery against a HARDENED
 * MIFARE Classic card — the kind whose tag nonce is NOT a predictable weak LFSR, so the classic
 * nested attack (mfkey32.c / nocsif_nested_solve) cannot recover its keys. The full hardnested solve
 * is infeasible on the ESP32-S3 (~1.4 GB working set, SIMD bit-slicing, PSRAM-bandwidth bound), so —
 * exactly like a Flipper Zero — the watch only COLLECTS the encrypted nonces here and the owner runs
 * the recovery off-watch on a PC / Proxmark3. NO cracking happens on the watch.
 *
 * This module is pure data + serialization: given a stream of captured (encrypted nonce, raw parity
 * bits) pairs it builds, in PSRAM, a byte-for-byte Proxmark3 "hardnested" nonce file — the same image
 * `hf mf hardnested ... -w` writes and `-r` reads back. The live RF capture loop that drives the
 * nested authentications lives in nfc.cpp (it reuses rfal_mf1's authenticate()/authenticateNested());
 * it feeds each nonce here. NO CRYPTO1 cipher math is touched.
 *
 * Proxmark3 on-disk format (RfidResearchGroup/proxmark3, client/src/cmdhfmfhard.c acquire_nonces() +
 * read_nonce_file(); cross-checked against Next-Flip/Momentum mf_classic_poller.c). Verified 2026-12.
 *   Header (6 bytes):  cuid[4] big-endian (num_to_bytes) · trgBlockNo[1] · trgKeyType[1] (0=A,1=B)
 *   Records (9 bytes each, one per NONCE PAIR):
 *       nt_enc1[4] big-endian · nt_enc2[4] big-endian · par_enc[1]
 *     par_enc high nibble = parity of nt_enc1, low nibble = parity of nt_enc2. Within a nibble, the 4
 *     encrypted parity bits are ordered MSB-first per nonce byte: bit3 = parity of the nonce's most-
 *     significant byte (bits 31..24) … bit0 = parity of its least-significant byte (read side:
 *     verify_key() tests (par_enc >> byte_pos) against (nonce_enc >> 8*byte_pos)). The stored bits are
 *     the RAW over-the-air (encrypted) parity bits — never recomputed here.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_HARDNESTED_HEADER_LEN 6U   /* cuid[4] + trgBlock[1] + trgKeyType[1]               */
#define NOCSIF_HARDNESTED_RECORD_LEN 9U   /* nt_enc1[4] + nt_enc2[4] + par_enc[1]  (one pair)     */

/* Upper bound on requested nonces (even). 65534 nonces -> ~288 KB PSRAM file; well within budget and
 * far above what any hardnested solve needs (~1.5k–50k typical). */
#define NOCSIF_HARDNESTED_MAX_NONCES 65534U

/* Collector / serializer state. The serialized Proxmark3 file is built incrementally into `buf`
 * (PSRAM): the 6-byte header is written by init(), then each completed nonce pair appends a 9-byte
 * record. A trailing odd nonce is held in `pending` and dropped at the end (pm3 reads nonces in pairs,
 * num_sampled_nonces &= ~1), so the file always ends on a whole record. */
typedef struct {
    uint8_t  *buf;          /* PSRAM image: header + complete records (NULL until init)            */
    size_t    cap;          /* bytes allocated for buf                                             */
    size_t    len;          /* bytes written so far (header + complete records)                    */
    uint32_t  target;       /* requested (even) nonce count                                        */
    uint32_t  count;        /* nonces accepted so far                                              */
    bool      have_pending; /* one nonce buffered, awaiting its pair                               */
    uint32_t  pend_nt_enc;  /* pending nonce (big-endian u32 as sent by the card)                  */
    uint8_t   pend_par;     /* pending nonce's 4-bit encrypted-parity nibble                       */
} nocsif_hardnested_t;

/* Pack the 4 RAW encrypted parity bits (par[i] = parity of encrypted nonce byte i, i=0 the MSB byte,
 * exactly as rfal_mf1 authenticateNested() returns them) into the Proxmark3 nibble:
 *   bit3=par[0] (MSB byte) · bit2=par[1] · bit1=par[2] · bit0=par[3] (LSB byte). */
uint8_t nocsif_hardnested_par_nibble(const uint8_t par[4]);

/* Allocate the PSRAM file buffer sized for `count` nonces and write the Proxmark3 header. `count` is
 * rounded down to even and clamped to [2, NOCSIF_HARDNESTED_MAX_NONCES]. `uid` is the 4-byte card UID
 * as a u32 (byte0<<24..byte3), `trg_block` the target block, `trg_keytype` 0=KeyA / 1=KeyB. Any prior
 * buffer in `c` is freed first. Returns false on OOM (buf left NULL). */
bool nocsif_hardnested_init(nocsif_hardnested_t *c, uint32_t uid,
                            uint8_t trg_block, uint8_t trg_keytype, uint32_t count);

/* Append one captured encrypted nonce `nt_enc` (big-endian u32 as sent) with its 4 raw parity bits.
 * Buffers nonces into pairs, appending a 9-byte record every two. Nonces past `target` are ignored.
 * Returns the running accepted-nonce count. Safe to call with c->buf == NULL (returns 0). */
uint32_t nocsif_hardnested_add(nocsif_hardnested_t *c, uint32_t nt_enc, const uint8_t par[4]);

/* The serialized Proxmark3 file image (header + complete records). On return *len is the byte length
 * (NOCSIF_HARDNESTED_HEADER_LEN + (count/2)*NOCSIF_HARDNESTED_RECORD_LEN). Valid from init() onward; it
 * grows as add() is called. Returns NULL (and *len=0) before init(). The buffer is owned by `c`. */
const uint8_t *nocsif_hardnested_blob(const nocsif_hardnested_t *c, size_t *len);

/* Free the PSRAM buffer and reset the collector. Idempotent. */
void nocsif_hardnested_free(nocsif_hardnested_t *c);

/* Byte-exact self-test: builds a small file from known nonces/parity and parses it back with the exact
 * Proxmark3 read_nonce_file() semantics (6-byte big-endian header, 9-byte pair records, par>>4 / par&0xf),
 * asserting every field round-trips. No hardware. Returns true on PASS. Also host-buildable
 * (-DHARDNESTED_HOST_TEST) so the on-disk format is validated off-target. */
bool nocsif_hardnested_selftest(void);

#ifdef __cplusplus
}
#endif
