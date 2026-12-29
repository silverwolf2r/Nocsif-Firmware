/*
 * NocSif — supported-cards framework. See nfc_cards.h.
 *
 * Pure detector chain: each returns true + fills *o on a match, false otherwise. First match wins,
 * so order k_detectors[] most-specific first (an exact decode outranks a generic directory). Keep
 * every detector free of hardware/RF/flash — the UI render path calls this.
 */
#include "nfc_cards.h"
#include <string.h>
#include <stdio.h>

static bool det_saflok(const nocsif_card_ctx_t *c, nocsif_card_id_t *o)
{
    if (!c->saflok) return false;
    snprintf(o->name,   sizeof o->name,   "Saflok hotel lock");
    snprintf(o->detail, sizeof o->detail, "dormakaba MIFARE Classic");
    return true;
}

static bool det_emv(const nocsif_card_ctx_t *c, nocsif_card_id_t *o)
{
    if (!c->emv) return false;
    snprintf(o->name, sizeof o->name, "EMV payment card");
    o->detail[0] = '\0';
    return true;
}

/* MIFARE Application Directory (NXP AN10787): the sector-0 trailer GPB (block 3, byte 9) flags it via
 * the DA bit (0x80); the low 2 bits give the version (1 = MAD1, 2 = MAD2). The well-known NDEF
 * application AID 0xE103 in any directory slot marks a MAD-mapped NFC data tag. Reads the captured
 * sector-0 image only (the public MAD read key A0A1A2A3A4A5 is a standard dictionary key, so a
 * dictionary read already has these blocks). The full per-sector AID list is rendered in ui.c. */
static bool det_mad(const nocsif_card_ctx_t *c, nocsif_card_id_t *o)
{
    if (c->mf_sectors_total == 0u) return false;        /* MAD is a MIFARE Classic structure only     */
    if (!c->dump || c->dn < 64u) return false;          /* need sector 0 (blocks 0..3) in the image   */
    uint8_t gpb = c->dump[57];                          /* sector-0 trailer GPB (block 3, byte 9)    */
    if ((gpb & 0x80u) == 0u) return false;              /* DA bit clear -> not MAD-formatted         */
    uint8_t adv = (uint8_t)(gpb & 0x03u);
    if (adv != 1u && adv != 2u) return false;

    bool ndef = false;                                  /* MAD1 slots: block 1 (s1-7) + block 2 (s8-15) */
    for (uint8_t s = 1u; s <= 15u && !ndef; s++) {
        size_t off = (s <= 7u) ? (size_t)(16 + 2 + (s - 1) * 2) : (size_t)(32 + (s - 8) * 2);
        if (off + 1u >= c->dn) break;
        uint16_t aid = (uint16_t)(c->dump[off] | (c->dump[off + 1] << 8));
        if (aid == 0xE103u) ndef = true;
    }
    snprintf(o->name,   sizeof o->name,   "%s", ndef ? "NFC data tag (MAD)" : "MAD access card");
    snprintf(o->detail, sizeof o->detail, "app directory v%u", adv);
    return true;
}

static bool (*const k_detectors[])(const nocsif_card_ctx_t *, nocsif_card_id_t *) = {
    det_saflok,     /* exact UID->key decode */
    det_emv,        /* payment selection data */
    det_mad,        /* generic application directory */
};

void nocsif_nfc_identify_system(const nocsif_card_ctx_t *ctx, nocsif_card_id_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!ctx) return;
    for (size_t i = 0; i < sizeof k_detectors / sizeof k_detectors[0]; i++) {
        if (k_detectors[i](ctx, out)) { out->known = true; return; }
    }
    /* no match: out stays zeroed (known = false) -> caller shows the plain technology line instead */
}
