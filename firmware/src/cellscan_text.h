/*
 * How a cell reads on the screen, for LTE Mode's tools (apps/lte.c) and its door (apps/ltescan.c). CELLSCAN_DOT is defined
 * by the includer (its font's middle dot).
 *
 * Plain words first ("tower", "strong", a network's name, its country); the technical lines come after them, under
 * "nerd details". A "tower" here is one cell: a mast usually has three or more.
 */
#pragma once

#include <stdio.h>

#include "cellscan_box.h"

/* Names for the commonest networks; the numbers are always in the nerd details too. By country, then number. */
static const struct { uint16_t mcc, mnc; const char *name; } cellscan_ops[] = {
    { 202, 1, "Cosmote" }, { 202, 5, "Vodafone GR" }, { 202, 10, "Nova GR" },
    { 204, 4, "Vodafone NL" }, { 204, 8, "KPN" }, { 204, 16, "Odido" },
    { 206, 1, "Proximus" }, { 206, 10, "Orange BE" }, { 206, 20, "BASE" },
    { 208, 1, "Orange FR" }, { 208, 10, "SFR" }, { 208, 15, "Free" }, { 208, 20, "Bouygues" },
    { 214, 1, "Vodafone ES" }, { 214, 3, "Orange ES" }, { 214, 4, "Yoigo" }, { 214, 7, "Movistar ES" },
    { 216, 1, "Yettel HU" }, { 216, 30, "Telekom HU" }, { 216, 70, "Vodafone HU" },
    { 222, 1, "TIM" }, { 222, 10, "Vodafone IT" }, { 222, 50, "Iliad IT" }, { 222, 88, "WindTre" },
    { 226, 1, "Vodafone RO" }, { 226, 3, "Telekom RO" }, { 226, 5, "Digi RO" }, { 226, 10, "Orange RO" },
    { 228, 1, "Swisscom" }, { 228, 2, "Sunrise" }, { 228, 3, "Salt" },
    { 230, 1, "T-Mobile CZ" }, { 230, 2, "O2 CZ" }, { 230, 3, "Vodafone CZ" },
    { 232, 1, "A1" }, { 232, 3, "Magenta AT" }, { 232, 5, "Drei" }, { 232, 10, "Drei" },
    { 234, 10, "O2 UK" }, { 234, 15, "Vodafone UK" }, { 234, 20, "Three UK" }, { 234, 30, "EE" },
    { 238, 1, "TDC" }, { 238, 2, "Telenor DK" }, { 238, 6, "3 DK" }, { 238, 20, "Telia DK" },
    { 240, 1, "Telia SE" }, { 240, 2, "Tre" }, { 240, 7, "Tele2 SE" }, { 240, 8, "Telenor SE" },
    { 242, 1, "Telenor NO" }, { 242, 2, "Telia NO" }, { 242, 14, "ice" },
    { 244, 5, "Elisa" }, { 244, 12, "DNA" }, { 244, 91, "Telia FI" },
    { 255, 1, "Vodafone UA" }, { 255, 3, "Kyivstar" }, { 255, 6, "lifecell" },
    { 260, 1, "Plus" }, { 260, 2, "T-Mobile PL" }, { 260, 3, "Orange PL" }, { 260, 6, "Play" },
    { 262, 1, "Telekom DE" }, { 262, 2, "Vodafone DE" }, { 262, 3, "O2 DE" },
    { 268, 1, "Vodafone PT" }, { 268, 3, "NOS" }, { 268, 6, "MEO" },
    { 272, 1, "Vodafone IE" }, { 272, 3, "eir" }, { 272, 5, "Three IE" },
    { 286, 1, "Turkcell" }, { 286, 2, "Vodafone TR" }, { 286, 3, "Turk Telekom" },
    { 302, 220, "Telus" }, { 302, 490, "Freedom" }, { 302, 500, "Videotron" }, { 302, 610, "Bell" }, { 302, 720, "Rogers" }, { 302, 780, "SaskTel" },
    { 310, 120, "T-Mobile US" }, { 310, 260, "T-Mobile US" }, { 310, 280, "AT&T" }, { 310, 410, "AT&T" }, { 311, 480, "Verizon" },
    { 311, 490, "T-Mobile US" }, { 311, 580, "UScellular" }, { 313, 100, "FirstNet" }, { 313, 340, "Boost / Dish" }, { 315, 10, "private (CBRS)" },
    { 334, 20, "Telcel" }, { 334, 50, "AT&T MX" },
    { 420, 1, "stc" }, { 420, 3, "Mobily" }, { 420, 4, "Zain SA" }, { 424, 2, "e& UAE" }, { 424, 3, "du" },
    { 425, 1, "Partner" }, { 425, 2, "Cellcom" }, { 425, 3, "Pelephone" },
    { 440, 10, "Docomo" }, { 440, 11, "Rakuten" }, { 440, 20, "SoftBank" }, { 440, 50, "au" }, { 440, 51, "au" },
    { 450, 5, "SK Telecom" }, { 450, 6, "LG U+" }, { 450, 8, "KT" },
    { 460, 0, "China Mobile" }, { 460, 1, "China Unicom" }, { 460, 11, "China Telecom" }, { 460, 15, "China Broadnet" },
    { 466, 1, "Far EasTone" }, { 466, 92, "Chunghwa" }, { 466, 97, "Taiwan Mobile" },
    { 502, 12, "Maxis" }, { 502, 16, "CelcomDigi" }, { 502, 18, "U Mobile" }, { 502, 19, "CelcomDigi" },
    { 505, 1, "Telstra" }, { 505, 2, "Optus" }, { 505, 3, "Vodafone AU" },
    { 510, 1, "Indosat" }, { 510, 10, "Telkomsel" }, { 510, 11, "XL" }, { 515, 2, "Globe" }, { 515, 3, "Smart" }, { 515, 66, "DITO" },
    { 520, 3, "AIS" }, { 520, 4, "True" }, { 520, 5, "dtac" },
    { 525, 1, "Singtel" }, { 525, 3, "M1" }, { 525, 5, "StarHub" }, { 525, 10, "SIMBA" },
    { 530, 1, "One NZ" }, { 530, 5, "Spark NZ" }, { 530, 24, "2degrees" },
    { 655, 1, "Vodacom" }, { 655, 2, "Telkom ZA" }, { 655, 7, "Cell C" }, { 655, 10, "MTN" },
    { 722, 310, "Claro AR" }, { 724, 5, "Claro BR" }, { 724, 6, "Vivo" }, { 724, 10, "Vivo" }, { 724, 11, "Vivo" },
    { 730, 1, "Entel" }, { 730, 2, "Movistar CL" }, { 730, 3, "Claro CL" }, { 730, 9, "WOM" },
    { 732, 101, "Claro CO" }, { 732, 103, "Tigo CO" }, { 732, 123, "Movistar CO" },
};

