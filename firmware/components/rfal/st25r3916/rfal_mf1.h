#ifndef RFAL_MF1_H
#define RFAL_MF1_H

#include <stddef.h>
#include <stdint.h>

#include "rfal_nfc.h"
#include "rfal_rfst25r3916.h"
#include "st_errno.h"

#define RFAL_MF1_KEY_LEN       6U
#define RFAL_MF1_BLOCK_LEN     16U
#define RFAL_MF1_AUTH_KEY_A    0x60U
#define RFAL_MF1_AUTH_KEY_B    0x61U

typedef struct {
  uint32_t odd;
  uint32_t even;
} rfalMf1CryptoState;

class RfalMf1Class {
  public:
    explicit RfalMf1Class(RfalRfST25R3916Class *reader);

    static bool isNfcaDevice(const rfalNfcDevice *device);
    static bool isLikelyClassic4K(const rfalNfcDevice *device);
    static bool isValidClassicBlock(uint8_t blockNo);
    static uint8_t sectorBlockCount(uint8_t sectorNo);
    static int16_t sectorFirstBlock(uint8_t sectorNo);
    static int16_t blockToSector(uint8_t blockNo);
    static bool isTrailerBlock(uint8_t blockNo);
    static bool getUid32(const rfalNfcDevice *device, uint32_t *uid);
    static void makeTestPattern(const uint8_t *source, uint8_t *pattern, size_t len);

    ReturnCode authenticate(rfalMf1CryptoState *state,
                            const rfalNfcDevice *device,
                            uint8_t blockNo,
                            const uint8_t *key,
                            uint8_t authCmd = RFAL_MF1_AUTH_KEY_A,
                            uint32_t *cardNonce = nullptr);

    ReturnCode readBlock(rfalMf1CryptoState *state, uint8_t blockNo, uint8_t *blockData);
    ReturnCode writeBlock(rfalMf1CryptoState *state, uint8_t blockNo, const uint8_t *blockData);

    /* ---- Nested-attack feasibility primitives (TL1 spike) ------------------------------------
     * A "nested" auth issues the auth command ENCRYPTED under a live crypto session (established by a
     * prior authenticate() to a known-key sector), instead of in the clear. The tag replies with its
     * new nonce encrypted under the TARGET key's keystream. These expose just enough to measure whether
     * the tag's nonce is predictable on this hardware+transceive path (the precondition for a real
     * nested key-recovery); the full crapto1 solver is a later increment gated on that verdict. */

    /* Issue an encrypted auth to blockNo under the live `state` (do NOT re-init it). Returns the tag's
     * encrypted 32-bit nonce and its 4 parity bits RAW (undecrypted — the target key is unknown in a
     * real attack). The reader side of the handshake is intentionally not completed. */
    ReturnCode authenticateNested(rfalMf1CryptoState *state, uint8_t blockNo, uint8_t authCmd,
                                  uint32_t *encNonce, uint8_t parity[4]);

    /* Decrypt a nested nonce when the target key IS known (used by the spike to validate prediction):
     * runs the CRYPTO1 keystream for `key`/`uid` and strips it off `encNonce`. */
    static bool decodeNestedNonce(const uint8_t *key, uint32_t uid, uint32_t encNonce, uint32_t *ntPlain);

    /* If `to` == PRNG-successor(`from`, d) for some d in [0, 65535], return that d; else -1. A valid
     * match means the tag uses the weak 16-bit LFSR nonce generator and our timing caught the step
     * count — i.e. classic nested is viable. */
    static int32_t nonceDistance(uint32_t from, uint32_t to);

    /* Advance the tag's 16-bit nonce PRNG `steps` steps from `from` (the inverse of nonceDistance). The
     * nested recovery predicts a target sector's plaintext nonce = prngSuccessor(anchor_nonce, distance),
     * the distance calibrated from a known sector. */
    static uint32_t prngSuccessor(uint32_t from, uint32_t steps);

    /* ---- W5-E2 — transparent-mode CRYPTO1 RESPONDER (card emulation) -------------------------
     * The card side of the same handshake authenticate()/readBlock() drive as a reader, run in
     * NFC-A LISTEN mode: answer a reader's sector AUTH with a chosen tag nonce, consume the reader's
     * encrypted {nr}{ar}, send the encrypted {at}, then answer its encrypted READs from a staged dump.
     * Reuses the very same (K3-fixed) CRYPTO1 cipher primitives as the reader path — nothing is
     * reimplemented, only the role is inverted. MIFARE Classic forces TRANSPARENT (bit-level, software)
     * framing because CRYPTO1 encrypts the parity bits and the ST25R3916 cannot override parity in its
     * automatic card-emulation engine; so every encrypted reply is built with manual parity and TX'd
     * with PAR_TX_NONE, exactly like the reader's readBlock(). The reply EDGE is placed by the chip's
     * FDT-listen timer (rfalSetFDTListen) in hardware; the firmware only has to load the FIFO inside
     * the ~86.4 µs ISO 14443-3A frame-delay grid. See the honest timing note in rfal_mf1.cpp and the
     * W5-E1 harness (nocsif_nfc_timing_t) for the measured margin on this platform. */

    /* Resolve the 6-byte CRYPTO1 key for a sector + key type (RFAL_MF1_AUTH_KEY_A / _B). Returns false
     * when the key is unknown (the responder then ends the session rather than send a bogus nonce). The
     * caller (nfc.cpp) backs this with the record's K2 key blob and the staged dump's sector trailers. */
    typedef bool (*KeyResolver)(void *user, uint8_t sectorNo, uint8_t authCmd,
                                uint8_t outKey[RFAL_MF1_KEY_LEN]);

