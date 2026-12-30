#include "rfal_mf1.h"

#include <Arduino.h>
#include <SPI.h>         /* W5-E2b: SPIClass::fastActive() — bare-metal fast-path gate for the poll */
#include <stdio.h>
#include <string.h>

#include "esp_timer.h"   /* W5-E2: AUTH->nonce turnaround against the W5-E1 hardware-edge time */
#include "esp_cpu.h"     /* W5-E2b: esp_cpu_get_cycle_count — tight-spin budget in the FDT window */
#include "esp_attr.h"    /* W5-E2d: IRAM_ATTR — keep the hot CRYPTO1 bit-mill off flash (no icache miss in the FDT) */
#include "nocsif_iso14443a_rmt.h"  /* W5-I: prebuild() the READ reply off the FDT path */

namespace {

constexpr uint8_t kMf1Ack = 0x0AU;
constexpr uint8_t kMf1Read = 0x30U;
constexpr uint8_t kMf1Write = 0xA0U;
constexpr uint8_t kExpectedAtqa0 = 0x02U;
constexpr uint8_t kExpectedAtqa1 = 0x00U;
constexpr uint8_t kExpectedSak = 0x18U;

constexpr uint16_t kPackedNonceBits = 36U;
constexpr uint16_t kPackedAckBits = 4U;
constexpr uint16_t kPackedShortBits = 36U;
constexpr uint16_t kPackedAuthExchangeBits = 72U;
constexpr uint16_t kPackedBlockBits = 162U;

constexpr size_t kPackedNonceBytes = (kPackedNonceBits + 7U) / 8U;
constexpr size_t kPackedAckBytes = (kPackedAckBits + 7U) / 8U;
constexpr size_t kPackedShortBytes = (kPackedShortBits + 7U) / 8U;
constexpr size_t kPackedAuthExchangeBytes = (kPackedAuthExchangeBits + 7U) / 8U;
constexpr size_t kPackedBlockBytes = (kPackedBlockBits + 7U) / 8U;

constexpr uint32_t kTxRxFwt = rfalConvMsTo1fc(20U);

uint32_t bytesToUint32Msb(const uint8_t *buf)
{
  return ((uint32_t)buf[0] << 24) |
         ((uint32_t)buf[1] << 16) |
         ((uint32_t)buf[2] << 8) |
         (uint32_t)buf[3];
}

void uint32ToBytesMsb(uint32_t value, uint8_t *buf)
{
  buf[0] = (uint8_t)(value >> 24);
  buf[1] = (uint8_t)(value >> 16);
  buf[2] = (uint8_t)(value >> 8);
  buf[3] = (uint8_t)value;
}

/* W5-E2d: inline XOR-fold parity. __builtin_parity can lower to a libgcc call (__paritysi2) that lives in
 * flash — one icache miss per cipher bit on the FDT-critical path. This is pure arithmetic, no call, and
 * is bit-identical to __builtin_parity (XOR of all set bits). Always-inlined into its IRAM callers. */
inline __attribute__((always_inline)) uint8_t nd_parity32(uint32_t v)
{
  v ^= v >> 16;
  v ^= v >> 8;
  v ^= v >> 4;
  v ^= v >> 2;
  v ^= v >> 1;
  return (uint8_t)(v & 1U);
}

/* W5-E2d iter-3: the hot CRYPTO1 leaves are always-inlined, not just IRAM'd. IRAM removed the per-bit
 * icache miss (~100->~67us) but ~96 cryptoBit calls each still paid Xtensa windowed-ABI call overhead
 * (entry/retw + register-window spill) around cryptoFilter/evenParity32. Inlining folds the whole bit-mill
 * into its IRAM callers (decryptFed/decryptAutonomous/buildEncryptedFrame), so there is no call per bit.
 * Cipher MATH unchanged. */
inline __attribute__((always_inline)) uint8_t oddParity8(uint8_t value)
{
  return (uint8_t)(1U ^ nd_parity32((uint32_t)value));
}

inline __attribute__((always_inline)) uint8_t evenParity32(uint32_t value)
{
  return nd_parity32(value);
}

inline __attribute__((always_inline)) uint8_t cryptoFilter(uint32_t value)
{
  uint32_t f = 0U;

  f |= (0x000F22C0U >> (value & 0x0FU)) & 0x10U;
  f |= (0x0006C9C0U >> ((value >> 4) & 0x0FU)) & 0x08U;
  f |= (0x0003C8B0U >> ((value >> 8) & 0x0FU)) & 0x04U;
  f |= (0x0001E458U >> ((value >> 12) & 0x0FU)) & 0x02U;
  f |= (0x0000D938U >> ((value >> 16) & 0x0FU)) & 0x01U;
  return (uint8_t)((0xEC57E80AU >> f) & 0x01U);
}

uint64_t keyBytesToUint64(const uint8_t key[RFAL_MF1_KEY_LEN])
{
  uint64_t value = 0U;
  for (size_t i = 0; i < RFAL_MF1_KEY_LEN; i++) {
    value = (value << 8) | key[i];
  }
  return value;
}

void cryptoInit(rfalMf1CryptoState *state, const uint8_t key[RFAL_MF1_KEY_LEN])
{
  const uint64_t keyValue = keyBytesToUint64(key);

  state->odd = 0U;
  state->even = 0U;

  for (int bit = 47; bit > 0; bit -= 2) {
    state->odd = (state->odd << 1) | (uint32_t)((keyValue >> (((bit - 1) ^ 7))) & 0x01ULL);
    state->even = (state->even << 1) | (uint32_t)((keyValue >> ((bit ^ 7))) & 0x01ULL);
  }
}

inline __attribute__((always_inline)) uint8_t cryptoBigEndianBit(uint32_t value, uint8_t bit)
{
  return (uint8_t)((value >> (bit ^ 24U)) & 0x01U);
}

inline __attribute__((always_inline)) uint8_t cryptoBit(rfalMf1CryptoState *state, uint8_t inBit, bool encryptedInput)
{
  const uint8_t outBit = cryptoFilter(state->odd);
  uint32_t feedback = encryptedInput ? outBit : 0U;

  feedback ^= (uint32_t)(inBit & 0x01U);
  feedback ^= state->odd & 0x0029CE5CU;
  feedback ^= state->even & 0x00870804U;

  state->even = ((state->even << 1) & 0x00FFFFFFU) | evenParity32(feedback);

  const uint32_t previousOdd = state->odd;
  state->odd = state->even;
  state->even = previousOdd;

  return outBit;
}

inline __attribute__((always_inline)) uint8_t cryptoByte(rfalMf1CryptoState *state, uint8_t inByte, bool encryptedInput)
{
  uint8_t outByte = 0U;

  for (uint8_t bit = 0U; bit < 8U; bit++) {
    outByte |= (uint8_t)(cryptoBit(state, (uint8_t)((inByte >> bit) & 0x01U), encryptedInput) << bit);
  }

  return outByte;
}

uint32_t IRAM_ATTR cryptoWord(rfalMf1CryptoState *state, uint32_t inWord, bool encryptedInput)
{
  uint32_t outWord = 0U;

  for (uint8_t bit = 0U; bit < 32U; bit++) {
    outWord |= (uint32_t)cryptoBit(state, cryptoBigEndianBit(inWord, bit), encryptedInput) << (bit ^ 24U);
  }

  return outWord;
}

uint32_t swapEndian32(uint32_t value)
{
  value = ((value >> 8) & 0x00FF00FFU) | ((value & 0x00FF00FFU) << 8);
  return (value >> 16) | (value << 16);
}

uint32_t prngSuccessor(uint32_t value, uint32_t steps)
{
  uint32_t prng = swapEndian32(value);

  while (steps-- != 0U) {
    const uint32_t feedback = ((prng >> 16) ^ (prng >> 18) ^ (prng >> 19) ^ (prng >> 21)) & 0x01U;
    prng = (prng >> 1) | (feedback << 31);
  }

  return swapEndian32(prng);
}

uint32_t buildReaderNonceSeed(uint32_t uid, uint8_t blockNo)
{
  uint32_t value = (uint32_t)micros();
  value ^= ((uint32_t)millis() << 12);
  value ^= (uid << 3);
  value ^= ((uint32_t)blockNo << 24);
  value ^= 0xA5C35A1FU;
  value ^= (value << 13);
  value ^= (value >> 17);
  value ^= (value << 5);
  return value;
}

void appendCrcA(RfalRfST25R3916Class *reader, uint8_t *buf, size_t payloadLen)
{
  const uint16_t crc = reader->rfalCrcCalculateCcitt(0x6363U, buf, (uint16_t)payloadLen);
  buf[payloadLen] = (uint8_t)(crc & 0x00FFU);
  buf[payloadLen + 1U] = (uint8_t)(crc >> 8);
}

bool verifyCrcA(RfalRfST25R3916Class *reader, const uint8_t *buf, size_t totalLen)
{
  if (totalLen < 2U) {
    return false;
  }

  const uint16_t crc = reader->rfalCrcCalculateCcitt(0x6363U, buf, (uint16_t)(totalLen - 2U));
  return (buf[totalLen - 2U] == (uint8_t)(crc & 0x00FFU)) &&
         (buf[totalLen - 1U] == (uint8_t)(crc >> 8));
}

inline __attribute__((always_inline)) void setPackedBit(uint8_t *buf, uint16_t bitIndex, uint8_t bitValue)
{
  const uint16_t byteIndex = bitIndex / 8U;
  const uint8_t bitPos = (uint8_t)(bitIndex % 8U);

  if (bitValue != 0U) {
    buf[byteIndex] |= (uint8_t)(1U << bitPos);
  } else {
    buf[byteIndex] &= (uint8_t)~(1U << bitPos);
  }
}

inline __attribute__((always_inline)) uint8_t getPackedBit(const uint8_t *buf, uint16_t bitIndex)
{
  return (uint8_t)((buf[bitIndex / 8U] >> (bitIndex % 8U)) & 0x01U);
}

void IRAM_ATTR packBytesWithParity(const uint8_t *data, const uint8_t *parity, size_t byteCount, uint8_t *packed, size_t packedLen)
{
  memset(packed, 0, packedLen);

  uint16_t bitIndex = 0U;
  for (size_t i = 0; i < byteCount; i++) {
    for (uint8_t bit = 0U; bit < 8U; bit++) {
      setPackedBit(packed, bitIndex++, (uint8_t)((data[i] >> bit) & 0x01U));
    }
    setPackedBit(packed, bitIndex++, parity[i]);
  }
}

void IRAM_ATTR unpackBytesWithParity(const uint8_t *packed, size_t byteCount, uint8_t *data, uint8_t *parity)
{
  uint16_t bitIndex = 0U;

  for (size_t i = 0; i < byteCount; i++) {
    uint8_t value = 0U;
    for (uint8_t bit = 0U; bit < 8U; bit++) {
      value |= (uint8_t)(getPackedBit(packed, bitIndex++) << bit);
    }
    data[i] = value;
    parity[i] = getPackedBit(packed, bitIndex++);
  }
}

bool hasAnyPackedData(const uint8_t *packed, size_t packedLen)
{
  for (size_t i = 0; i < packedLen; i++) {
    if (packed[i] != 0U) {
      return true;
    }
  }
  return false;
}

bool normalizePackedLength(ReturnCode err,
                           const uint8_t *packed,
                           size_t packedLen,
                           uint16_t expectedBits,
                           uint16_t *normalizedBits)
{
  if ((normalizedBits == NULL) || !hasAnyPackedData(packed, packedLen)) {
    return false;
  }

  if ((err == ERR_NONE) || (err == ERR_INCOMPLETE_BYTE)) {
    *normalizedBits = expectedBits;
    return true;
  }

  return false;
}

void IRAM_ATTR buildEncryptedFrame(const uint8_t *plain,
                         size_t plainLen,
                         rfalMf1CryptoState *state,
                         uint8_t *cipher,
                         uint8_t *parity)
{
  for (size_t i = 0; i < plainLen; i++) {
    cipher[i] = (uint8_t)(cryptoByte(state, 0x00U, false) ^ plain[i]);
    parity[i] = (uint8_t)(cryptoFilter(state->odd) ^ oddParity8(plain[i]));
  }
}

ReturnCode decryptAckNibble(rfalMf1CryptoState *state, const uint8_t *packed, uint8_t *ack)
{
  if ((state == NULL) || (packed == NULL) || (ack == NULL)) {
    return ERR_PARAM;
  }

  uint8_t plainAck = 0U;
  for (uint8_t bit = 0U; bit < 4U; bit++) {
    const uint8_t rawBit = getPackedBit(packed, bit);
    plainAck |= (uint8_t)((cryptoBit(state, 0x00U, false) ^ rawBit) << bit);
  }

  *ack = plainAck;
  return ERR_NONE;
}

/* Strip the CRYPTO1 keystream off an encrypted tag nonce, given a crypto state already initialised with
 * the target key. Mirrors cryptoWord(nt ^ uid) bit-for-bit: at each step the keystream bit is the filter
 * output over the CURRENT state, the plaintext nonce bit is encBit ^ ks, and the state advances on the
 * real feed (nt_bit ^ uid_bit) — exactly what the tag did while encrypting the nonce. Returns the
 * reassembled plaintext nonce in the same big-endian representation authenticate() uses for nt. */
uint32_t decryptNonceWord(rfalMf1CryptoState *state, uint32_t encWord, uint32_t uidWord)
{
  uint32_t nt = 0U;

  for (uint8_t bit = 0U; bit < 32U; bit++) {
    const uint8_t ks     = cryptoFilter(state->odd);
    const uint8_t encBit = cryptoBigEndianBit(encWord, bit);
    const uint8_t ntBit  = (uint8_t)(encBit ^ ks);
    const uint8_t uidBit = cryptoBigEndianBit(uidWord, bit);

    nt |= (uint32_t)ntBit << (bit ^ 24U);
    (void)cryptoBit(state, (uint8_t)(ntBit ^ uidBit), false);
  }

  return nt;
}

/* ---- W5-E2 responder (card) helpers — the inverse of buildEncryptedFrame, same cipher -------------
 * The reader path ENCRYPTS what it sends and feeds plaintext it already knows; the card RECEIVES cipher
 * and must strip the keystream before it knows the plaintext, so decryption is per-bit (keystream bit
 * first, then feed the recovered plaintext). Two phases, mirroring authenticate()'s two feed rules:
 *   - FED phase: the reader's own nonce nr, whose plaintext bits feed back into the LFSR.
 *   - AUTONOMOUS phase: everything else the reader sends ({ar}, encrypted commands) — feed 0. */

/* Decrypt `n` AUTONOMOUS cipher bytes (feed 0). plain[i] = cipher[i] ^ ks. Advances `s`. When `parity`
 * is given, ANDs each byte's encrypted-parity check into *parityOk (same formula readBlock() verifies). */
void IRAM_ATTR decryptAutonomous(rfalMf1CryptoState *s, const uint8_t *cipher, const uint8_t *parity,
                       size_t n, uint8_t *plain, bool *parityOk)
{
  for (size_t i = 0; i < n; i++) {
    uint8_t pb = 0U;
    for (uint8_t b = 0U; b < 8U; b++) {
      const uint8_t ks = cryptoBit(s, 0x00U, false);            /* ks sampled pre-step; feed 0 */
      pb |= (uint8_t)((((cipher[i] >> b) & 0x01U) ^ ks) << b);
    }
    plain[i] = pb;
    /* W5-F3: the per-byte RX-parity filter is pure verification — skip it when the caller doesn't
     * verify (parityOk==NULL), as Flipper never checks RX parity; keeps a cryptoFilter off the {at}
     * FDT-critical path. */
    if (parityOk != NULL) {
      const uint8_t expPar = (uint8_t)(cryptoFilter(s->odd) ^ oddParity8(pb));
      if ((parity != NULL) && (parity[i] != expPar)) { *parityOk = false; }
    }
  }
}

/* Decrypt `n` FED cipher bytes (the reader's nonce nr): recover each plaintext bit and feed it back. */
void IRAM_ATTR decryptFed(rfalMf1CryptoState *s, const uint8_t *cipher, const uint8_t *parity,
                size_t n, uint8_t *plain, bool *parityOk)
{
  for (size_t i = 0; i < n; i++) {
    uint8_t pb = 0U;
    for (uint8_t b = 0U; b < 8U; b++) {
      const uint8_t ks  = cryptoFilter(s->odd);
      const uint8_t bit = (uint8_t)(((cipher[i] >> b) & 0x01U) ^ ks);
      pb |= (uint8_t)(bit << b);
      (void)cryptoBit(s, bit, false);                           /* feed recovered plaintext bit */
    }
    plain[i] = pb;
    const uint8_t expPar = (uint8_t)(cryptoFilter(s->odd) ^ oddParity8(pb));
    if ((parity != NULL) && (parityOk != NULL) && (parity[i] != expPar)) { *parityOk = false; }
  }
}

/* CRYPTO1 TX/RX flag sets used by the responder (mirror authenticate()/readBlock()). */
constexpr uint32_t kFlagsNonceTx =        /* first (cleartext) nonce: standard parity, keep enc {nr}{ar} */
    (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
    (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO  | (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
    (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF   | (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
    (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO;
constexpr uint32_t kFlagsEncTx =          /* encrypted frame: manual (encrypted) parity both ways */
    (uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL | (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
    (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE  | (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
    (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF   | (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
    (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO;

} // namespace

/* W5-G4 follow diagnostic: the reader's follow frame after our {at} is received raw (CRC_RX_KEEP +
 * PAR_RX_KEEP) and then DISCARDED — a 7-bit follow is 0 whole bytes (7/9) so ctx->follow stays empty and
 * only the COUNT reaches telemetry. Capture the raw followPacked bytes of the representative (first/
 * priorSession==NULL) auth so the bits can be decoded off-watch: NAK/short-frame (REQA 0x26 / WUPA 0x52)
 * = genuine restart/reject, vs the tail of a real encrypted command = cold-RX-re-arm truncation (the
 * reader DID accept). Raw as received; with PAR_RX_KEEP a >=1-byte frame is 9 bits/byte (parity
 * interleaved), a 7-bit short frame carries no parity. */
static uint8_t  s_lastFollowRaw[18] = {0};
static uint16_t s_lastFollowBits    = 0U;
static int16_t  s_lastFollowErr     = 0;

extern "C" void nocsif_emu_last_follow_get(uint8_t *buf, int buflen, int *bits, int *err) {
  if (bits) { *bits = (int)s_lastFollowBits; }
  if (err)  { *err  = (int)s_lastFollowErr; }
  if (buf && (buflen > 0)) {
    int n = (int)sizeof(s_lastFollowRaw);
    if (n > buflen) { n = buflen; }
    for (int i = 0; i < n; i++) { buf[i] = s_lastFollowRaw[i]; }
  }
}

/* sylvan deep-diagnostic: append one command step to the session trace (bounded). res codes documented
 * on EmuCtx.stepRes. Harmless for the full firmware (it never reads the trace). */
static inline void mf1TraceAdd(RfalMf1Class::EmuCtx *ctx, uint8_t cmd, uint8_t arg, uint8_t res) {
  if (ctx->stepLen < (uint8_t)(sizeof(ctx->stepCmd))) {
    ctx->stepCmd[ctx->stepLen] = cmd;
    ctx->stepArg[ctx->stepLen] = arg;
    ctx->stepRes[ctx->stepLen] = res;
    ctx->stepLen++;
  }
}

/* ---- W5-I READ-reply pre-build --------------------------------------------------------------------
 * The reader's blue-then-red at the door = it ran auth + read but the READ reply landed too late to
 * accept. The post-auth CRYPTO1 keystream is deterministic (decryptAutonomous feeds nothing back), so
 * the whole encrypted reply is computable the instant auth completes — before the READ command even
 * arrives. We build it during the long idle while the {at} reply waits for that command (the rfst idle
 * hook), so the READ reply's FDT path is just the jitter-free fire: on-grid like a real card.
 *
 * The reply is block-specific, so we pre-build for a PREDICTED block (s_expectedReadBlk = the last block
 * read; seed 0 so the bench's block-0 read is fast from the first tap, and a door that reads block 240
 * is pre-built from the second tap on). A prediction match fires the armed waveform; a miss falls back
 * to the on-demand build. The idle hook only builds+arms (pad stays on SPI for the command RX). */
extern "C" void nocsif_emu_set_idle_hook(void (*cb)(void));

static const rfalMf1CryptoState *s_pbSession  = NULL;   /* post-{at} session to clone (hook reads at idle) */
static RfalRfST25R3916Class     *s_pbReader   = NULL;   /* for appendCrcA (hardware CRC) */
static const uint8_t            *s_pbImage    = NULL;   /* card image */
static uint32_t                  s_pbImageLen = 0U;
static uint8_t                   s_pbBlk      = 0xFFU;  /* block the armed reply is for (0xFF = none armed) */
static bool                      s_pbReady    = false;  /* a valid pre-built reply is armed in the RMT ch */
static uint8_t                   s_expectedReadBlk = 0U;/* predictor; seed 0 (the PM3 bench reads block 0) */

static void nocsif_emu_prebuild_read_hook(void)
{
  s_pbReady = false;
  s_pbBlk   = 0xFFU;
  if ((s_pbSession == NULL) || (s_pbReader == NULL)) { return; }

  /* Clone the post-{at} session so advancing it never disturbs the live one the serve loop uses. Advance
   * past the 4-byte READ command slot (autonomous => the command bytes don't feed the cipher), exactly as
   * serveClassicEmu's decryptAutonomous(clen=4) will, so the reply keystream lines up. */
  rfalMf1CryptoState clone = *s_pbSession;
  uint8_t cmdIn[4] = {0}, cmdOut[4];
  decryptAutonomous(&clone, cmdIn, NULL, 4U, cmdOut, NULL);

  const uint8_t blk = s_expectedReadBlk;
  uint8_t plainReply[18] = {0};
  const uint32_t off = (uint32_t)blk * RFAL_MF1_BLOCK_LEN;
  for (uint8_t i = 0; i < RFAL_MF1_BLOCK_LEN; i++) {
    plainReply[i] = ((s_pbImage != NULL) && ((off + i) < s_pbImageLen)) ? s_pbImage[off + i] : 0x00U;
  }
  appendCrcA(s_pbReader, plainReply, RFAL_MF1_BLOCK_LEN);
  uint8_t cipherReply[18], parReply[18];
  buildEncryptedFrame(plainReply, 18U, &clone, cipherReply, parReply);
  if (nocsif_iso14443a_rmt_prebuild(cipherReply, parReply, 18U)) {
    s_pbBlk   = blk;
    s_pbReady = true;
  }
}

RfalMf1Class::RfalMf1Class(RfalRfST25R3916Class *reader)
  : reader_(reader)
{
}

bool RfalMf1Class::isNfcaDevice(const rfalNfcDevice *device)
{
  if (device == NULL) {
    return false;
  }

  return (device->type == RFAL_NFC_LISTEN_TYPE_NFCA) || (device->type == RFAL_NFC_POLL_TYPE_NFCA);
}

bool RfalMf1Class::isLikelyClassic4K(const rfalNfcDevice *device)
{
  if (!isNfcaDevice(device)) {
    return false;
  }

  return (device->dev.nfca.sensRes.anticollisionInfo == kExpectedAtqa0) &&
         (device->dev.nfca.sensRes.platformInfo == kExpectedAtqa1) &&
         (device->dev.nfca.selRes.sak == kExpectedSak);
}

bool RfalMf1Class::isValidClassicBlock(uint8_t blockNo)
{
  return (blockNo <= 0xFFU);
}

uint8_t RfalMf1Class::sectorBlockCount(uint8_t sectorNo)
{
  if (sectorNo < 32U) {
    return 4U;
  }

  if (sectorNo < 40U) {
    return 16U;
  }

  return 0U;
}

int16_t RfalMf1Class::sectorFirstBlock(uint8_t sectorNo)
{
  if (sectorNo < 32U) {
    return (int16_t)(sectorNo * 4U);
  }

  if (sectorNo < 40U) {
    return (int16_t)(128U + ((sectorNo - 32U) * 16U));
  }

  return -1;
}

int16_t RfalMf1Class::blockToSector(uint8_t blockNo)
{
  if (blockNo < 128U) {
    return (int16_t)(blockNo / 4U);
  }

  return (int16_t)(32U + ((blockNo - 128U) / 16U));
}

bool RfalMf1Class::isTrailerBlock(uint8_t blockNo)
{
  const int16_t sectorNo = blockToSector(blockNo);
  if (sectorNo < 0) {
    return false;
  }

  const int16_t firstBlock = sectorFirstBlock((uint8_t)sectorNo);
  const uint8_t blockCount = sectorBlockCount((uint8_t)sectorNo);

  if ((firstBlock < 0) || (blockCount == 0U)) {
    return false;
  }

  return (blockNo == (uint8_t)(firstBlock + blockCount - 1));
}

bool RfalMf1Class::getUid32(const rfalNfcDevice *device, uint32_t *uid)
{
  /* CRYPTO1 keys the session on the LAST 4 bytes of the NFCID1 when the UID is longer than 4 bytes:
   * 4-byte -> nfcid[0..3], 7-byte -> nfcid[3..6], 10-byte -> nfcid[6..9]. The 32-bit value is packed
   * MSB-first (first byte most significant). This mirrors the reader convention used by Proxmark3
   * mifaresim (bytes_to_num over the trailing cascade level rUIDBCC2/rUIDBCC3). The NFCID1 stored here
   * is already clean -- the NFC-A anticollision path strips the 0x88 cascade tag -- so nfcid[len-4..len-1]
   * are the real trailing UID bytes. Accept the valid NFCID1 lengths (4..10); reject anything else. */
  if ((device == NULL) || (uid == NULL) || (device->nfcid == NULL) ||
      (device->nfcidLen < 4U) || (device->nfcidLen > RFAL_NFCA_CASCADE_3_UID_LEN)) {
    return false;
  }

  const uint8_t offset = (device->nfcidLen > 4U) ? (uint8_t)(device->nfcidLen - 4U) : 0U;
  *uid = bytesToUint32Msb(&device->nfcid[offset]);
  return true;
}

void RfalMf1Class::makeTestPattern(const uint8_t *source, uint8_t *pattern, size_t len)
{
  if ((source == NULL) || (pattern == NULL)) {
    return;
  }

  for (size_t i = 0; i < len; i++) {
    pattern[i] = (uint8_t)(source[i] ^ 0xA5U);
  }
}

ReturnCode RfalMf1Class::authenticate(rfalMf1CryptoState *state,
                                      const rfalNfcDevice *device,
                                      uint8_t blockNo,
                                      const uint8_t *key,
                                      uint8_t authCmd,
                                      uint32_t *cardNonce)
{
  uint8_t authReq[2] = { authCmd, blockNo };
  uint8_t rxPacked[kPackedNonceBytes] = {0};
  uint16_t rxBits = 0U;
  uint16_t normalizedBits = 0U;
  uint8_t ntBytes[4] = {0};
  uint8_t ntParity[4] = {0};
  uint32_t uid = 0U;

  if ((reader_ == NULL) || (state == NULL) || (device == NULL) || (key == NULL)) {
    return ERR_PARAM;
  }

  if (!getUid32(device, &uid)) {
    return ERR_PARAM;
  }

  ReturnCode err = transceiveBits(authReq,
                                  16U,
                                  rxPacked,
                                  (uint16_t)(kPackedNonceBytes * 8U),
                                  &rxBits,
                                  ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_AUTO |
                                   (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                                   (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF |
                                   (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
                                   (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                                   (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_AUTO |
                                   (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO),
                                  kTxRxFwt);

  if (!normalizePackedLength(err, rxPacked, sizeof(rxPacked), kPackedNonceBits, &normalizedBits)) {
    return (err == ERR_NONE) ? ERR_PROTO : err;
  }

  unpackBytesWithParity(rxPacked, 4U, ntBytes, ntParity);
  for (size_t i = 0; i < 4U; i++) {
    if (ntParity[i] != oddParity8(ntBytes[i])) {
      return ERR_PROTO;
    }
  }

  const uint32_t nt = bytesToUint32Msb(ntBytes);
  if (cardNonce != NULL) {
    *cardNonce = nt;
  }

  const uint32_t nrSeed = buildReaderNonceSeed(uid, blockNo);
  uint8_t nrBytes[4];
  uint32ToBytesMsb(nrSeed, nrBytes);

  cryptoInit(state, key);
  (void)cryptoWord(state, nt ^ uid, false);

  uint8_t authPayload[8] = {0};
  uint8_t authParity[8] = {0};
  uint32_t readerPrng = prngSuccessor(nt, 32U);

  for (size_t i = 0; i < 4U; i++) {
    authPayload[i] = (uint8_t)(cryptoByte(state, nrBytes[i], false) ^ nrBytes[i]);
    authParity[i] = (uint8_t)(cryptoFilter(state->odd) ^ oddParity8(nrBytes[i]));
  }

  for (size_t i = 4U; i < 8U; i++) {
    readerPrng = prngSuccessor(readerPrng, 8U);
    const uint8_t plainByte = (uint8_t)(readerPrng & 0xFFU);
    authPayload[i] = (uint8_t)(cryptoByte(state, 0x00U, false) ^ plainByte);
    authParity[i] = (uint8_t)(cryptoFilter(state->odd) ^ oddParity8(plainByte));
  }

  uint8_t authPacked[kPackedAuthExchangeBytes] = {0};
  packBytesWithParity(authPayload, authParity, 8U, authPacked, sizeof(authPacked));

  memset(rxPacked, 0, sizeof(rxPacked));
  rxBits = 0U;
  err = transceiveBits(authPacked,
                       kPackedAuthExchangeBits,
                       rxPacked,
                       (uint16_t)(kPackedNonceBytes * 8U),
                       &rxBits,
                       ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL |
                        (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                        (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF |
                        (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
                        (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                        (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE |
                        (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO),
                       kTxRxFwt);

  if (!normalizePackedLength(err, rxPacked, sizeof(rxPacked), kPackedNonceBits, &normalizedBits)) {
    return (err == ERR_NONE) ? ERR_PROTO : err;
  }

  uint8_t atCipher[4] = {0};
  uint8_t atParity[4] = {0};
  unpackBytesWithParity(rxPacked, 4U, atCipher, atParity);

  const uint32_t expectedAt = prngSuccessor(readerPrng, 32U);
  uint8_t expectedAtBytes[4];
  uint32ToBytesMsb(expectedAt, expectedAtBytes);

  uint8_t decryptedAt[4] = {0};
  for (size_t i = 0; i < 4U; i++) {
    decryptedAt[i] = (uint8_t)(cryptoByte(state, 0x00U, false) ^ atCipher[i]);
    const uint8_t expectedParity = (uint8_t)(cryptoFilter(state->odd) ^ oddParity8(decryptedAt[i]));
    if (atParity[i] != expectedParity) {
      return ERR_PROTO;
    }
  }

  return (memcmp(decryptedAt, expectedAtBytes, sizeof(decryptedAt)) == 0) ? ERR_NONE : ERR_PROTO;
}

ReturnCode RfalMf1Class::readBlock(rfalMf1CryptoState *state, uint8_t blockNo, uint8_t *blockData)
{
  uint8_t plainCmd[4] = { kMf1Read, blockNo, 0x00U, 0x00U };
  uint8_t cipherCmd[4] = {0};
  uint8_t parityCmd[4] = {0};
  uint8_t packedCmd[kPackedShortBytes] = {0};
  uint8_t rxPacked[kPackedBlockBytes] = {0};
  uint16_t rxBits = 0U;
  uint16_t normalizedBits = 0U;

  if ((reader_ == NULL) || (state == NULL) || (blockData == NULL)) {
    return ERR_PARAM;
  }

  appendCrcA(reader_, plainCmd, 2U);
  buildEncryptedFrame(plainCmd, sizeof(plainCmd), state, cipherCmd, parityCmd);
  packBytesWithParity(cipherCmd, parityCmd, sizeof(cipherCmd), packedCmd, sizeof(packedCmd));

  const ReturnCode err = transceiveBits(packedCmd,
                                        kPackedShortBits,
                                        rxPacked,
                                        (uint16_t)(kPackedBlockBytes * 8U),
                                        &rxBits,
                                        ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL |
                                         (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                                         (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF |
                                         (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
                                         (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                                         (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE |
                                         (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO),
                                        kTxRxFwt);

  if (!normalizePackedLength(err, rxPacked, sizeof(rxPacked), kPackedBlockBits, &normalizedBits)) {
    return (err == ERR_NONE) ? ERR_PROTO : err;
  }

  uint8_t cipherReply[18] = {0};
  uint8_t parityReply[18] = {0};
  unpackBytesWithParity(rxPacked, 18U, cipherReply, parityReply);

  uint8_t plainReply[18] = {0};
  for (size_t i = 0; i < 18U; i++) {
    plainReply[i] = (uint8_t)(cryptoByte(state, 0x00U, false) ^ cipherReply[i]);
    const uint8_t expectedParity = (uint8_t)(cryptoFilter(state->odd) ^ oddParity8(plainReply[i]));
    if (parityReply[i] != expectedParity) {
      return ERR_PROTO;
    }
  }

  if (!verifyCrcA(reader_, plainReply, sizeof(plainReply))) {
    return ERR_PROTO;
  }

  memcpy(blockData, plainReply, RFAL_MF1_BLOCK_LEN);
  return ERR_NONE;
}

ReturnCode RfalMf1Class::writeBlock(rfalMf1CryptoState *state, uint8_t blockNo, const uint8_t *blockData)
{
  uint8_t plainCmd[4] = { kMf1Write, blockNo, 0x00U, 0x00U };
  uint8_t cipherCmd[4] = {0};
  uint8_t parityCmd[4] = {0};
  uint8_t packedCmd[kPackedShortBytes] = {0};
  uint8_t ackPacked[kPackedAckBytes] = {0};
  uint16_t ackBits = 0U;
  uint16_t normalizedBits = 0U;

  if ((reader_ == NULL) || (state == NULL) || (blockData == NULL)) {
    return ERR_PARAM;
  }

  appendCrcA(reader_, plainCmd, 2U);
  buildEncryptedFrame(plainCmd, sizeof(plainCmd), state, cipherCmd, parityCmd);
  packBytesWithParity(cipherCmd, parityCmd, sizeof(cipherCmd), packedCmd, sizeof(packedCmd));

  ReturnCode err = transceiveBits(packedCmd,
                                  kPackedShortBits,
                                  ackPacked,
                                  (uint16_t)(kPackedAckBytes * 8U),
                                  &ackBits,
                                  ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL |
                                   (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                                   (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF |
                                   (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
                                   (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                                   (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE |
                                   (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO),
                                  kTxRxFwt);

  if (!normalizePackedLength(err, ackPacked, sizeof(ackPacked), kPackedAckBits, &normalizedBits)) {
    return (err == ERR_NONE) ? ERR_PROTO : err;
  }

  uint8_t ack = 0U;
  err = decryptAckNibble(state, ackPacked, &ack);
  if ((err != ERR_NONE) || ((ack & 0x0FU) != kMf1Ack)) {
    return ERR_PROTO;
  }

  uint8_t plainData[18] = {0};
  memcpy(plainData, blockData, RFAL_MF1_BLOCK_LEN);
  appendCrcA(reader_, plainData, RFAL_MF1_BLOCK_LEN);

  uint8_t cipherData[18] = {0};
  uint8_t parityData[18] = {0};
  buildEncryptedFrame(plainData, sizeof(plainData), state, cipherData, parityData);

  uint8_t packedData[kPackedBlockBytes] = {0};
  packBytesWithParity(cipherData, parityData, sizeof(cipherData), packedData, sizeof(packedData));

  memset(ackPacked, 0, sizeof(ackPacked));
  ackBits = 0U;
  err = transceiveBits(packedData,
                       kPackedBlockBits,
                       ackPacked,
                       (uint16_t)(kPackedAckBytes * 8U),
                       &ackBits,
                       ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL |
                        (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                        (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF |
                        (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
                        (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                        (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE |
                        (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO),
                       kTxRxFwt);

  if (!normalizePackedLength(err, ackPacked, sizeof(ackPacked), kPackedAckBits, &normalizedBits)) {
    return (err == ERR_NONE) ? ERR_PROTO : err;
  }

  ack = 0U;
  err = decryptAckNibble(state, ackPacked, &ack);
  if ((err != ERR_NONE) || ((ack & 0x0FU) != kMf1Ack)) {
    return ERR_PROTO;
  }

  return ERR_NONE;
}

ReturnCode RfalMf1Class::authenticateNested(rfalMf1CryptoState *state, uint8_t blockNo, uint8_t authCmd,
                                            uint32_t *encNonce, uint8_t parity[4])
{
  uint8_t plainCmd[4] = { authCmd, blockNo, 0x00U, 0x00U };
  uint8_t cipherCmd[4] = {0};
  uint8_t parityCmd[4] = {0};
  uint8_t packedCmd[kPackedShortBytes] = {0};
  uint8_t rxPacked[kPackedNonceBytes] = {0};
  uint16_t rxBits = 0U;
  uint16_t normalizedBits = 0U;

  if ((reader_ == NULL) || (state == NULL)) {
    return ERR_PARAM;
  }

  /* Encrypt the auth command under the live session (same framing as a nested READ command). */
  appendCrcA(reader_, plainCmd, 2U);
  buildEncryptedFrame(plainCmd, sizeof(plainCmd), state, cipherCmd, parityCmd);
  packBytesWithParity(cipherCmd, parityCmd, sizeof(cipherCmd), packedCmd, sizeof(packedCmd));

  const ReturnCode err = transceiveBits(packedCmd,
                                        kPackedShortBits,
                                        rxPacked,
                                        (uint16_t)(kPackedNonceBytes * 8U),
                                        &rxBits,
                                        ((uint32_t)RFAL_TXRX_FLAGS_CRC_TX_MANUAL |
                                         (uint32_t)RFAL_TXRX_FLAGS_CRC_RX_KEEP |
                                         (uint32_t)RFAL_TXRX_FLAGS_NFCIP1_OFF |
                                         (uint32_t)RFAL_TXRX_FLAGS_AGC_ON |
                                         (uint32_t)RFAL_TXRX_FLAGS_PAR_RX_KEEP |
                                         (uint32_t)RFAL_TXRX_FLAGS_PAR_TX_NONE |
                                         (uint32_t)RFAL_TXRX_FLAGS_NFCV_FLAG_AUTO),
                                        kTxRxFwt);

  if (!normalizePackedLength(err, rxPacked, sizeof(rxPacked), kPackedNonceBits, &normalizedBits)) {
    return (err == ERR_NONE) ? ERR_PROTO : err;
  }

  uint8_t ntCipher[4] = {0};
  uint8_t ntParity[4] = {0};
  unpackBytesWithParity(rxPacked, 4U, ntCipher, ntParity);

  if (encNonce != NULL) { *encNonce = bytesToUint32Msb(ntCipher); }
  if (parity != NULL)   { memcpy(parity, ntParity, 4U); }
  return ERR_NONE;
}

bool RfalMf1Class::decodeNestedNonce(const uint8_t *key, uint32_t uid, uint32_t encNonce, uint32_t *ntPlain)
{
  if ((key == NULL) || (ntPlain == NULL)) {
    return false;
  }

  rfalMf1CryptoState st;
  cryptoInit(&st, key);
  *ntPlain = decryptNonceWord(&st, encNonce, uid);
  return true;
}

int32_t RfalMf1Class::nonceDistance(uint32_t from, uint32_t to)
{
  /* Step the PRNG forward one at a time (O(65536)); recomputing prngSuccessor(from, d) for each d would
   * be O(n^2) ~ 2e9 iterations and stall the worker / trip the task-WDT. */
  uint32_t cur = from;
  for (uint32_t d = 0U; d <= 0xFFFFU; d++) {
    if (cur == to) {
      return (int32_t)d;
    }
    cur = prngSuccessor(cur, 1U);
  }
  return -1;
}

uint32_t RfalMf1Class::prngSuccessor(uint32_t from, uint32_t steps)
{
  /* ::prngSuccessor — the file-scope (anonymous-namespace) PRNG step used across this unit. */
  return ::prngSuccessor(from, steps);
}

ReturnCode RfalMf1Class::transceiveBits(uint8_t *txBuf,
                                        uint16_t txBits,
                                        uint8_t *rxBuf,
                                        uint16_t rxBufBits,
                                        uint16_t *rxBits,
                                        uint32_t flags,
                                        uint32_t fwt,
                                        bool preArmAtReply)
{
  rfalTransceiveContext ctx = {};

  if (reader_ == NULL) {
    return ERR_PARAM;
  }

  ctx.txBuf = txBuf;
  ctx.txBufLen = txBits;
  ctx.rxBuf = rxBuf;
  ctx.rxBufLen = rxBufBits;
  ctx.rxRcvdLen = rxBits;
  ctx.flags = flags;
  ctx.fwt = fwt;

  ReturnCode err = reader_->rfalStartTransceive(&ctx);
  if (err != ERR_NONE) {
    return err;
  }

  /* W5-E2b — in card-emulation fast mode the reply must land inside the ~86.4 us ISO-14443-3A FDT
   * grid, so the 1 ms poll tick below is fatal: it would notice the reader's frame (and arm our next
   * reply) up to a millisecond late, long past the grid. Pump the RFAL worker in a TIGHT, no-yield
   * spin instead — with the bare-metal transport each worker pass is ~us, so the exchange tracks the
   * reader frame-to-frame. Bounded (~12 ms, covers a full Classic exchange leg + reader turnaround) so
   * a reader that walks away can't hang the worker while it owns the bus. The slow reader-side path
   * (authenticate()/readBlock(), field-validated) keeps its cooperative 1 ms poll. */
  if (SPIClass::fastActive()) {
    const uint32_t t0 = esp_cpu_get_cycle_count();
    const uint32_t budget = 240U * 12000U;   /* ~12 ms @ 240 MHz */
    bool preArmed = false;
    do {
      reader_->rfalWorker();
      /* W5-E2d iter-5: our TX has clocked out and the FSM is now waiting for the reader's follow-up — the
       * idle gap. Pre-arm the {at} reply's parity + NUM_TX here (once), off the FDT-critical path, so the
       * {at} fast reply can skip both. Serial with rfalWorker(); never touches the FIFO or RX config. */
      if (preArmAtReply && !preArmed && reader_->rfalIsTransceiveInRx()) {
        reader_->rfalEmuPreArmAtReply(kPackedShortBits, kFlagsEncTx);
        preArmed = true;
      }
      err = reader_->rfalGetTransceiveStatus();
      if (err != ERR_BUSY) {
        return err;
      }
    } while ((esp_cpu_get_cycle_count() - t0) < budget);
    return ERR_TIMEOUT;
  }

  const unsigned long deadline = millis() + 300UL;
  do {
    reader_->rfalWorker();
    err = reader_->rfalGetTransceiveStatus();
    if (err != ERR_BUSY) {
      return err;
    }
    delay(1);
  } while (millis() < deadline);

  return ERR_TIMEOUT;
}

/* ============================================================================================
 * W5-E2 — transparent-mode CRYPTO1 responder (card emulation). See rfal_mf1.h for the contract.
 * Mirrors authenticate()/readBlock() with the role inverted; reuses the same K3-fixed cipher.
 * ============================================================================================ */

/* W5-E2c — FIXED (block-, time- and UID-independent) tag nonce for card emulation.
 *
 * A real MIFARE Classic card draws `nt` from its weak 16-bit LFSR PRNG. That randomness only matters
 * for a *card's* resistance to a nested key-recovery attack — i.e. it protects the card from an
 * attacker. When WE are the card, it buys nothing: the reader accepts whatever `nt` we present and
 * derives its {ar} from it. Fixing `nt` lets everything that depends only on it — the cleartext reply
 * bytes, the expected {ar}, and our {at} plaintext — be derived ONCE (emuEnsureNtDerived), so the
 * first (FDT-critical) AUTH reply carries ZERO crypto/PRNG work in the hot path: only the FIFO load +
 * TRANSMIT remain on the post-RX path that the chip's FDT-listen timer grid-places in hardware.
 *
 * IMPORTANT (honest scope): the ST25R3916 has a single 512-byte FIFO shared between TX and RX and no
 * application-data auto-response latch, so the reply FIFO CANNOT be pre-loaded before the reader's
 * AUTH frame arrives — the incoming frame would overwrite it. "Fixed nonce" therefore buys pre-
 * *compute*, not a true chip pre-*arm*. And the SECOND card reply, {at} = suc3(nt) encrypted under the
 * session keystream, depends on the reader's in-exchange `nr`, so it is fundamentally NOT pre-
 * computable and still rides the full software turnaround. See the per-leg diagnostics in EmuCtx. */
static const uint32_t kEmuFixedNt = 0x0CA81D4FUL;

static bool    s_emuNtReady = false;
static uint8_t s_emuNtBytes[4];       /* fixed nt, MSB-first — the cleartext first-auth reply        */
static uint8_t s_emuExpectedAr[4];    /* the {ar} the reader must echo (nonce-only, key-independent)  */
static uint8_t s_emuAtBytes[4];       /* our {at} plaintext = suc3(nt)                                */

/* Derive the fixed-nonce constants once. Mirrors the per-call math emuAuth used before E2c exactly, so
 * the handshake is bit-for-bit identical — only the source of `nt` changed (fixed vs per-call PRNG). */
static void emuEnsureNtDerived(void)
{
  if (s_emuNtReady) { return; }
  uint32ToBytesMsb(kEmuFixedNt, s_emuNtBytes);
  uint32_t rp = prngSuccessor(kEmuFixedNt, 32U);
  for (size_t i = 0; i < 4U; i++) { rp = prngSuccessor(rp, 8U); s_emuExpectedAr[i] = (uint8_t)(rp & 0xFFU); }
  uint32ToBytesMsb(prngSuccessor(rp, 32U), s_emuAtBytes);
  s_emuNtReady = true;
}

/* W5-E4 — arm the fixed-nonce fast reply once per Classic emu session, at selection (ACTIVE_A), off the
 * FDT-critical path. Hands the pre-derived cleartext nonce bytes to the reader, which pre-sets parity +
 * NUM_TX and re-asserts the FDT-listen grid; the listen worker then fires the nonce the instant it reads
 * the reader's AUTH frame (see rfalMf1EmuArmNonce / the ACTIVE_A RXE hook). Disarm at session end. */
void RfalMf1Class::emuArmFastNonce(void)
{
  if (reader_ == NULL) { return; }
  emuEnsureNtDerived();
  reader_->rfalMf1EmuArmNonce(s_emuNtBytes, 4U, kFlagsNonceTx, 1172U);
}

void RfalMf1Class::emuDisarmFastNonce(void)
{
  if (reader_ != NULL) { reader_->rfalMf1EmuDisarmNonce(); }
}

ReturnCode RfalMf1Class::emuAuth(EmuCtx *ctx, uint8_t authCmd, uint8_t blockNo,
                                 const rfalMf1CryptoState *priorSession, rfalMf1CryptoState *session,
                                 uint8_t *follow, uint16_t *followLen, int64_t tAuthUs)
{
  if ((reader_ == NULL) || (ctx == NULL) || (session == NULL) ||
      (follow == NULL) || (followLen == NULL)) {
    return ERR_PARAM;
  }
  *followLen = 0U;

  /* W5-E3: timestamp emuAuth entry so respLatencyUs (AUTH edge -> pre-transceive) can be split into
   * RX-dispatch (edge -> here) vs crypto/setup vs frame build. */
  const int64_t tEnter = esp_timer_get_time();

  const int16_t sec16 = blockToSector(blockNo);
  if (sec16 < 0) { return ERR_PARAM; }

  uint8_t key[RFAL_MF1_KEY_LEN];
  if ((ctx->resolve == NULL) ||
      !ctx->resolve(ctx->resolveUser, (uint8_t)sec16, authCmd, key)) {
    return ERR_PARAM;   /* key unknown — end the session rather than send a bogus handshake */
  }

  /* (1) W5-E2c: use the FIXED pre-derived tag nonce (block/time/UID-independent). The reader's expected
   *     {ar} and our {at} plaintext follow from it exactly as authenticate() derives them (nonce-only /
   *     key-independent), so a reader holding the same key accepts our {at}. Pre-derived once, so the
   *     FDT-critical first reply does no PRNG math here. */
  emuEnsureNtDerived();
  const uint32_t nt = kEmuFixedNt;
  ctx->nt = nt;
  const uint8_t *ntBytes     = s_emuNtBytes;
  const uint8_t *expectedAr  = s_emuExpectedAr;
  const uint8_t *atBytes     = s_emuAtBytes;

  /* W5-E2d: establish the session UP TO (nt ^ uid) NOW — the sector key, the fixed nonce and the UID are
   * all known before the reader answers, so this cipher setup is lifted OFF the FDT-critical post-{nr}{ar}
   * path. After RX only feeding the reader's `nr` and generating the {ar}/{at} keystream remain (the
   * irreducible nr-dependent work). Bit-for-bit identical to establishing it after RX — only the timing
   * moved. */
  cryptoInit(session, key);
  (void)cryptoWord(session, nt ^ ctx->uid, false);

  /* W5-E3: crypto/setup done (key resolve + cipher establish up to nt^uid). */
  const int64_t tCrypto = esp_timer_get_time();

  uint8_t  rxPacked[kPackedBlockBytes] = {0};
  uint16_t rxBits = 0U;
  ReturnCode err;

  /* W5-E4 — did the listen worker already fire the fixed nonce the instant it read THIS AUTH frame?
   * (First auth only; the worker fires once per session.) If so the cleartext reply left the chip
   * ~130us+ earlier than the transceiveBits path — before the worker-dispatch + the crypto above, which
   * have now run in the reader's {nr}{ar} RX gap, OFF the FDT-critical path. Just wait our TXE + receive
   * {nr}{ar}. Otherwise (nested auth, self-test, or fast mode not armed) send the nonce the proven way. */
  const bool preFired = (priorSession == NULL) && reader_->rfalMf1EmuNonceFired();
  if (preFired) {
    const int64_t tTx = reader_->rfalMf1EmuNonceTxUs();   /* AUTH RX-end edge -> nonce TRANSMIT (worker) */
    if ((tAuthUs > 0) && (ctx->respLatencyUs == 0U)) {
      int64_t lat = tTx - tAuthUs; if (lat < 0) { lat = 0; }
      ctx->respLatencyUs = (uint16_t)(lat > 65535 ? 65535 : lat);
      /* Pre-fired: the whole turnaround IS the worker's RX-end -> TRANSMIT; crypto/build now follow it. */
      ctx->ntDispatchUs = ctx->respLatencyUs;
      ctx->ntCryptoUs   = 0U;
      ctx->ntBuildUs    = 0U;
    }
    /* Wait our TXE then receive {nr}{ar}; pre-arm the {at} reply (manual parity + NUM_TX) in the RX gap. */
    err = reader_->rfalMf1EmuRecvAfterNonce(rxPacked, (uint16_t)(sizeof(rxPacked) * 8U), &rxBits,
                                            kFlagsNonceTx, kTxRxFwt, kPackedShortBits, kFlagsEncTx);
  } else {
    /* (2) Send nt and receive the reader's encrypted {nr}{ar} in one transceive. First auth: nt is
     *     cleartext with standard parity. Nested auth: nt is encrypted under the continuing prior
     *     keystream with encrypted parity. */
    uint8_t  txNt[kPackedShortBytes] = {0};
    uint16_t txNtBits;
    uint32_t txFlags;
    if (priorSession == NULL) {
      /* W5-E2d iter-5: the cleartext nonce stays on its PROVEN auto-parity path. Sending it in the {at}'s
       * 36-bit manual-parity packed framing (iter-4) was NOT accepted by a live reader — a non-byte-aligned
       * manual-parity frame through the standard FSM transceiveBits goes out malformed (nt_in_time=0 on the
       * pm3 rig, even at ntLat 169 us, well inside the baseline that worked at 291 us). Instead the {at}'s
       * parity + NUM_TX are pre-armed during THIS transceive's {nr}{ar} RX wait (preArmAtReply below), held
       * across the session by rfalEmuParityHold(), so {at} still skips both bursts — without the nonce
       * having to carry the framing. The chip appends standard odd parity (PAR_TX_AUTO), 4 data bytes. */
      memcpy(txNt, ntBytes, 4U);
      txNtBits = 32U;
      txFlags  = kFlagsNonceTx;
    } else {
      rfalMf1CryptoState old = *priorSession;
      uint8_t cipherNt[4], parNt[4];
      buildEncryptedFrame(ntBytes, 4U, &old, cipherNt, parNt);
      packBytesWithParity(cipherNt, parNt, 4U, txNt, sizeof(txNt));
      txNtBits = kPackedShortBits;
      txFlags  = kFlagsEncTx;
    }

    reader_->rfalSetFDTListen(1172U);               /* chip hardware-times the reply edge to the FDT grid */
    const int64_t tIssue = esp_timer_get_time();
    err = transceiveBits(txNt, txNtBits, rxPacked, (uint16_t)(sizeof(rxPacked) * 8U),
                         &rxBits, txFlags, kTxRxFwt, (priorSession == NULL) /*preArmAtReply*/);
    if ((tAuthUs > 0) && (ctx->respLatencyUs == 0U)) {
      int64_t lat = tIssue - tAuthUs; if (lat < 0) { lat = 0; }
      ctx->respLatencyUs = (uint16_t)(lat > 65535 ? 65535 : lat);
      /* W5-E3: split the budget — dispatch (edge->entry) / crypto+setup / frame build+setFDT. */
      int64_t d = tEnter - tAuthUs; if (d < 0) { d = 0; }
      ctx->ntDispatchUs = (uint16_t)(d > 65535 ? 65535 : d);
      int64_t c = tCrypto - tEnter; if (c < 0) { c = 0; }
      ctx->ntCryptoUs = (uint16_t)(c > 65535 ? 65535 : c);
      int64_t b = tIssue - tCrypto; if (b < 0) { b = 0; }
      ctx->ntBuildUs = (uint16_t)(b > 65535 ? 65535 : b);
    }
  }
  if (err != ERR_NONE) { return err; }
  if (rxBits < 72U)    { return ERR_PROTO; }        /* need the full {nr}{ar} = 8 B * 9 bits */

  /* W5-E2c: the reader sent {nr}{ar}, so our (fixed) `nt` reply landed inside its FDT window — the
   * first wall is cleared. Timestamp here so atLatencyUs measures the {at} software turnaround. */
  if (priorSession == NULL) { ctx->reachedNrAr = 1U; }
  const int64_t tNrAr = esp_timer_get_time();

  /* W5-E5: the TRUE FDT reference for the {at} turnaround is the {nr}{ar} RX-done edge inside the recv spin
   * — tNrAr lags it by the worker->emuAuth dispatch (the same gap that was mis-attributed on the nonce).
   * Capture it on the pre-fired path to time the real turnaround + expose the dispatch gap. */
  const int64_t tRxDone = preFired ? reader_->rfalMf1EmuNrArRxDoneUs() : 0;
  if (preFired && (tRxDone > 0)) {
    int64_t dg = tNrAr - tRxDone; if (dg < 0) { dg = 0; }
    ctx->atDispatchUs = (uint16_t)(dg > 65535 ? 65535 : dg);
  }

  uint8_t nrarCipher[8] = {0}, nrarPar[8] = {0};
  unpackBytesWithParity(rxPacked, 8U, nrarCipher, nrarPar);

  /* (3) Continue the pre-established session (already fed nt^uid, W5-E2d): decrypt+feed `nr` (advances
   *     the keystream), decrypt {ar}, then build our {at} under the advanced keystream. The {ar} match
   *     proves the reader holds our key (auth succeeds) — but we build+send {at} regardless so a
   *     correct-key reader completes and a wrong-key one fails cleanly on its own {at} check. The {ar}
   *     VERDICT is scored after the reply is on-air, keeping only the nr-dependent cipher work (feed nr,
   *     advance past {ar}, encrypt {at}) on the FDT-critical path. */
  /* W5-F3: Flipper's exact listener crypto — crypto1_word(nr,1) then crypto1_word(0,0)
   * (mf_classic_listener.c:161). decryptFed filtered the keystream TWICE per nr bit (its own explicit
   * ks AND cryptoBit's internal filter); feeding nr as one encrypted cryptoWord pass filters once/bit
   * (nr 64->32 filters). nrPlain and parOk were both dead here — the {ar} verdict below is
   * memcmp(arPlain, expectedAr), not parOk, and Flipper never verifies RX parity — so both are dropped.
   * arPlain is still recovered (decryptAutonomous' plain output) for that memcmp. Bit-identical:
   * cryptoBigEndianBit over the BE word reproduces decryptFed's byte0-LSB-first order, and
   * encryptedInput=true makes the fed bit (ks ^ cipher) == decryptFed's recovered plaintext. */
  uint8_t arPlain[4];
  const uint32_t nrEncWord = ((uint32_t)nrarCipher[0] << 24) | ((uint32_t)nrarCipher[1] << 16) |
                             ((uint32_t)nrarCipher[2] << 8)  |  (uint32_t)nrarCipher[3];
  (void)cryptoWord(session, nrEncWord, /*encryptedInput=*/true);         /* feed nr, 1 filter/bit */
  decryptAutonomous(session, &nrarCipher[4], NULL, 4U, arPlain, NULL);   /* advance 32, no RX parity */

  /* (4) Build our encrypted {at}. */
  uint8_t atCipher[4], atPar[4];
  buildEncryptedFrame(atBytes, 4U, session, atCipher, atPar);
  /* txAt (the packed bits+parity form) is ONLY consumed by the FIFO fast-reply and the transceiveBits
   * fallback; the transparent path drives atCipher/atPar straight into the RMT waveform. Pack it lazily
   * inside those two branches so it stays off the transparent path's FDT-critical turnaround (~3-4 us). */
  uint8_t txAt[kPackedShortBytes] = {0};

  uint8_t  followPacked[kPackedBlockBytes] = {0};
  uint16_t followBits = 0U;

  /* W5-E2d: {at} is the SECOND FDT-critical reply and, unlike the fixed nonce, depends on the reader's
   * in-exchange `nr`, so it cannot be pre-computed. When the bare-metal SPI fast path is armed (the W5-E2b
   * transport, entered at selection) send it via the minimal inline arm that skips the ~20-op
   * rfalStartTransceive()/rfalPrepareTransceive() reconfiguration — that register traffic, not the cipher,
   * is what put the reply past the 86.4 us FDT grid. Keep the full transceiveBits() path as the gated
   * fallback (self-test / any non-fast context). atComputeUs = the cipher-only portion; atLatencyUs = the
   * full {nr}{ar}-received -> {at}-on-air turnaround (the budget that must fit the grid). */
  if (priorSession == NULL) {
    int64_t cu = esp_timer_get_time() - tNrAr; if (cu < 0) { cu = 0; }
    ctx->atComputeUs = (uint16_t)(cu > 65535 ? 65535 : cu);
  }
  if (SPIClass::fastActive() && (reader_->rfalMf1EmuGetAtMode() == 1)) {
    /* W5-I: register the READ-reply pre-build to run during THIS {at} reply's follow-RX idle, so the
     * READ reply's own FDT path is just the jitter-free fire. First auth only (session is in its post-
     * {at} state here); nested auths are rare and keep the on-demand build. Cleared after the call. */
    if (priorSession == NULL) {
      s_pbSession  = session;
      s_pbReader   = reader_;
      s_pbImage    = ctx->image;
      s_pbImageLen = ctx->imageLen;
      nocsif_emu_set_idle_hook(nocsif_emu_prebuild_read_hook);
    }
    /* W5-F — Flipper method: emit the encrypted {at} as the ISO14443A load-modulation waveform via
     * TRANSPARENT_MODE + RMT (data + per-byte parity), instead of the FIFO arm. The chip's rigid MRT
     * no longer gates the edge, so a clean reply goes out regardless of where the crypto landed it
     * relative to the 86.4 us grid — the point of copying Flipper. */
    int64_t tTx = 0;
    err = reader_->rfalMf1EmuTransparentReply(atCipher, atPar, 4U,
                                              followPacked, (uint16_t)(sizeof(followPacked) * 8U),
                                              &followBits, kFlagsEncTx, kTxRxFwt, &tTx);
    if (priorSession == NULL) { nocsif_emu_set_idle_hook(NULL); }   /* clear if the {at} erred pre-idle */
    if (priorSession == NULL) {
      ctx->atFastPath = 2U;   /* 2 = transparent-mode + RMT waveform (1 = FIFO arm, 0 = transceiveBits) */
      int64_t at = tTx - tNrAr; if (at < 0) { at = 0; }
      ctx->atLatencyUs = (uint16_t)(at > 65535 ? 65535 : at);
      if (tRxDone > 0) {   /* W5-E5: real turnaround from the {nr}{ar} RX-done edge (incl. dispatch) */
        int64_t atr = tTx - tRxDone; if (atr < 0) { atr = 0; }
        ctx->atLatRealUs = (uint16_t)(atr > 65535 ? 65535 : atr);
      }
    }
  } else if (SPIClass::fastActive()) {
    packBytesWithParity(atCipher, atPar, 4U, txAt, sizeof(txAt));   /* FIFO arm consumes the packed form */
    int64_t tTx = 0;
    err = reader_->rfalMf1EmuFastReply(txAt, kPackedShortBits,
                                       followPacked, (uint16_t)(sizeof(followPacked) * 8U),
                                       &followBits, kFlagsEncTx, kTxRxFwt, true /*preArmed*/, &tTx);
    if (priorSession == NULL) {
      ctx->atFastPath = 1U;
      int64_t at = tTx - tNrAr; if (at < 0) { at = 0; }
      ctx->atLatencyUs = (uint16_t)(at > 65535 ? 65535 : at);
      if (tRxDone > 0) {   /* W5-E5: real turnaround from the {nr}{ar} RX-done edge (incl. dispatch) */
        int64_t atr = tTx - tRxDone; if (atr < 0) { atr = 0; }
        ctx->atLatRealUs = (uint16_t)(atr > 65535 ? 65535 : atr);
      }
      reader_->rfalMf1EmuLastArm(ctx->atArmUs);   /* W5-E2d probe: per-burst arm breakdown */
    }
  } else {
    if (priorSession == NULL) { ctx->atLatencyUs = ctx->atComputeUs; }   /* TX edge is inside the FSM */
    packBytesWithParity(atCipher, atPar, 4U, txAt, sizeof(txAt));   /* FSM path consumes the packed form */
    err = transceiveBits(txAt, kPackedShortBits, followPacked, (uint16_t)(sizeof(followPacked) * 8U),
                         &followBits, kFlagsEncTx, kTxRxFwt);
  }

  /* {ar} verdict — scored off the FDT-critical path now that {at} is on-air. */
  const bool arOk = (memcmp(arPlain, expectedAr, 4U) == 0);
  if (arOk) { if (ctx->authOk  < 0xFFU) { ctx->authOk++;  } }
  else      { if (ctx->authFail < 0xFFU) { ctx->authFail++; } }

  /* W5-E2c / W5-G: the reader sent a frame after our {at} => it accepted {at} (second wall cleared).
   * Set this BEFORE the error return below: a receive error on the follow-up (e.g. a parity-hold lapse)
   * still proves the reader answered, so follow>0 means "{at} accepted" and follow==0 unambiguously means
   * the {at} missed the frame-delay grid (timing), not that our follow-up receive errored. */
  if ((priorSession == NULL) && (followBits > 0U)) { ctx->reachedFollow = 1U; }

  /* ADDENDUM 3 + W5-H (copy Flipper's deliver-then-judge, furi_hal_nfc_common_fifo_rx): Flipper's listener
   * receive reads the FIFO and treats ONLY a buffer overflow as fatal — it never reads the PAR/CRC/ERR IRQs,
   * so every PAR/CRC/FRAMING/collision flag the chip raises on the reader's non-standard CRYPTO1-parity frame
   * is ignored and the data bytes are delivered (we judge in software at the next decrypt; a listener never
   * verifies the reader's RX parity). The earlier form caught only ERR_PAR/ERR_CRC and bailed on whatever
   * OTHER error this receive returns (W5-H door read: follow:199 but fBits:0 => the early-return fired before
   * the serve loop => served:0). Copy Flipper fully: proceed on ANY error as long as bytes arrived; only a
   * genuinely empty receive (no frame) ends the auth. */
  if (priorSession == NULL) {   /* W5-G4: snapshot the RAW follow bytes before the /9 unpack discards them */
    s_lastFollowBits = followBits;
    s_lastFollowErr  = (int16_t)err;
    uint16_t nby = (uint16_t)((followBits + 7U) / 8U);   /* raw bytes incl a partial last byte */
    if (nby > (uint16_t)sizeof(s_lastFollowRaw)) { nby = (uint16_t)sizeof(s_lastFollowRaw); }
    for (uint16_t i = 0U; i < (uint16_t)sizeof(s_lastFollowRaw); i++) {
      s_lastFollowRaw[i] = (i < nby) ? followPacked[i] : 0U;
    }
  }

  if ((err != ERR_NONE) && (followBits == 0U)) {
    return (err == ERR_TIMEOUT && arOk) ? ERR_NONE : err;
  }

  if (priorSession == NULL) {   /* W5-H diag: raw follow count + the receive's err code, before the /9 unpack */
    ctx->followBitsRaw = followBits;
    ctx->followErr     = (int16_t)err;
  }
  uint16_t followBytes = (uint16_t)(followBits / 9U);   /* PAR_RX_KEEP => 9 bits/byte */
  if (followBytes > 18U) { followBytes = 18U; }
  if (followBytes > 0U) {
    uint8_t fPar[18];
    unpackBytesWithParity(followPacked, followBytes, follow, fPar);
  }
  *followLen = followBytes;
  return ERR_NONE;
}

/* Local CRC-A (ISO 14443-3) for the self-test's READ reply — the hardware CRC path (rfalCrc...) needs a
 * live reader_, which the self-test deliberately does not use. init 0x6363 matches appendCrcA(). */
static uint16_t selftestCrcA(const uint8_t *d, size_t n)
{
  uint16_t crc = 0x6363U;
  for (size_t i = 0; i < n; i++) {
    uint8_t b = d[i];
    b ^= (uint8_t)(crc & 0xFFU);
    b ^= (uint8_t)(b << 4);
    crc = (uint16_t)((crc >> 8) ^ ((uint16_t)b << 8) ^ ((uint16_t)b << 3) ^ ((uint16_t)b >> 4));
  }
  return crc;
}

bool RfalMf1Class::emuSelfTest(char *msg, size_t msgLen)
{
  const uint8_t  key[RFAL_MF1_KEY_LEN] = { 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5 };
  const uint32_t uid = 0xDEADBEEFU;
  const uint8_t  blk = 4U;
  uint8_t image[RFAL_MF1_BLOCK_LEN];
  for (uint8_t i = 0; i < RFAL_MF1_BLOCK_LEN; i++) { image[i] = (uint8_t)(0x10U + i); }

  /* ---- responder picks nt; derives expected {ar} and {at} (nonce-only) ---- */
  const uint32_t nt = buildReaderNonceSeed(uid, blk);
  uint32_t rp = prngSuccessor(nt, 32U);
  uint8_t  cardExpAr[4];
  for (size_t i = 0; i < 4U; i++) { rp = prngSuccessor(rp, 8U); cardExpAr[i] = (uint8_t)(rp & 0xFFU); }
  uint8_t  cardAt[4]; uint32ToBytesMsb(prngSuccessor(rp, 32U), cardAt);

  /* ---- reader receives nt, builds {nr}{ar}, remembers its expected {at} ---- */
  rfalMf1CryptoState rst; cryptoInit(&rst, key); (void)cryptoWord(&rst, nt ^ uid, false);
  uint8_t nrBytes[4]; uint32ToBytesMsb(buildReaderNonceSeed(uid ^ 0x55U, blk), nrBytes);
  uint8_t pay[8], par[8];
  uint32_t readerPrng = prngSuccessor(nt, 32U);
  for (size_t i = 0; i < 4U; i++) {
    pay[i] = (uint8_t)(cryptoByte(&rst, nrBytes[i], false) ^ nrBytes[i]);
    par[i] = (uint8_t)(cryptoFilter(rst.odd) ^ oddParity8(nrBytes[i]));
  }
  for (size_t i = 4U; i < 8U; i++) {
    readerPrng = prngSuccessor(readerPrng, 8U);
    const uint8_t pb = (uint8_t)(readerPrng & 0xFFU);
    pay[i] = (uint8_t)(cryptoByte(&rst, 0, false) ^ pb);
    par[i] = (uint8_t)(cryptoFilter(rst.odd) ^ oddParity8(pb));
  }
  uint8_t readerExpAt[4]; uint32ToBytesMsb(prngSuccessor(readerPrng, 32U), readerExpAt);

  /* ---- responder establishes session, verifies {ar}, builds {at} ---- */
  rfalMf1CryptoState cst; cryptoInit(&cst, key); (void)cryptoWord(&cst, nt ^ uid, false);
  uint8_t nrP[4], arP[4]; bool parOk = true;
  decryptFed(&cst, pay, par, 4U, nrP, &parOk);
  decryptAutonomous(&cst, &pay[4], &par[4], 4U, arP, &parOk);
  const bool arOk = (memcmp(arP, cardExpAr, 4U) == 0);
  const bool nrOk = (memcmp(nrP, nrBytes, 4U) == 0);
  uint8_t atC[4], atP[4]; buildEncryptedFrame(cardAt, 4U, &cst, atC, atP);

  /* ---- reader verifies the card's {at} (the "auth complete" signal) ---- */
  uint8_t decAt[4]; bool atParOk = true;
  for (size_t i = 0; i < 4U; i++) {
    decAt[i] = (uint8_t)(cryptoByte(&rst, 0, false) ^ atC[i]);
    if (atP[i] != (uint8_t)(cryptoFilter(rst.odd) ^ oddParity8(decAt[i]))) { atParOk = false; }
  }
  const bool atOk = atParOk && (memcmp(decAt, readerExpAt, 4U) == 0);

  /* ---- encrypted READ: reader -> card -> reader, verify CRC + data round-trips ---- */
  uint8_t rcmd[4] = { 0x30, blk, 0, 0 };
  { uint16_t c = selftestCrcA(rcmd, 2U); rcmd[2] = (uint8_t)(c & 0xFFU); rcmd[3] = (uint8_t)(c >> 8); }
  uint8_t rcmdC[4], rcmdP[4]; buildEncryptedFrame(rcmd, 4U, &rst, rcmdC, rcmdP);
  uint8_t cmdPlain[4]; decryptAutonomous(&cst, rcmdC, NULL, 4U, cmdPlain, NULL);
  const bool cmdOk = (cmdPlain[0] == 0x30U) && (cmdPlain[1] == blk);

  uint8_t reply[18] = {0};
  for (uint8_t i = 0; i < RFAL_MF1_BLOCK_LEN; i++) { reply[i] = image[i]; }
  { uint16_t c = selftestCrcA(reply, 16U); reply[16] = (uint8_t)(c & 0xFFU); reply[17] = (uint8_t)(c >> 8); }
  uint8_t repC[18], repP[18]; buildEncryptedFrame(reply, 18U, &cst, repC, repP);
  uint8_t repPlain[18]; bool repParOk = true;
  for (size_t i = 0; i < 18U; i++) {
    repPlain[i] = (uint8_t)(cryptoByte(&rst, 0, false) ^ repC[i]);
    if (repP[i] != (uint8_t)(cryptoFilter(rst.odd) ^ oddParity8(repPlain[i]))) { repParOk = false; }
  }
  const bool crcOk  = (selftestCrcA(repPlain, 16U) == ((uint16_t)repPlain[16] | ((uint16_t)repPlain[17] << 8)));
  const bool dataOk = (memcmp(repPlain, image, 16U) == 0);

  const bool pass = arOk && nrOk && atParOk && atOk && cmdOk && repParOk && crcOk && dataOk;
  if (msg != NULL && msgLen > 0) {
    snprintf(msg, msgLen,
             "E2 responder self-test %s: ar=%d nr=%d at=%d cmd=%d rdParity=%d crc=%d data=%d",
             pass ? "PASS" : "FAIL", arOk, nrOk, atOk, cmdOk, repParOk, crcOk, dataOk);
  }
  return pass;
}

ReturnCode RfalMf1Class::serveClassicEmu(EmuCtx *ctx, const uint8_t *firstCmd, uint16_t firstLen,
                                         int64_t tAuthUs)
{
  if ((reader_ == NULL) || (ctx == NULL) || (firstCmd == NULL) || (firstLen < 2U)) {
    return ERR_PARAM;
  }
  const uint8_t authCmd = firstCmd[0];
  if ((authCmd != RFAL_MF1_AUTH_KEY_A) && (authCmd != RFAL_MF1_AUTH_KEY_B)) {
    return ERR_PARAM;
  }

  /* IDLE1-WDT guard (reconciles with the idle1 session's PR #350). This command-serving loop is the one
   * core-1 path that escapes BOTH emu_loop's 600 ms window AND its 40 ms between-iteration yield: a reader
   * that keeps it fed (back-to-back READs / nested AUTHs) runs it with no yield until the 8 s idle task-WDT
   * fires. Cap the whole Classic exchange at 400 ms (checked at the TOP of the loop, so never between a
   * received frame and its reply — the FDT reply path is untouched). Break ends the exchange; the reader
   * re-selects and the worker returns to emu_loop, which yields. Normal exchanges finish in << 1 ms. */
  const int64_t  serveStart      = esp_timer_get_time();
  const int64_t  kServeDeadlineUs = 400000;

  rfalMf1CryptoState session;
  uint8_t  cmdCipher[18] = {0};
  uint16_t clen = 0U;
  const uint8_t authOkB0 = ctx->authOk;
  ReturnCode err = emuAuth(ctx, authCmd, firstCmd[1], NULL, &session, cmdCipher, &clen, tAuthUs);
  mf1TraceAdd(ctx, authCmd, firstCmd[1],
              (err == ERR_PARAM) ? 1U : (err != ERR_NONE) ? 6U : (ctx->authOk > authOkB0) ? 0U : 2U);
  if (err != ERR_NONE) { return err; }
  ctx->cmdClen = (uint8_t)(clen > 255U ? 255U : clen);   /* W5-H diag: followBytes handed to the loop */

  /* Serve the reader's encrypted commands: decrypt (autonomous, advancing the session), answer a READ
   * from the staged dump, follow a nested AUTH into a new session, and stop on HALT / anything else. */
  bool firstDecoded = false;   /* W5-H diag: capture the first post-auth command byte only */
  for (;;) {
    if ((esp_timer_get_time() - serveStart) >= kServeDeadlineUs) { break; }  /* IDLE1-WDT overall bound */
    if (clen < 2U) { break; }

    uint8_t cmdPlain[18] = {0};
    decryptAutonomous(&session, cmdCipher, NULL, clen, cmdPlain, NULL);
    const uint8_t c = cmdPlain[0];
    if (!firstDecoded) { ctx->cmd0 = cmdPlain[0]; ctx->cmd1 = cmdPlain[1]; firstDecoded = true; }   /* W5-H diag */

    if (c == 0x50U) { mf1TraceAdd(ctx, 0x50U, 0U, 4U); break; }   /* HLTA — reader halts the card */

    if (c == 0x30U) {                                       /* READ block cmdPlain[1] */
      const uint8_t blk = cmdPlain[1];

      uint8_t  rxP[kPackedBlockBytes] = {0};
      uint16_t rxB = 0U;
      ReturnCode rr;

      /* W5-I: a 4-byte READ of the PREDICTED block => fire the reply pre-built during the {at}'s idle
       * (byte-identical: same block, same deterministic keystream). The FDT path is then just the jitter-
       * free fire — on-grid, the whole point (the door ran auth+read at 255 us but denied on lateness). */
      const bool usePrebuilt = (SPIClass::fastActive() && (reader_->rfalMf1EmuGetAtMode() == 1)
                                && s_pbReady && (s_pbBlk == blk) && (clen == 4U));

      if (usePrebuilt) {
        int64_t tTx = 0;
        uint8_t stub[18] = {0};   /* preArmed ignores data/parity (fires the armed waveform) */
        rr = reader_->rfalMf1EmuTransparentReply(stub, stub, 18U, rxP, (uint16_t)(sizeof(rxP) * 8U),
                                                 &rxB, kFlagsEncTx, kTxRxFwt, &tTx,
                                                 true /*readGate*/, true /*preArmed*/);
        s_pbReady = false;   /* consumed */
        /* Advance the live session OFF the FDT path (after the reply is on-air and the follow is in), so a
         * subsequent command still decrypts right. Recomputes the identical reply only to clock the LFSR. */
        uint8_t plainReply[18] = {0};
        const uint32_t off = (uint32_t)blk * RFAL_MF1_BLOCK_LEN;
        for (uint8_t i = 0; i < RFAL_MF1_BLOCK_LEN; i++) {
          plainReply[i] = ((ctx->image != NULL) && ((off + i) < ctx->imageLen)) ? ctx->image[off + i] : 0x00U;
        }
        appendCrcA(reader_, plainReply, RFAL_MF1_BLOCK_LEN);
        uint8_t cipherReply[18], parReply[18];
        buildEncryptedFrame(plainReply, 18U, &session, cipherReply, parReply);
      } else {
        /* On-demand build. The encrypted READ reply is FDT-critical; the FIFO/FSM manual-parity path
         * mangles frames this long (PM3: 18 B -> ~11 garbled bytes), so when the transparent path is live
         * send it as a clean load-modulation waveform (streams via the bare-metal refill, readGate anchors
         * on the READ cmd's RX-done). FIFO fast arm / transceiveBits stay the non-transparent fallbacks. */
        uint8_t plainReply[18] = {0};
        const uint32_t off = (uint32_t)blk * RFAL_MF1_BLOCK_LEN;
        for (uint8_t i = 0; i < RFAL_MF1_BLOCK_LEN; i++) {
          plainReply[i] = ((ctx->image != NULL) && ((off + i) < ctx->imageLen)) ? ctx->image[off + i] : 0x00U;
        }
        appendCrcA(reader_, plainReply, RFAL_MF1_BLOCK_LEN);
        uint8_t cipherReply[18], parReply[18];
        buildEncryptedFrame(plainReply, 18U, &session, cipherReply, parReply);
        uint8_t packed[kPackedBlockBytes] = {0};
        packBytesWithParity(cipherReply, parReply, 18U, packed, sizeof(packed));
        if (SPIClass::fastActive() && (reader_->rfalMf1EmuGetAtMode() == 1)) {
          int64_t tTx = 0;
          rr = reader_->rfalMf1EmuTransparentReply(cipherReply, parReply, 18U,
                                                   rxP, (uint16_t)(sizeof(rxP) * 8U),
                                                   &rxB, kFlagsEncTx, kTxRxFwt, &tTx, true /*readGate*/, false);
        } else if (SPIClass::fastActive()) {
          rr = reader_->rfalMf1EmuFastReply(packed, kPackedBlockBits, rxP, (uint16_t)(sizeof(rxP) * 8U),
                                            &rxB, kFlagsEncTx, kTxRxFwt, false, NULL);
        } else {
          rr = transceiveBits(packed, kPackedBlockBits, rxP, (uint16_t)(sizeof(rxP) * 8U),
                              &rxB, kFlagsEncTx, kTxRxFwt);
        }
      }

      s_expectedReadBlk = blk;   /* predictor: the next session pre-builds this block */
      if (ctx->blocksServed < 0xFFU) { ctx->blocksServed++; }
      mf1TraceAdd(ctx, 0x30U, blk, ((rr != ERR_NONE) && (rxB == 0U)) ? 3U : 0U);
      /* ADDENDUM 3 + W5-H: copy Flipper's common_fifo_rx fully — any PAR/CRC/FRAMING/collision IRQ on the
       * reader's next encrypted command is ignored (we never verify RX parity); keep the bytes if any
       * arrived. Only a genuinely empty receive (reader done / FDT window missed, no bytes) ends the exchange. */
      if ((rr != ERR_NONE) && (rxB == 0U)) { break; }

      uint16_t nb = (uint16_t)(rxB / 9U);
      if (nb > 18U) { nb = 18U; }
      uint8_t np[18];
      memset(cmdCipher, 0, sizeof(cmdCipher));
      if (nb > 0U) { unpackBytesWithParity(rxP, nb, cmdCipher, np); }
      clen = nb;
      continue;
    }

    if ((c == RFAL_MF1_AUTH_KEY_A) || (c == RFAL_MF1_AUTH_KEY_B)) {   /* nested AUTH */
      rfalMf1CryptoState nsession;
      uint8_t  nfollow[18] = {0};
      uint16_t nflen = 0U;
      const uint8_t authOkBn = ctx->authOk;
      ReturnCode nr = emuAuth(ctx, c, cmdPlain[1], &session, &nsession, nfollow, &nflen, 0);
      mf1TraceAdd(ctx, c, cmdPlain[1],
                  (nr == ERR_PARAM) ? 1U : (nr != ERR_NONE) ? 6U : (ctx->authOk > authOkBn) ? 0U : 2U);
      if (nr != ERR_NONE) { break; }
      session = nsession;
      if (nflen > sizeof(cmdCipher)) { nflen = sizeof(cmdCipher); }
      memset(cmdCipher, 0, sizeof(cmdCipher));
      memcpy(cmdCipher, nfollow, nflen);
      clen = nflen;
      continue;
    }

    mf1TraceAdd(ctx, c, cmdPlain[1], 5U);
    break;   /* unsupported encrypted command (WRITE / INC / DEC / ...) — not needed to open a door */
  }

  return ERR_NONE;
}