/* Countries by the first three digits (ITU E.212). */
static const struct { uint16_t mcc; const char *name; } cellscan_countries[] = {
    { 202, "Greece" }, { 204, "Netherlands" }, { 206, "Belgium" }, { 208, "France" }, { 214, "Spain" }, { 216, "Hungary" },
    { 218, "Bosnia" }, { 219, "Croatia" }, { 220, "Serbia" }, { 221, "Kosovo" }, { 222, "Italy" }, { 226, "Romania" }, { 228, "Switzerland" },
    { 230, "Czechia" }, { 231, "Slovakia" }, { 232, "Austria" }, { 234, "UK" }, { 235, "UK" }, { 238, "Denmark" }, { 240, "Sweden" },
    { 242, "Norway" }, { 244, "Finland" }, { 246, "Lithuania" }, { 247, "Latvia" }, { 248, "Estonia" }, { 250, "Russia" }, { 255, "Ukraine" },
    { 257, "Belarus" }, { 259, "Moldova" }, { 260, "Poland" }, { 262, "Germany" }, { 268, "Portugal" }, { 270, "Luxembourg" }, { 272, "Ireland" },
    { 274, "Iceland" }, { 276, "Albania" }, { 278, "Malta" }, { 280, "Cyprus" }, { 282, "Georgia" }, { 283, "Armenia" }, { 284, "Bulgaria" },
    { 286, "Turkey" }, { 293, "Slovenia" }, { 294, "North Macedonia" }, { 297, "Montenegro" }, { 302, "Canada" }, { 310, "USA" }, { 311, "USA" },
    { 312, "USA" }, { 313, "USA" }, { 314, "USA" }, { 315, "USA" }, { 316, "USA" }, { 330, "Puerto Rico" }, { 334, "Mexico" }, { 338, "Jamaica" },
    { 364, "Bahamas" }, { 368, "Cuba" }, { 370, "Dominican Republic" }, { 374, "Trinidad" }, { 400, "Azerbaijan" }, { 401, "Kazakhstan" },
    { 404, "India" }, { 405, "India" }, { 410, "Pakistan" }, { 413, "Sri Lanka" }, { 415, "Lebanon" }, { 416, "Jordan" }, { 418, "Iraq" },
    { 419, "Kuwait" }, { 420, "Saudi Arabia" }, { 422, "Oman" }, { 424, "UAE" }, { 425, "Israel" }, { 426, "Bahrain" }, { 427, "Qatar" },
    { 429, "Nepal" }, { 432, "Iran" }, { 434, "Uzbekistan" }, { 440, "Japan" }, { 441, "Japan" }, { 450, "South Korea" }, { 452, "Vietnam" },
    { 454, "Hong Kong" }, { 455, "Macau" }, { 456, "Cambodia" }, { 460, "China" }, { 466, "Taiwan" }, { 470, "Bangladesh" }, { 502, "Malaysia" },
    { 505, "Australia" }, { 510, "Indonesia" }, { 515, "Philippines" }, { 520, "Thailand" }, { 525, "Singapore" }, { 530, "New Zealand" },
    { 602, "Egypt" }, { 603, "Algeria" }, { 604, "Morocco" }, { 605, "Tunisia" }, { 608, "Senegal" }, { 620, "Ghana" }, { 621, "Nigeria" },
    { 639, "Kenya" }, { 640, "Tanzania" }, { 641, "Uganda" }, { 655, "South Africa" }, { 704, "Guatemala" }, { 712, "Costa Rica" }, { 714, "Panama" },
    { 716, "Peru" }, { 722, "Argentina" }, { 724, "Brazil" }, { 730, "Chile" }, { 732, "Colombia" }, { 734, "Venezuela" }, { 736, "Bolivia" },
    { 740, "Ecuador" }, { 748, "Uruguay" }, { 1, "test network" }, { 999, "private network" },
};