    typedef struct {
      uint32_t     uid;            /* emulated card UID, 4-byte MSB-first (matches authenticate())   */
      const uint8_t *image;        /* staged dump: block B at image[B*16 .. B*16+16)                 */
      size_t       imageLen;
      KeyResolver  resolve;        /* sector key lookup (K2 blob first, dump trailer fallback)       */
      void        *resolveUser;
      /* outputs / stats (the honest "what happened" the Emulating screen + PR report off) */
      uint32_t     nt;             /* tag nonce presented this session                               */
      uint8_t      authOk;         /* sector auths the reader completed against our keys             */
      uint8_t      authFail;       /* sector auths attempted with a key we could not match           */
      uint8_t      blocksServed;   /* encrypted READ replies transmitted                             */
      uint16_t     respLatencyUs;  /* firmware AUTH->nonce turnaround (the ISO14443-3 FDT finding)    */
      /* W5-E2c — per-leg FDT diagnostics. The MIFARE Classic AUTH handshake has TWO FDT-critical card
       * replies: the first nonce `nt` (now fixed/pre-derived, so its reply carries no crypto compute)
       * and `{at}` (which depends on the reader's in-exchange `nr` and so CANNOT be pre-computed). These
       * fields say how far the exchange got, pinpointing which reply missed its 86.4 us window. */
      uint16_t     atLatencyUs;    /* {nr}{ar}-received -> {at} ON-AIR (TRANSMIT issued) turnaround.
                                      W5-E2d: on the bare-metal reply path this is the full compute+arm
                                      budget that must fit the 86.4 us FDT grid; on the transceiveBits
                                      fallback the TRANSMIT edge is inside the FSM so it degrades to the
                                      compute-only value (== atComputeUs).                             */
      uint16_t     atComputeUs;    /* W5-E2d: {nr}{ar}-received -> cipher done (compute-only portion)  */
      uint8_t      reachedNrAr;    /* 1 = reader sent {nr}{ar}  => our `nt` landed inside its FDT grid */
      uint8_t      reachedFollow;  /* 1 = reader sent a frame after our {at} => {at} was accepted      */
      uint8_t      atFastPath;     /* W5-E2d: 1 = {at} sent via the bare-metal arm, 0 = transceiveBits */
      uint16_t     atArmUs[6];     /* W5-E2d probe: per-burst us of the {at} bare-metal arm —
                                      [0]=IRQ-clear [1]=CLEAR_FIFO [2]=parity-RMW [3]=NUM_TX
                                      [4]=FIFO-load [5]=TRANSMIT. Diagnostic only; 0 on the fallback. */
    } EmuCtx;

    /* Drive one emulated Classic session, starting from the reader's first (cleartext) AUTH frame that
     * the listen worker just delivered (firstCmd[0] = 0x60/0x61, firstCmd[1] = block). tAuthUs is the
     * hardware-edge time of that AUTH frame (W5-E1 GPIO5 ISR) for the turnaround measurement. Returns
     * ERR_NONE when the auth handshake completed and at least the {at} reply was accepted (the reader
     * continued), ERR_PROTO/ERR_PARAM on a key/framing problem, or the transceive error. Serves encrypted
     * READs (and best-effort nested AUTH) until the reader halts or sends an unsupported command. */
    ReturnCode serveClassicEmu(EmuCtx *ctx, const uint8_t *firstCmd, uint16_t firstLen, int64_t tAuthUs);

    /* On-target known-answer test for the responder cipher: runs a full CRYPTO1 handshake + encrypted
     * READ entirely in memory, between the validated reader auth math and the responder decrypt/encrypt
     * math (same primitives, inverted role) — NO hardware, NO transceive. Proves the inverted cipher is
     * correct on THIS silicon (the K3 risk was host-clang-OK but Xtensa-GCC-wrong), independent of any
     * reader or RF timing. Returns true on pass; fills `msg` with a short PASS/FAIL summary. */
    static bool emuSelfTest(char *msg, size_t msgLen);

  private:
    /* Run the CRYPTO1 3-pass as the card for one sector and leave a live `session`. `priorSession` is
     * NULL for the first (cleartext) AUTH, or the live keystream for a nested (encrypted) AUTH. On
     * ERR_NONE the reader's first follow-up frame (already received by the {at} transceive) is returned
     * in follow/followLen. tAuthUs feeds respLatencyUs on the first pass. */
    ReturnCode emuAuth(EmuCtx *ctx, uint8_t authCmd, uint8_t blockNo,
                       const rfalMf1CryptoState *priorSession, rfalMf1CryptoState *session,
                       uint8_t *follow, uint16_t *followLen, int64_t tAuthUs);

    /* preArmAtReply (fast mode only): once our TX has clocked out and the FSM enters RX, pre-arm the {at}
     * reply's parity + NUM_TX_BYTES (rfalEmuPreArmAtReply) in the idle gap before the reader's follow-up
     * frame arrives. Used by the emu nonce transceive so the {at} fast reply can be preArmed without the
     * nonce itself having to carry the manual-parity framing. Default false = ordinary transceive. */
    ReturnCode transceiveBits(uint8_t *txBuf,
                              uint16_t txBits,
                              uint8_t *rxBuf,
                              uint16_t rxBufBits,
                              uint16_t *rxBits,
                              uint32_t flags,
                              uint32_t fwt,
                              bool preArmAtReply = false);

    RfalRfST25R3916Class *reader_;
};

#endif /* RFAL_MF1_H */
