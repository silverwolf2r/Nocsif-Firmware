/*
 * NocSif — iCLASS / PicoPass crypto. See iclass_crypto.h.
 *
 * Verbatim port of the Proxmark3 (RfidResearchGroup) on-device "optimized" iClass cipher
 * reconstruction — optimized_cipher.c / optimized_ikeys.c / optimized_elite.c /
 * optimized_cipherutils.c — GPLv3, (C) 2014 Martin Holst Swende & Proxmark3 contributors,
 * based on Garcia/de Koning Gans/Verdult/Meriac "Dismantling iClass". Kept byte-for-byte
 * faithful to the reference so the published test vectors hold (host-validated with zig cc).
 *
 * WARNING (carried over from the upstream headers): this is a cipher reconstruction created for
 * experimentation / education. In NocSif it is used solely to read the operator's own iCLASS
 * credentials on owned hardware for authorized security testing.
 */
#include "iclass_crypto.h"

#include <string.h>
/* NOTE: ESP-IDF's bundled mbedTLS is compiled with MBEDTLS_DES_C disabled (DES is deprecated and
 * CONFIG_MBEDTLS_DES_C is off in the arduino-esp32 precompiled libs), so the mbedtls_des_* symbols
 * are NOT in libmbedcrypto.a — linking against them fails. iClass key diversification only needs
 * single-DES ECB, so we carry a small self-contained FIPS-46 DES here instead (nd_des_* below),
 * host-validated against the Proxmark iClass DES vectors. */

/* HID iCLASS legacy standard debit key (Kd). */
const uint8_t ICLASS_STD_KEY[8] = { 0xAE, 0xA6, 0x84, 0xA6, 0xDA, 0xB2, 0x32, 0x78 };

/* =====================================================================================
 * CRC-16/iCLASS  — matches Proxmark crc16_iclass() = crc16_fast(d,n,0x4807,refin,refout),
 * i.e. CRC-CCITT poly 0x1021 with init 0x4807, reflected in and out, and NO final xorout
 * (the catalog "xorout 0x0BC3" is absorbed into the residue; applying it here is wrong).
 * Implemented as the equivalent reflected bit-by-bit loop: reflected poly 0x8408, init
 * reflect16(0x4807) = 0xE012. Verified against the known command CRCs: iclass_crc16({0x00})
 * = 0x3373 -> appended little-endian {0x73,0x33} (IDENTIFY); {0x01}->0x22FA->{0xFA,0x22};
 * {0x05}->0x64DE->{0xDE,0x64}; and residue over {blk, lo, hi} == 0.
 *
 * NB: iClass computes the frame CRC over the command's DATA ONLY (the block number for a
 * READ — a single byte), NOT the leading command byte (cf. Proxmark AddCrc(pagesel+1, 1)).
 * ===================================================================================== */
uint16_t iclass_crc16(const uint8_t *d, size_t n)
{
    uint16_t crc = 0xE012;   /* reflect16(0x4807) */
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1U) ? (uint16_t)((crc >> 1) ^ 0x8408U) : (uint16_t)(crc >> 1);  /* reflect16(0x1021) */
        }
    }
    return crc;
}

/* Append the 2-byte iClass CRC of d[0..n) at d[n],d[n+1] (little-endian). Call on the DATA
 * region only — e.g. iclass_add_crc(read_frame + 1, 1) to CRC just the block number. */
void iclass_add_crc(uint8_t *d, size_t n)
{
    uint16_t crc = iclass_crc16(d, n);
    d[n]     = (uint8_t)(crc & 0xFF);
    d[n + 1] = (uint8_t)(crc >> 8);
}

/* =====================================================================================
 * cipherutils — bitstreams + byte<->u64
 * ===================================================================================== */
typedef struct { const uint8_t *buffer; uint32_t numbits; uint32_t position; } BitstreamIn_t;
typedef struct { uint8_t *buffer; uint32_t numbits; uint32_t position; } BitstreamOut_t;

