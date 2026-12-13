/*
 * NocSif — iCLASS / PicoPass crypto (key diversification + reader MAC + iClass CRC).
 *
 * A self-contained port of the Proxmark3 (RfidResearchGroup) "optimized" iClass cipher
 * reconstruction (optimized_cipher / optimized_ikeys / optimized_elite / optimized_cipherutils),
 * itself derived from Garcia/de Koning Gans/Verdult/Meriac "Dismantling iClass". Used ONLY to
 * read the operator's own iCLASS/PicoPass credentials on owned hardware (authorized testing).
 *
 * The key diversification path uses single-DES via ESP-IDF's bundled mbedTLS; the hash0 / MAC
 * math is pure integer logic (host-validated against the paper's test vectors — see
 * scratchpad test harness referenced in the PR). All functions are pure (no hardware access).
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The published HID iCLASS legacy standard debit key (Kd). Opens the application area of the
 * vast majority of un-diversified / standard-keyed legacy iCLASS cards. */
extern const uint8_t ICLASS_STD_KEY[8];

/* CRC-16/iCLASS over d[0..n). poly 0x1021 (reflected 0x8408), init 0x4807 (reflected 0xE012),
 * refin=refout=true, NO xorout. check=0xF0B8; residue over data+CRC == 0. iClass appends the
 * CRC over the BLOCK/DATA bytes only (the leading command byte is not covered). */
uint16_t iclass_crc16(const uint8_t *d, size_t n);

/* Append the 2-byte iClass CRC of d[0..n) at d[n], d[n+1] (little-endian: lo, hi). Buffer must
 * hold n+2 bytes. n is the covered span only — e.g. for a READ frame {0x0C, blk} pass &buf[1]
 * (the block byte) with n=1 so the CRC covers the block, not the 0x0C opcode. */
void iclass_add_crc(uint8_t *d, size_t n);

/* Diversified card key: div_key = hash0(DES_enc(csn, key)); elite=true adds the HID Elite
 * keytable derivation (hash1/hash2 + permute). csn = 8-byte block-0 CSN, key = 8-byte master. */
void iclass_calc_div_key(const uint8_t *csn, const uint8_t *key, uint8_t *div_key, bool elite);

/* Reader MAC over cc_nr = e-purse[8] || NR[4] with the diversified key. mac[4] out.
 * Natural byte order (as read off the card); NR is normally all-zero for a read auth. */
void iclass_reader_mac(const uint8_t cc_nr[12], const uint8_t div_key[8], uint8_t mac[4]);

/* Low-level hash0 (exposed for host self-test): c = DES-encrypted CSN as a big-endian u64. */
void iclass_hash0(uint64_t c, uint8_t k[8]);

/* One-block single-DES ECB (self-contained FIPS-46 core; mbedTLS DES is compiled out — see .c).
 * decrypt=0 encrypts, 1 decrypts. Shared so the NFC reader can compose 2-key 3DES for the
 * MIFARE Ultralight-C AUTHENTICATE handshake (nfc.cpp) without carrying a second DES. */
void nocsif_des_ecb(int decrypt, const uint8_t key[8], const uint8_t in[8], uint8_t out[8]);

#ifdef __cplusplus
}
#endif