static inline const char *cellscan_op_name(unsigned mcc, unsigned mnc)
{
    for (size_t i = 0; i < sizeof cellscan_ops / sizeof cellscan_ops[0]; i++)
        if (cellscan_ops[i].mcc == mcc && cellscan_ops[i].mnc == mnc) return cellscan_ops[i].name;
    return NULL;
}
static inline const char *cellscan_country(unsigned mcc)
{
    for (size_t i = 0; i < sizeof cellscan_countries / sizeof cellscan_countries[0]; i++)
        if (cellscan_countries[i].mcc == mcc) return cellscan_countries[i].name;
    return NULL;
}
static inline void cellscan_plmn(unsigned mcc, unsigned mnc, bool three, char *out, size_t n)
{
    snprintf(out, n, three ? "%03u-%03u" : "%03u-%02u", mcc % 1000u, mnc % 1000u);
}
/* A network: its name, or its country and number. */
static inline void cellscan_network(unsigned mcc, unsigned mnc, bool three, char *out, size_t n)
{
    const char *op = cellscan_op_name(mcc, mnc), *land = cellscan_country(mcc);
    char m[16];
    cellscan_plmn(mcc, mnc, three, m, sizeof m);
    if (op) snprintf(out, n, "%s", op);
    else    snprintf(out, n, "%s%s%s", land ? land : "", land ? " " : "", m);
}