static bool tailBit(BitstreamIn_t *s)
{
    int bitpos = s->numbits - 1 - (s->position++);
    int bytepos = bitpos >> 3;
    bitpos &= 7;
    return (*(s->buffer + bytepos) >> (7 - bitpos)) & 1;
}
static void pushBit(BitstreamOut_t *s, bool bit)
{
    int bytepos = s->position >> 3;
    int bitpos = s->position & 7;
    *(s->buffer + bytepos) |= (bit) << (7 - bitpos);
    s->position++;
    s->numbits++;
}
static void push6bits(BitstreamOut_t *s, uint8_t bits)
{
    pushBit(s, bits & 0x20);
    pushBit(s, bits & 0x10);
    pushBit(s, bits & 0x08);
    pushBit(s, bits & 0x04);
    pushBit(s, bits & 0x02);
    pushBit(s, bits & 0x01);
}
static int bitsLeft(BitstreamIn_t *s) { return s->numbits - s->position; }

static uint64_t x_bytes_to_num(const uint8_t *src, size_t len)
{
    uint64_t num = 0;
    while (len--) { num = (num << 8) | (*src); src++; }
    return num;
}

/* =====================================================================================
 * nd_des — self-contained single-DES (ECB), FIPS-46. Standalone because ESP-IDF's mbedTLS is
 * built without MBEDTLS_DES_C (see note at top). Permutation-table reference implementation;
 * host-validated: nd_des_crypt(enc, {AE A6 84 A6 DA B2 32 78}, 0x0000000000000000) =
 * {8B AC 60 1F 53 B8 ED 11} and nd_des_crypt(enc, {6C 8D 44 F9 2A 2D 01 BF}, 0xBBBBAAAABBBBEEEE) =
 * 0xD6AD3CA619659E6B (Proxmark ikeys test vectors), plus the full div-key testcases.
 * ===================================================================================== */
static const uint8_t ND_IP[64] = {
    58,50,42,34,26,18,10, 2, 60,52,44,36,28,20,12, 4,
    62,54,46,38,30,22,14, 6, 64,56,48,40,32,24,16, 8,
    57,49,41,33,25,17, 9, 1, 59,51,43,35,27,19,11, 3,
    61,53,45,37,29,21,13, 5, 63,55,47,39,31,23,15, 7 };
static const uint8_t ND_FP[64] = {
    40, 8,48,16,56,24,64,32, 39, 7,47,15,55,23,63,31,
    38, 6,46,14,54,22,62,30, 37, 5,45,13,53,21,61,29,
    36, 4,44,12,52,20,60,28, 35, 3,43,11,51,19,59,27,
    34, 2,42,10,50,18,58,26, 33, 1,41, 9,49,17,57,25 };
static const uint8_t ND_E[48] = {
    32, 1, 2, 3, 4, 5,  4, 5, 6, 7, 8, 9,  8, 9,10,11,12,13, 12,13,14,15,16,17,
    16,17,18,19,20,21, 20,21,22,23,24,25, 24,25,26,27,28,29, 28,29,30,31,32, 1 };
static const uint8_t ND_P[32] = {
    16, 7,20,21, 29,12,28,17,  1,15,23,26,  5,18,31,10,
     2, 8,24,14, 32,27, 3, 9, 19,13,30, 6, 22,11, 4,25 };
static const uint8_t ND_PC1[56] = {
    57,49,41,33,25,17, 9,  1,58,50,42,34,26,18, 10, 2,59,51,43,35,27, 19,11, 3,60,52,44,36,
    63,55,47,39,31,23,15,  7,62,54,46,38,30,22, 14, 6,61,53,45,37,29, 21,13, 5,28,20,12, 4 };
static const uint8_t ND_PC2[48] = {
    14,17,11,24, 1, 5,  3,28,15, 6,21,10, 23,19,12, 4,26, 8, 16, 7,27,20,13, 2,
    41,52,31,37,47,55, 30,40,51,45,33,48, 44,49,39,56,34,53, 46,42,50,36,29,32 };
static const uint8_t ND_SHIFT[16] = { 1,1,2,2,2,2,2,2, 1,2,2,2,2,2,2,1 };
static const uint8_t ND_SBOX[8][64] = {
    { 14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7, 0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,
       4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0, 15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13 },
    { 15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10, 3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,
       0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15, 13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9 },
    { 10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8, 13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,
       13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7, 1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12 },
    { 7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15, 13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,
       10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4, 3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14 },
    { 2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9, 14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,
       4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14, 11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3 },
    { 12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11, 10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,
       9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6, 4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13 },
    { 4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1, 13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,
       1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2, 6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12 },
    { 13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7, 1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,
       7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8, 2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11 }
};

