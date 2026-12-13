#include "rfal_mf1.h"

#include <Arduino.h>
#include <SPI.h>         /* W5-E2b: SPIClass::fastActive() — bare-metal fast-path gate for the poll */
#include <stdio.h>
#include <string.h>

#include "esp_timer.h"   /* W5-E2: AUTH->nonce turnaround against the W5-E1 hardware-edge time */
#include "esp_cpu.h"     /* W5-E2b: esp_cpu_get_cycle_count — tight-spin budget in the FDT window */
#include "esp_attr.h"    /* W5-E2d: IRAM_ATTR — keep the hot CRYPTO1 bit-mill off flash (no icache miss in the FDT) */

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

uint8_t cryptoBigEndianBit(uint32_t value, uint8_t bit)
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

uint32_t cryptoWord(rfalMf1CryptoState *state, uint32_t inWord, bool encryptedInput)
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
    const uint8_t expPar = (uint8_t)(cryptoFilter(s->odd) ^ oddParity8(pb));
    if ((parity != NULL) && (parityOk != NULL) && (parity[i] != expPar)) { *parityOk = false; }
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

ReturnCode RfalMf1Class::emuAuth(EmuCtx *ctx, uint8_t authCmd, uint8_t blockNo,
                                 const rfalMf1CryptoState *priorSession, rfalMf1CryptoState *session,
                                 uint8_t *follow, uint16_t *followLen, int64_t tAuthUs)
{
  if ((reader_ == NULL) || (ctx == NULL) || (session == NULL) ||
      (follow == NULL) || (followLen == NULL)) {
    return ERR_PARAM;
  }
  *followLen = 0U;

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

  uint8_t  rxPacked[kPackedBlockBytes] = {0};
  uint16_t rxBits = 0U;
  reader_->rfalSetFDTListen(1172U);                 /* chip hardware-times the reply edge to the FDT grid */
  const int64_t tIssue = esp_timer_get_time();
  ReturnCode err = transceiveBits(txNt, txNtBits, rxPacked, (uint16_t)(sizeof(rxPacked) * 8U),
                                  &rxBits, txFlags, kTxRxFwt, (priorSession == NULL) /*preArmAtReply*/);
  if ((tAuthUs > 0) && (ctx->respLatencyUs == 0U)) {
    int64_t lat = tIssue - tAuthUs; if (lat < 0) { lat = 0; }
    ctx->respLatencyUs = (uint16_t)(lat > 65535 ? 65535 : lat);
  }
  if (err != ERR_NONE) { return err; }
  if (rxBits < 72U)    { return ERR_PROTO; }        /* need the full {nr}{ar} = 8 B * 9 bits */

  /* W5-E2c: the reader sent {nr}{ar}, so our (fixed) `nt` reply landed inside its FDT window — the
   * first wall is cleared. Timestamp here so atLatencyUs measures the {at} software turnaround. */
  if (priorSession == NULL) { ctx->reachedNrAr = 1U; }
  const int64_t tNrAr = esp_timer_get_time();

  uint8_t nrarCipher[8] = {0}, nrarPar[8] = {0};
  unpackBytesWithParity(rxPacked, 8U, nrarCipher, nrarPar);

  /* (3) Continue the pre-established session (already fed nt^uid, W5-E2d): decrypt+feed `nr` (advances
   *     the keystream), decrypt {ar}, then build our {at} under the advanced keystream. The {ar} match
   *     proves the reader holds our key (auth succeeds) — but we build+send {at} regardless so a
   *     correct-key reader completes and a wrong-key one fails cleanly on its own {at} check. The {ar}
   *     VERDICT is scored after the reply is on-air, keeping only the nr-dependent cipher work (feed nr,
   *     advance past {ar}, encrypt {at}) on the FDT-critical path. */
  uint8_t nrPlain[4], arPlain[4];
  bool parOk = true;
  decryptFed(session, nrarCipher, nrarPar, 4U, nrPlain, &parOk);
  decryptAutonomous(session, &nrarCipher[4], &nrarPar[4], 4U, arPlain, &parOk);

  /* (4) Build our encrypted {at}. */
  uint8_t atCipher[4], atPar[4];
  buildEncryptedFrame(atBytes, 4U, session, atCipher, atPar);
  uint8_t txAt[kPackedShortBytes] = {0};
  packBytesWithParity(atCipher, atPar, 4U, txAt, sizeof(txAt));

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
  if (SPIClass::fastActive()) {
    int64_t tTx = 0;
    err = reader_->rfalMf1EmuFastReply(txAt, kPackedShortBits,
                                       followPacked, (uint16_t)(sizeof(followPacked) * 8U),
                                       &followBits, kFlagsEncTx, kTxRxFwt, true /*preArmed*/, &tTx);
    if (priorSession == NULL) {
      ctx->atFastPath = 1U;
      int64_t at = tTx - tNrAr; if (at < 0) { at = 0; }
      ctx->atLatencyUs = (uint16_t)(at > 65535 ? 65535 : at);
      reader_->rfalMf1EmuLastArm(ctx->atArmUs);   /* W5-E2d probe: per-burst arm breakdown */
    }
  } else {
    if (priorSession == NULL) { ctx->atLatencyUs = ctx->atComputeUs; }   /* TX edge is inside the FSM */
    err = transceiveBits(txAt, kPackedShortBits, followPacked, (uint16_t)(sizeof(followPacked) * 8U),
                         &followBits, kFlagsEncTx, kTxRxFwt);
  }

  /* {ar} verdict — scored off the FDT-critical path now that {at} is on-air. */
  const bool arOk = (memcmp(arPlain, expectedAr, 4U) == 0);
  if (arOk) { if (ctx->authOk  < 0xFFU) { ctx->authOk++;  } }
  else      { if (ctx->authFail < 0xFFU) { ctx->authFail++; } }

  if (err != ERR_NONE) { return (err == ERR_TIMEOUT && arOk) ? ERR_NONE : err; }
  /* W5-E2c: the reader sent a frame after our {at} => it accepted {at} (second wall cleared). */
  if ((priorSession == NULL) && (followBits > 0U)) { ctx->reachedFollow = 1U; }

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
  ReturnCode err = emuAuth(ctx, authCmd, firstCmd[1], NULL, &session, cmdCipher, &clen, tAuthUs);
  if (err != ERR_NONE) { return err; }

  /* Serve the reader's encrypted commands: decrypt (autonomous, advancing the session), answer a READ
   * from the staged dump, follow a nested AUTH into a new session, and stop on HALT / anything else. */
  for (;;) {
    if ((esp_timer_get_time() - serveStart) >= kServeDeadlineUs) { break; }  /* IDLE1-WDT overall bound */
    if (clen < 2U) { break; }

    uint8_t cmdPlain[18] = {0};
    decryptAutonomous(&session, cmdCipher, NULL, clen, cmdPlain, NULL);
    const uint8_t c = cmdPlain[0];

    if (c == 0x50U) { break; }                              /* HLTA — reader halts the card */

    if (c == 0x30U) {                                       /* READ block cmdPlain[1] */
      const uint8_t blk = cmdPlain[1];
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

      uint8_t  rxP[kPackedBlockBytes] = {0};
      uint16_t rxB = 0U;
      /* W5-E2d: the encrypted READ reply is FDT-critical too (reader expects it inside the same 86.4 us
       * grid as {at}), so take the bare-metal arm when the fast path is live, mirroring the {at} reply.
       * Falls back to transceiveBits otherwise. */
      ReturnCode rr = SPIClass::fastActive()
          ? reader_->rfalMf1EmuFastReply(packed, kPackedBlockBits, rxP, (uint16_t)(sizeof(rxP) * 8U),
                                         &rxB, kFlagsEncTx, kTxRxFwt, false /*preArmed: READ differs in
                                         length, so NUM_TX must be re-set; parity is a held no-op*/, NULL)
          : transceiveBits(packed, kPackedBlockBits, rxP, (uint16_t)(sizeof(rxP) * 8U),
                           &rxB, kFlagsEncTx, kTxRxFwt);
      if (ctx->blocksServed < 0xFFU) { ctx->blocksServed++; }
      if (rr != ERR_NONE) { break; }                        /* reader done / FDT window missed */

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
      ReturnCode nr = emuAuth(ctx, c, cmdPlain[1], &session, &nsession, nfollow, &nflen, 0);
      if (nr != ERR_NONE) { break; }
      session = nsession;
      if (nflen > sizeof(cmdCipher)) { nflen = sizeof(cmdCipher); }
      memset(cmdCipher, 0, sizeof(cmdCipher));
      memcpy(cmdCipher, nfollow, nflen);
      clen = nflen;
      continue;
    }

    break;   /* unsupported encrypted command (WRITE / INC / DEC / ...) — not needed to open a door */
  }

  return ERR_NONE;
}