/* 0..4 signal bars (3, 7, 12, 18 dB over the noise), and the word for them. */
static inline int cellscan_bars(int snr_x10)
{
    return snr_x10 >= 180 ? 4 : snr_x10 >= 120 ? 3 : snr_x10 >= 70 ? 2 : snr_x10 >= 30 ? 1 : 0;
}
static inline const char *cellscan_strength(int snr_x10)
{
    static const char *const word[5] = { "very weak", "weak", "OK", "strong", "very strong" };
    return word[cellscan_bars(snr_x10)];
}

/* "2G" .. "5G" */
static inline const char *cellscan_gen(unsigned flags)
{
    return flags & CELLSCAN_F_GSM ? "2G" : flags & CELLSCAN_F_UMTS ? "3G" : flags & CELLSCAN_F_NR ? "5G" : "4G";
}

/* The i-th reason why a cell counts as a change, the most telling first; NULL after the last. */
static inline const char *cellscan_reason(unsigned why, int i)
{
    static const char *const t[] = {
        "another tower in its place", "known tower, other frequency", "test network number", "network of another country",
        "there was no 2G here before", "there was no 3G here before", "a network that was not here", "unusual area code",
        "unusually loud", "new tower", "not heard any more",
    };
    for (unsigned k = 0; k < sizeof t / sizeof t[0]; k++)
        if (why >> k & 1u && i-- == 0) return t[k];
    return NULL;
}

/* Why a cell's network name is missing: what it doesn't send, what the scanner cannot read, or just a weak signal. */
static inline const char *cellscan_no_sib1(const cellscan_cell_t *c)
{
    if (c->flags & CELLSCAN_F_UMTS && c->khz < 1000000)                   return "can't read 3G down here";      /* the LoRa chip sees only its code */
    if (!(c->flags & CELLSCAN_F_MIB) || c->flags & (CELLSCAN_F_GSM | CELLSCAN_F_UMTS)) return "too weak to read";
    if (c->flags & CELLSCAN_F_ADDON)                                     return "5G add-on: sends no name";
    if (c->flags & CELLSCAN_F_NR)                                        return "couldn't read it";
    if (c->nprb == 50 && (c->flags & CELLSCAN_F_TDD))                    return "can't read this type";     /* 10 MHz TDD */
    if (c->nprb != 50 && c->nprb != 75 && c->nprb != 100)                return "can't read narrow ones";
    if (c->ports == 1)                                                   return "can't read this type";     /* 1 antenna */
    return "too weak to read";
}

/* 45.005: the 2G bands, by what their towers send on, and the channel's number (ARFCN). */
static inline const char *cellscan_gsm_band(int32_t khz) { return khz < 900000 ? "850" : khz < 1000000 ? "900" : khz < 1900000 ? "1800" : "1900"; }
static inline long cellscan_gsm_channel(int32_t khz)
{
    return khz < 900000 ? 128 + (long)(khz - 869200) / 200 : khz < 935000 ? 975 + (long)(khz - 925200) / 200 : khz < 1000000 ? (long)(khz - 935000) / 200
         : khz < 1900000 ? 512 + (long)(khz - 1805200) / 200 : 512 + (long)(khz - 1930200) / 200;
}