static int nd_getbit(const uint8_t *src, int n)   /* n is 1-indexed from the MSB of src[0] */
{
    n--; return (src[n >> 3] >> (7 - (n & 7))) & 1;
}
static void nd_setbit(uint8_t *dst, int n, int v)
{
    n--;
    if (v) { dst[n >> 3] |= (uint8_t)(1U << (7 - (n & 7))); }
    else   { dst[n >> 3] &= (uint8_t)~(1U << (7 - (n & 7))); }
}
static void nd_permute(const uint8_t *src, uint8_t *dst, const uint8_t *table, int n)
{
    int bytes = (n + 7) / 8;
    for (int i = 0; i < bytes; i++) { dst[i] = 0; }
    for (int i = 0; i < n; i++) { nd_setbit(dst, i + 1, nd_getbit(src, table[i])); }
}

/* Build the 16 round subkeys (48 bits / 6 bytes each) from an 8-byte key; decrypt reverses order. */
static void nd_des_keyschedule(const uint8_t key[8], uint8_t sk[16][6], int decrypt)
{
    uint8_t cd[7]; nd_permute(key, cd, ND_PC1, 56);   /* 56-bit C||D in the top 56 bits of cd[7] */
    uint32_t C = 0, D = 0;
    for (int i = 0; i < 28; i++) { C = (C << 1) | (uint32_t)nd_getbit(cd, i + 1);      }
    for (int i = 0; i < 28; i++) { D = (D << 1) | (uint32_t)nd_getbit(cd, i + 1 + 28); }
    for (int r = 0; r < 16; r++) {
        for (int s = 0; s < ND_SHIFT[r]; s++) {
            C = ((C << 1) | (C >> 27)) & 0x0FFFFFFFU;
            D = ((D << 1) | (D >> 27)) & 0x0FFFFFFFU;
        }
        uint8_t cd2[7] = {0};
        for (int i = 0; i < 28; i++) { nd_setbit(cd2, i + 1,      (int)((C >> (27 - i)) & 1)); }
        for (int i = 0; i < 28; i++) { nd_setbit(cd2, i + 1 + 28, (int)((D >> (27 - i)) & 1)); }
        int idx = decrypt ? (15 - r) : r;
        nd_permute(cd2, sk[idx], ND_PC2, 48);
    }
}

static void nd_des_crypt_sk(const uint8_t sk[16][6], const uint8_t in[8], uint8_t out[8])
{
    uint8_t ip[8]; nd_permute(in, ip, ND_IP, 64);
    uint32_t L = 0, R = 0;
    for (int i = 0; i < 32; i++) { L = (L << 1) | (uint32_t)nd_getbit(ip, i + 1);      }
    for (int i = 0; i < 32; i++) { R = (R << 1) | (uint32_t)nd_getbit(ip, i + 1 + 32); }
    for (int r = 0; r < 16; r++) {
        uint8_t rb[4];
        rb[0] = (uint8_t)(R >> 24); rb[1] = (uint8_t)(R >> 16);
        rb[2] = (uint8_t)(R >> 8);  rb[3] = (uint8_t)R;
        uint8_t e[6]; nd_permute(rb, e, ND_E, 48);           /* expand R: 32 -> 48 */
        for (int i = 0; i < 6; i++) { e[i] ^= sk[r][i]; }    /* XOR round key */
        uint8_t sout[4] = {0};                               /* 8 S-boxes: 48 -> 32 */
        for (int b = 0; b < 8; b++) {
            int base = b * 6;
            int b0 = nd_getbit(e, base + 1), b1 = nd_getbit(e, base + 2),
                b2 = nd_getbit(e, base + 3), b3 = nd_getbit(e, base + 4),
                b4 = nd_getbit(e, base + 5), b5 = nd_getbit(e, base + 6);
            int row = (b0 << 1) | b5;
            int col = (b1 << 3) | (b2 << 2) | (b3 << 1) | b4;
            uint8_t v = ND_SBOX[b][row * 16 + col] & 0x0F;
            for (int k = 0; k < 4; k++) { nd_setbit(sout, b * 4 + k + 1, (v >> (3 - k)) & 1); }
        }
        uint8_t pp[4]; nd_permute(sout, pp, ND_P, 32);       /* P permutation */
        uint32_t f = ((uint32_t)pp[0] << 24) | ((uint32_t)pp[1] << 16) |
                     ((uint32_t)pp[2] << 8) | (uint32_t)pp[3];
        uint32_t newR = L ^ f;
        L = R; R = newR;
    }
    uint8_t preout[8];                                       /* note: R||L (pre-output swap) */
    preout[0] = (uint8_t)(R >> 24); preout[1] = (uint8_t)(R >> 16);
    preout[2] = (uint8_t)(R >> 8);  preout[3] = (uint8_t)R;
    preout[4] = (uint8_t)(L >> 24); preout[5] = (uint8_t)(L >> 16);
    preout[6] = (uint8_t)(L >> 8);  preout[7] = (uint8_t)L;
    nd_permute(preout, out, ND_FP, 64);
}

