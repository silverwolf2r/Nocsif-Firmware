/*
 * NocSif — supported-cards framework (nfc_cards.{c,h}).
 *
 * Names the SYSTEM behind a card (the hotel / access / transit / payment application) as a one-line
 * identity shown at the top of a completed read, above the per-system field decode. It is a small
 * chain of PURE detectors: each inspects the already-read block image plus the decode flags the
 * reader set — no hardware, no RF, no flash — so it is safe on the UI render path.
 *
 * The rich per-field decoders live elsewhere and are unchanged: Saflok in saflok.c (RF-assisted
 * UID->key derivation; reported here through ctx.saflok), the MIFARE Application Directory (MAD) and
 * EMV field renders in ui.c. This layer only produces the headline identity + the extension point.
 *
 * Adding a system: write a detector, append it to k_detectors[] in nfc_cards.c (most specific first).
 * A NEW .c file must also be added to firmware/src/CMakeLists.txt SRCS — a -fsyntax-only check will
 * NOT catch a missing SRCS entry, the translation unit simply never links.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool known;          /* a detector recognised the card                                  */
    char name[28];       /* system identity, e.g. "Saflok hotel lock"                       */
    char detail[32];     /* optional qualifier, e.g. "app directory v1"; "" when none       */
} nocsif_card_id_t;

/* Inputs a detector may use, kept free of nfc.h so this stays a leaf module. `dump`/`dn` are the
 * MIFARE Classic block image (block N at dump[N*16]) or NULL; the flags carry what the reader has
 * already decoded for families that need RF / selection logic (Saflok, EMV). */
typedef struct {
    const uint8_t *dump;
    size_t         dn;
    bool           saflok;              /* saflok.c decode succeeded                           */
    bool           emv;                 /* EMV / payment selection data present                */
    uint16_t       mf_sectors_total;    /* 0 = not a MIFARE Classic                            */
} nocsif_card_ctx_t;

/* Walk the detector chain; fill *out with the first match (out->known = true) or leave it empty
 * (out->known = false, name/detail = ""). `out` must be non-NULL; `ctx` may be NULL (-> no match). */
void nocsif_nfc_identify_system(const nocsif_card_ctx_t *ctx, nocsif_card_id_t *out);

#ifdef __cplusplus
}
#endif