/* A cell's row in the list: name / "4G · strong · band 4", in a list of changes "4G · new tower". */
static inline void cellscan_name(const cellscan_cell_t *c, char *out, size_t n)
{
    if (c->flags & CELLSCAN_F_SIB1) cellscan_network(c->mcc, c->mnc, c->mnc_digits == 3, out, n);
    else                            snprintf(out, n, c->flags & CELLSCAN_F_ADDON ? "5G add-on" : "unknown network");
}
static inline void cellscan_meta(const cellscan_cell_t *c, char *out, size_t n)
{
    const char *g = cellscan_gen(c->flags), *how = cellscan_strength(c->snr_x10), *why = cellscan_reason(c->why, 0);
    if (why)                            snprintf(out, n, "%s " CELLSCAN_DOT " %s", g, why);
    else if (c->flags & CELLSCAN_F_GSM) snprintf(out, n, "%s " CELLSCAN_DOT " %s " CELLSCAN_DOT " %s MHz", g, how, cellscan_gsm_band(c->khz));
    else                                snprintf(out, n, "%s " CELLSCAN_DOT " %s " CELLSCAN_DOT " band %u", g, how, (unsigned)c->band);
}

/* "3 towers", "3 towers (1 is 5G)", "9 towers: 2G 1, 4G 8" ("9 so far": stopped early) */
static inline void cellscan_summary(const cellscan_box_t *b, char *out, size_t n)
{
    const unsigned k = (unsigned)b->ncells & 63u;
    unsigned nr = 0, gsm = 0, umts = 0;
    char five[48] = "";
    if (b->kind == CELLSCAN_KIND_NONE) { snprintf(out, n, "not searched yet"); return; }
    for (unsigned i = 0; i < k && i < CELLSCAN_CELLS; i++) {
        const unsigned f = b->cells[i].flags;
        nr += (f & CELLSCAN_F_NR) != 0, gsm += (f & CELLSCAN_F_GSM) != 0, umts += (f & CELLSCAN_F_UMTS) != 0;
    }
    if (gsm || umts) {
        const unsigned count[4] = { gsm, umts, k - nr - gsm - umts, nr };
        size_t at = 0;
        for (unsigned g = 0; g < 4; g++)
            if (count[g]) at += (size_t)snprintf(five + at, sizeof five - at, "%s %uG %u", at ? "," : ":", (g + 2) & 7u, count[g] & 63u);
    } else if (nr == k && k)  snprintf(five, sizeof five, " (5G)");
    else if (nr)       snprintf(five, sizeof five, " (%u %s 5G)", nr & 63u, nr == 1 ? "is" : "are");
    if (!k) snprintf(out, n, b->stopped ? "none found, stopped early" : "no towers found");
    else if (gsm || umts) snprintf(out, n, "%u %s%.30s", k, b->stopped ? "so far" : k == 1 ? "tower" : "towers", five);
    else    snprintf(out, n, "%u tower%s%.12s%s", k, k == 1 ? "" : "s", five, b->stopped ? ", stopped early" : "");
}