/* ECB single-block DES. decrypt=0 encrypts, decrypt=1 decrypts. */
static void nd_des_crypt(int decrypt, const uint8_t key[8], const uint8_t in[8], uint8_t out[8])
{
    uint8_t sk[16][6];
    nd_des_keyschedule(key, sk, decrypt);
    nd_des_crypt_sk(sk, in, out);
}

/* Public one-block single-DES ECB primitive (thin wrapper over the host-validated core above).
 * Exposed so the NFC reader can build 2-key 3DES for the Ultralight-C AUTHENTICATE handshake
 * without a second DES copy (ESP-IDF's mbedTLS has CONFIG_MBEDTLS_DES_C off — see the note up top). */
void nocsif_des_ecb(int decrypt, const uint8_t key[8], const uint8_t in[8], uint8_t out[8])
{
    nd_des_crypt(decrypt, key, in, out);
}

/* =====================================================================================
 * ikeys — hash0 + diversifyKey  (key diversification; single-DES via nd_des above)
 * ===================================================================================== */
static const uint8_t pi[35] = {
    0x0F, 0x17, 0x1B, 0x1D, 0x1E, 0x27, 0x2B, 0x2D,
    0x2E, 0x33, 0x35, 0x39, 0x36, 0x3A, 0x3C, 0x47,
    0x4B, 0x4D, 0x4E, 0x53, 0x55, 0x56, 0x59, 0x5A,
    0x5C, 0x63, 0x65, 0x66, 0x69, 0x6A, 0x6C, 0x71,
    0x72, 0x74, 0x78
};

static uint8_t getSixBitByte(uint64_t c, int n) { return (c >> (42 - 6 * n)) & 0x3F; }

static void pushbackSixBitByte(uint64_t *c, uint8_t z, int n)
{
    uint64_t masked = z & 0x3F;
    uint64_t eraser = 0x3F;
    masked <<= 42 - 6 * n;
    eraser <<= 42 - 6 * n;
    eraser = ~eraser;
    (*c) &= eraser;
    (*c) |= masked;
}
static uint64_t swapZvalues(uint64_t c)
{
    uint64_t newz = 0;
    pushbackSixBitByte(&newz, getSixBitByte(c, 0), 7);
    pushbackSixBitByte(&newz, getSixBitByte(c, 1), 6);
    pushbackSixBitByte(&newz, getSixBitByte(c, 2), 5);
    pushbackSixBitByte(&newz, getSixBitByte(c, 3), 4);
    pushbackSixBitByte(&newz, getSixBitByte(c, 4), 3);
    pushbackSixBitByte(&newz, getSixBitByte(c, 5), 2);
    pushbackSixBitByte(&newz, getSixBitByte(c, 6), 1);
    pushbackSixBitByte(&newz, getSixBitByte(c, 7), 0);
    newz |= (c & 0xFFFF000000000000);
    return newz;
}
static uint64_t ck(int i, int j, uint64_t z)
{
    if (i == 1 && j == -1) {
        return z;
    } else if (j == -1) {
        return ck(i - 1, i - 2, z);
    }
    if (getSixBitByte(z, i) == getSixBitByte(z, j)) {
        uint64_t newz = 0;
        for (int c = 0; c < 4; c++) {
            uint8_t val = getSixBitByte(z, c);
            if (c == i) pushbackSixBitByte(&newz, j, c);
            else        pushbackSixBitByte(&newz, val, c);
        }
        return ck(i, j - 1, newz);
    } else {
        return ck(i, j - 1, z);
    }
}
static uint64_t check(uint64_t z)
{
    uint64_t ck1 = ck(3, 2, z);
    uint64_t ck2 = ck(3, 2, z << 24);
    ck1 &= 0x00000000FFFFFF000000;
    ck2 &= 0x00000000FFFFFF000000;
    return ck1 | ck2 >> 24;
}
static void permute(BitstreamIn_t *p_in, uint64_t z, int l, int r, BitstreamOut_t *out)
{
    if (bitsLeft(p_in) == 0) return;
    if (tailBit(p_in)) {
        uint8_t zl = getSixBitByte(z, l);
        push6bits(out, zl + 1);
        permute(p_in, z, l + 1, r, out);
    } else {
        uint8_t zr = getSixBitByte(z, r);
        push6bits(out, zr);
        permute(p_in, z, l, r + 1, out);
    }
}

void iclass_hash0(uint64_t c, uint8_t k[8])
{
    c = swapZvalues(c);
    uint8_t x = (c & 0xFF00000000000000) >> 56;
    uint8_t y = (c & 0x00FF000000000000) >> 48;
    uint64_t zP = 0;

    for (int n = 0; n < 4; n++) {
        uint8_t zn  = getSixBitByte(c, n);
        uint8_t zn4 = getSixBitByte(c, n + 4);
        uint8_t _zn  = (zn % (63 - n)) + n;
        uint8_t _zn4 = (zn4 % (64 - n)) + n;
        pushbackSixBitByte(&zP, _zn, n);
        pushbackSixBitByte(&zP, _zn4, n + 4);
    }

    uint64_t zCaret = check(zP);
    uint8_t p = pi[x % 35];
    if (x & 1) p = ~p;

    BitstreamIn_t p_in = { &p, 8, 0 };
    uint8_t outbuffer[] = {0, 0, 0, 0, 0, 0, 0, 0};
    BitstreamOut_t out = { outbuffer, 0, 0 };
    permute(&p_in, zCaret, 0, 4, &out);

    uint64_t zTilde = x_bytes_to_num(outbuffer, sizeof(outbuffer));
    zTilde >>= 16;

    for (int i = 0; i < 8; i++) {
        k[i] = 0;
        k[i] |= (y << (7 - i)) & 0x80;
        uint8_t zTilde_i = getSixBitByte(zTilde, i);
        zTilde_i <<= 1;
        uint8_t p_i = p >> i & 0x1;
        if (k[i]) {               /* yi = 1 */
            k[i] |= ~zTilde_i & 0x7E;
            k[i] |= p_i & 1;
            k[i] += 1;
        } else {
            k[i] |= zTilde_i & 0x7E;
            k[i] |= (~p_i) & 1;
        }
    }
}

static void diversifyKey(const uint8_t *csn, const uint8_t *key, uint8_t *div_key)
{
    uint8_t crypted_csn[8] = {0};
    nd_des_crypt(0, key, csn, crypted_csn);           /* DES-encrypt the CSN under the master key */
    uint64_t c_csn = x_bytes_to_num(crypted_csn, sizeof(crypted_csn));
    iclass_hash0(c_csn, div_key);
}

/* =====================================================================================
 * elite — permutekey / hash1 / hash2 / rk  (HID Elite keytable derivation)
 * ===================================================================================== */
static void permutekey_rev(const uint8_t key[8], uint8_t dest[8])
{
    for (int i = 0; i < 8; i++) {
        dest[7 - i] = (((key[0] & (0x80 >> i)) >> (7 - i)) << 7) |
                      (((key[1] & (0x80 >> i)) >> (7 - i)) << 6) |
                      (((key[2] & (0x80 >> i)) >> (7 - i)) << 5) |
                      (((key[3] & (0x80 >> i)) >> (7 - i)) << 4) |
                      (((key[4] & (0x80 >> i)) >> (7 - i)) << 3) |
                      (((key[5] & (0x80 >> i)) >> (7 - i)) << 2) |
                      (((key[6] & (0x80 >> i)) >> (7 - i)) << 1) |
                      (((key[7] & (0x80 >> i)) >> (7 - i)) << 0);
    }
}
static uint8_t rr(uint8_t v) { return v >> 1 | ((v & 1) << 7); }
static uint8_t rl(uint8_t v) { return v << 1 | ((v & 0x80) >> 7); }
static uint8_t swapn(uint8_t v) { return ((v >> 4) & 0xFF) | ((v & 0xFF) << 4); }