/* The detail screen's i-th line (key, value), false after the last. nerd: the technical lines, else the plain ones. */
static inline bool cellscan_detail(const cellscan_cell_t *c, bool nerd, int i, const char **key, char *v, size_t n)
{
    enum { PLAIN = 8, LINES = 24 };
    const bool gsm = c->flags & CELLSCAN_F_GSM, umts = c->flags & CELLSCAN_F_UMTS, old = gsm || umts;
    const bool nr = c->flags & CELLSCAN_F_NR, sib = c->flags & CELLSCAN_F_SIB1, mib = c->flags & CELLSCAN_F_MIB;
    const unsigned long long id = nr ? (unsigned long long)c->cell_id_hi << 32 | c->cell_id : c->cell_id;
    for (int line = nerd ? PLAIN : 0; line < (nerd ? LINES : PLAIN); line++) {
        *key = NULL;
        switch (line) {
        case 0:
            *key = "Network";
            if (sib) cellscan_network(c->mcc, c->mnc, c->mnc_digits == 3, v, n);
            else     snprintf(v, n, "%s", cellscan_no_sib1(c));
            break;
        case 1: case 2: case 3: case 4:         /* a mast that several operators share */
            if (sib && line <= c->nmore) {
                *key = "Also used by";
                cellscan_network(c->more[line - 1].mcc, c->more[line - 1].mnc & 0x7FFFu, c->more[line - 1].mnc >> 15, v, n);
            }
            break;
        case 5: if (sib && cellscan_country(c->mcc)) { *key = "Country"; snprintf(v, n, "%s", cellscan_country(c->mcc)); } break;
        case 6: *key = "Type"; snprintf(v, n, "%s", gsm ? "2G, old and less safe" : umts ? "3G" : !nr ? "4G" : c->flags & CELLSCAN_F_ADDON ? "5G, needs a 4G tower" : "5G"); break;
        case 7: *key = "Signal"; snprintf(v, n, "%s", cellscan_strength(c->snr_x10)); break;

        case 8: if (sib) { *key = "Network code"; cellscan_plmn(c->mcc, c->mnc, c->mnc_digits == 3, v, n); } break;
        case 9: *key = "Frequency"; snprintf(v, n, nr ? "%ld.%02ld MHz" : "%ld.%ld MHz", (long)(c->khz / 1000), (long)(c->khz % 1000 / (nr ? 10 : 100))); break;
        case 10:
            *key = "Band";
            if (gsm) snprintf(v, n, "GSM %s, channel %ld", cellscan_gsm_band(c->khz), cellscan_gsm_channel(c->khz));
            else     snprintf(v, n, "%s%u%s", nr ? "n" : "B", (unsigned)c->band, c->flags & CELLSCAN_F_TDD ? " TDD" : "");
            break;
        case 11: if (sib) { *key = "Cell ID"; snprintf(v, n, "%llu", id); } break;
        case 12:
            if (sib && umts)            { *key = "Controller / cell"; snprintf(v, n, "%lu / %lu", (unsigned long)(c->cell_id >> 16), (unsigned long)(c->cell_id & 0xFFFF)); }
            else if (sib && !nr && !old) { *key = "Tower / sector"; snprintf(v, n, "%lu / %lu", (unsigned long)(c->cell_id >> 8), (unsigned long)(c->cell_id & 0xFF)); }
            break;
        case 13: if (sib) { *key = old ? "Location area" : "Tracking area"; snprintf(v, n, "%lu", (unsigned long)c->tac); } break;
        case 14:
            *key = gsm ? "Colour code" : umts ? "Scrambling code" : "PCI";
            if (gsm) snprintf(v, n, "%u-%u (BSIC)", (unsigned)c->pci >> 3 & 7u, (unsigned)c->pci & 7u);
            else     snprintf(v, n, "%u", (unsigned)c->pci);
            break;
        case 15:
            if (nr && c->nprb) { *key = "Subcarriers"; snprintf(v, n, "%u kHz", (unsigned)c->nprb); }
            else if (c->nprb) {
                const int w = c->nprb == 6 ? 14 : c->nprb == 15 ? 30 : c->nprb * 2;    /* 1.4, 3, 5, 10, 15, 20 MHz */
                *key = "Width"; snprintf(v, n, "%d.%d MHz", w / 10, w % 10);
            }
            break;
        case 16: if (mib && !old) { *key = nr ? "Beam" : "Antennas"; snprintf(v, n, "%u", (unsigned)c->ports); } break;
        case 17: if (sib && c->tdd_config >= 0) { *key = "TDD pattern"; snprintf(v, n, "%d / %d", c->tdd_config, c->tdd_ssp); } break;
        case 18: *key = "SNR"; snprintf(v, n, "%s%d.%d dB", c->snr_x10 < 0 ? "-" : "", (c->snr_x10 < 0 ? -c->snr_x10 : c->snr_x10) / 10, (c->snr_x10 < 0 ? -c->snr_x10 : c->snr_x10) % 10); break;
        case 19: *key = "Level"; snprintf(v, n, c->khz < 1000000 ? "%d dBm" : "%d dB relative", c->signal_x10 / 10); break;
        case 20: if (c->flags & CELLSCAN_F_BARRED) { *key = "Closed to phones"; snprintf(v, n, "yes (barred)"); } break;
        case 21: if (!mib && !old) { *key = "MIB"; snprintf(v, n, "too weak to read"); } break;
        }
        if (*key && i-- == 0) return true;
    }
    return false;
}