static void hash1(const uint8_t csn[8], uint8_t k[8])
{
    k[0] = csn[0] ^ csn[1] ^ csn[2] ^ csn[3] ^ csn[4] ^ csn[5] ^ csn[6] ^ csn[7];
    k[1] = csn[0] + csn[1] + csn[2] + csn[3] + csn[4] + csn[5] + csn[6] + csn[7];
    k[2] = rr(swapn(csn[2] + k[1]));
    k[3] = rl(swapn(csn[3] + k[0]));
    k[4] = ~rr(csn[4] + k[2]) + 1;
    k[5] = ~rl(csn[5] + k[3]) + 1;
    k[6] = rr(csn[6] + (k[4] ^ 0x3c));
    k[7] = rl(csn[7] + (k[5] ^ 0xc3));
    for (int i = 0; i < 8; i++) k[i] &= 0x7F;
}
static void rk(const uint8_t *key, uint8_t n, uint8_t *outp_key)
{
    memcpy(outp_key, key, 8);
    while (n-- > 0) {
        for (int j = 0; j < 8; j++) outp_key[j] = rl(outp_key[j]);
    }
}
static void desdecrypt_iclass(uint8_t *iclass_key, uint8_t *input, uint8_t *output)
{
    uint8_t key_std[8] = {0};
    permutekey_rev(iclass_key, key_std);
    nd_des_crypt(1, key_std, input, output);          /* DES-decrypt */
}
static void desencrypt_iclass(uint8_t *iclass_key, uint8_t *input, uint8_t *output)
{
    uint8_t key_std[8] = {0};
    permutekey_rev(iclass_key, key_std);
    nd_des_crypt(0, key_std, input, output);          /* DES-encrypt */
}
static void hash2(uint8_t *key64, uint8_t *outp_keytable)
{
    uint8_t key64_negated[8] = {0};
    uint8_t z[8][8] = {{0}};
    uint8_t y[8][8] = {{0}};
    uint8_t temp_output[8] = {0};

    for (int i = 0; i < 8; i++) key64_negated[i] = ~key64[i];
    desencrypt_iclass(key64, key64_negated, z[0]);
    desdecrypt_iclass(z[0], key64_negated, y[0]);
    for (int i = 1; i < 8; i++) {
        rk(key64, i, temp_output);
        desdecrypt_iclass(temp_output, z[i - 1], z[i]);
        desencrypt_iclass(temp_output, y[i - 1], y[i]);
    }
    if (outp_keytable != NULL) {
        for (int i = 0; i < 8; i++) {
            memcpy(outp_keytable + i * 16, y[i], 8);
            memcpy(outp_keytable + 8 + i * 16, z[i], 8);
        }
    }
}

void iclass_calc_div_key(const uint8_t *csn, const uint8_t *key, uint8_t *div_key, bool elite)
{
    if (elite) {
        uint8_t keytable[128] = {0};
        uint8_t key_index[8] = {0};
        uint8_t key_sel[8] = {0};
        uint8_t key_sel_p[8] = {0};
        uint8_t mkey[8];
        memcpy(mkey, key, 8);                 /* hash2 mutates nothing but takes non-const */
        hash2(mkey, keytable);
        hash1(csn, key_index);
        for (uint8_t i = 0; i < 8; i++) key_sel[i] = keytable[key_index[i]];
        permutekey_rev(key_sel, key_sel_p);
        diversifyKey(csn, key_sel_p, div_key);
    } else {
        diversifyKey(csn, key, div_key);
    }
}

/* =====================================================================================
 * optimized_cipher — the iClass MAC (reader signature)
 * ===================================================================================== */
static const uint8_t opt_select_LUT[256] = {
    00, 03, 02, 01, 02, 03, 00, 01, 04, 07, 07, 04, 06, 07, 05, 04,
    01, 02, 03, 00, 02, 03, 00, 01, 05, 06, 06, 05, 06, 07, 05, 04,
    06, 05, 04, 07, 04, 05, 06, 07, 06, 05, 05, 06, 04, 05, 07, 06,
    07, 04, 05, 06, 04, 05, 06, 07, 07, 04, 04, 07, 04, 05, 07, 06,
    06, 05, 04, 07, 04, 05, 06, 07, 02, 01, 01, 02, 00, 01, 03, 02,
    03, 00, 01, 02, 00, 01, 02, 03, 07, 04, 04, 07, 04, 05, 07, 06,
    00, 03, 02, 01, 02, 03, 00, 01, 00, 03, 03, 00, 02, 03, 01, 00,
    05, 06, 07, 04, 06, 07, 04, 05, 05, 06, 06, 05, 06, 07, 05, 04,
    02, 01, 00, 03, 00, 01, 02, 03, 06, 05, 05, 06, 04, 05, 07, 06,
    03, 00, 01, 02, 00, 01, 02, 03, 07, 04, 04, 07, 04, 05, 07, 06,
    02, 01, 00, 03, 00, 01, 02, 03, 02, 01, 01, 02, 00, 01, 03, 02,
    03, 00, 01, 02, 00, 01, 02, 03, 03, 00, 00, 03, 00, 01, 03, 02,
    04, 07, 06, 05, 06, 07, 04, 05, 00, 03, 03, 00, 02, 03, 01, 00,
    01, 02, 03, 00, 02, 03, 00, 01, 05, 06, 06, 05, 06, 07, 05, 04,
    04, 07, 06, 05, 06, 07, 04, 05, 04, 07, 07, 04, 06, 07, 05, 04,
    01, 02, 03, 00, 02, 03, 00, 01, 01, 02, 02, 01, 02, 03, 01, 00
};

typedef struct { uint8_t l; uint8_t r; uint8_t b; uint16_t t; } State_t;

static void opt_successor(const uint8_t *k, State_t *s, uint8_t y)
{
    uint16_t Tt = s->t & 0xc533;
    Tt = Tt ^ (Tt >> 1);
    Tt = Tt ^ (Tt >> 4);
    Tt = Tt ^ (Tt >> 10);
    Tt = Tt ^ (Tt >> 8);

    s->t = (s->t >> 1);
    s->t |= (Tt ^ (s->r >> 7) ^ (s->r >> 3)) << 15;

    uint8_t opt_B = s->b;
    opt_B ^= s->b >> 6;
    opt_B ^= s->b >> 5;
    opt_B ^= s->b >> 4;

    s->b = s->b >> 1;
    s->b |= (opt_B ^ s->r) << 7;

    uint8_t opt_select = opt_select_LUT[s->r] & 0x04;
    opt_select |= (opt_select_LUT[s->r] ^ ((Tt ^ y) << 1)) & 0x02;
    opt_select |= (opt_select_LUT[s->r] ^ Tt) & 0x01;

    uint8_t r = s->r;
    s->r = (k[opt_select] ^ s->b) + s->l;
    s->l = s->r + r;
}

static void opt_suc(const uint8_t *k, State_t *s, const uint8_t *in, uint8_t length)
{
    for (int i = 0; i < length; i++) {
        uint8_t head = in[i];
        opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
        head >>= 1; opt_successor(k, s, head);
    }
}

static void opt_output(const uint8_t *k, State_t *s, uint8_t *buffer)
{
    for (uint8_t times = 0; times < 4; times++) {
        uint8_t bout = 0;
        bout |= (s->r & 0x4) >> 2; opt_successor(k, s, 0);
        bout |= (s->r & 0x4) >> 1; opt_successor(k, s, 0);
        bout |= (s->r & 0x4);      opt_successor(k, s, 0);
        bout |= (s->r & 0x4) << 1; opt_successor(k, s, 0);
        bout |= (s->r & 0x4) << 2; opt_successor(k, s, 0);
        bout |= (s->r & 0x4) << 3; opt_successor(k, s, 0);
        bout |= (s->r & 0x4) << 4; opt_successor(k, s, 0);
        bout |= (s->r & 0x4) << 5; opt_successor(k, s, 0);
        buffer[times] = bout;
    }
}

void iclass_reader_mac(const uint8_t cc_nr[12], const uint8_t div_key[8], uint8_t mac[4])
{
    State_t init = {
        (uint8_t)(((div_key[0] ^ 0x4c) + 0xEC) & 0xFF),   /* l */
        (uint8_t)(((div_key[0] ^ 0x4c) + 0x21) & 0xFF),   /* r */
        0x4c,                                             /* b */
        0xE012                                            /* t */
    };
    uint8_t dest[8] = {0};
    opt_suc(div_key, &init, cc_nr, 12);
    opt_output(div_key, &init, dest);
    memcpy(mac, dest, 4);
}
