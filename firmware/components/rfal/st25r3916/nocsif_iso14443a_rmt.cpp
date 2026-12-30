/*
 * NocSif — ISO14443-3A listener load-modulation waveform on the ESP32-S3 RMT peripheral.
 * See nocsif_iso14443a_rmt.h. Faithful port of Flipper's digital_signal + iso14443_3a_signal:
 * the identical per-bit (level,duration) edge list, generated on RMT instead of STM32 timer+DMA.
 */
#include "nocsif_iso14443a_rmt.h"

#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "esp_rom_gpio.h"
#include "esp_timer.h"
#include "esp_attr.h"   /* IRAM_ATTR: keep the {at} transport (build + RMTMEM load + fire) off flash XIP */
#include "esp_cpu.h"    /* esp_cpu_get_cycle_count — bench `attime` transport profiler */
#include "soc/gpio_struct.h"
#include "soc/gpio_sig_map.h"
#include "soc/rmt_struct.h"   /* `RMT` peripheral regs for the bare-metal deterministic fire */
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "hal/gpio_ll.h"   /* release/restore the shared SCK pad around the transparent-mode waveform */
#include "hal/rmt_ll.h"    /* bare-metal one-shot: load channel memory, conf_update + tx_start, poll done */

#include <string.h>

/* RMT channel memory (esp32s3.peripherals.ld: PROVIDE(RMTMEM = 0x60016800)). 8 channels, 48 words
 * each, contiguous — so a linear uint32 index from a channel's base spans its multi-block run. We
 * load the pre-built symbol words straight here, then fire with two register writes (no IDF driver
 * encode/queue dispatch between the FDT gate and the on-air SOF). Declared as the linker array to
 * stay independent of the soc memory struct's name across IDF versions. */
extern "C" { extern volatile uint32_t RMTMEM[]; }
#define NOCSIF_RMT_WORDS_PER_CH 48u   /* SOC_RMT_MEM_WORDS_PER_CHANNEL on the ESP32-S3 */

#define TAG "nfc_rmt"

/* RMT tick = 12.5 ns (80 MHz, divider 1). The GPSPI source is 80 MHz; this is the peripheral's
 * own dedicated SRAM, so the symbol buffer costs ZERO of the scarce contiguous int-DMA pool. */
#define NOCSIF_RMT_RESOLUTION_HZ 80000000u
#define NOCSIF_RMT_T_TIM_10PS    1250u /* 100e9 / resolution_hz : one RMT tick, in 10 ps units */

/* Flipper iso14443_3a_signal.c edge periods, in 10 ps units (1 tick = 10 ps). */
#define T_SIG_X8    58992u  /* 8 carrier periods  = one fc/16 subcarrier half-period (~589.92 ns) */
#define T_SIG_X8_X8 471936u /* 8 * T_SIG_X8  : bit '0' leading quiet-low half-cell */
#define T_SIG_X8_X9 530928u /* 9 * T_SIG_X8  : bit '1' trailing quiet-low tail */

/* One ISO14443A bit = 128/fc = 16 subcarrier half-periods. The {at} reply (4 bytes) frames to
 * SOF + 4*(8+1) = 37 bits; the merged edge list stays well under 4 RMT memory blocks. 192 = the
 * four 48-symbol blocks of one S3 RMT group, enough to hold the whole frame with no ISR refill. */
#define NOCSIF_RMT_MAX_SYMBOLS 192

/* The channel SRAM caps at 192 words (4 S3 blocks), so only a frame that fits there can take the
 * jitter-free bare-metal fire. The encrypted READ reply (18 bytes = 16 data + 2 CRC) frames to
 * SOF + 18*(8+1) = 163 bits; worst case every bit is a '0' cell (5 symbols) => ~819 symbols. That
 * overflows the channel, so a frame this long streams through rmt_transmit instead (the driver
 * refills the channel from s_sym via its threshold ISR). s_sym is the build buffer and is sized for
 * the largest frame; it is independent of the channel memory. 900 = 819 + headroom. */
#define NOCSIF_RMT_MAX_FRAME_SYMBOLS 900

/* Harmless low tail (~T_SIG_X8 in RMT ticks) used to even out an odd half count before packing. */
#define NOCSIF_RMT_PAD_TICKS 47u

static rmt_channel_handle_t s_chan = NULL;
static rmt_encoder_handle_t s_encoder = NULL;
static int s_mosi = -1;
static int s_sck = -1;             /* shared SPI3 clock pad; released to high-Z during each waveform */
static uint32_t s_spi_out_sig = 0; /* GPIO-matrix output signal that drives MOSI from SPI3 */
static uint32_t s_rmt_out_sig = 0; /* ... from the RMT channel */
static uint32_t s_sck_out_sig = 0; /* GPIO-matrix output signal that drives SCK from SPI3 */
static bool s_ready = false;

/* ---- bare-metal one-shot fire state (Flipper-faithful determinism) ---------------------------
 * The IDF rmt_transmit() encodes + queues + starts in one call, adding ~10-15 us of dispatch with
 * run-to-run JITTER right where it hurts: between the FDT gate and the on-air SOF. Flipper instead
 * pre-fills its TX engine and lets a timer fire deterministically on the grid. We mirror that: load
 * the pre-built symbols into the channel's own SRAM in prepare() (before the gate), then fire() is
 * just conf_update + tx_start. Needs the whole frame resident (the full 4-block / 192-word channel)
 * and a derivable TX channel index; otherwise we fall back to the proven rmt_transmit() path. */
static int      s_rmt_ch = -1;         /* derived TX channel 0..3 (= s_rmt_out_sig - RMT_SIG_OUT0_IDX) */
static uint32_t s_mem_symbols = 0;     /* channel memory actually allocated (192 => bare-metal capable) */
static bool     s_bm_available = false;/* channel valid AND whole frame fits in channel memory */
static bool     s_bm_enabled = true;   /* runtime A/B toggle (bench `atfire`); effective = avail && en */
static size_t   s_pending_nsym = 0;    /* symbols armed by prepare() for the next fire() */
static bool     s_armed = false;       /* prepare() succeeded; fire()/finish() may run */
static bool     s_fire_bm = false;     /* this armed frame fires bare-metal one-shot (whole frame resident) */
static bool     s_fire_stream = false; /* this armed frame fires bare-metal STREAMING (too big for one-shot) */
static uint32_t s_saved_ena = 0;       /* channel TX int_ena bits saved across a bare-metal fire */

/* ---- long-frame (READ reply) transmit path + fire diagnostics -------------------------------------
 * A frame too big for the one-shot (the ~650-815-symbol encrypted READ reply) must stream. Two ways:
 *   (a) s_stream_prefer_transmit = true (DEFAULT): the IDF ISR-driven rmt_transmit(). Its threshold ISR
 *       refills each drained half at INTERRUPT priority, so a task preemption on the loaded daily
 *       firmware cannot let the transmitter re-read a stale half mid-frame (the integrity failure the
 *       hand-rolled busy-poll suffers under load). Costs ~90 us of dispatch latency on fire — harmless
 *       for byte-integrity, and the readers tolerate the slower reply (they accept the real fob's ~352 us).
 *   (b) false: the hand-rolled bare-metal busy-poll streaming below (jitter-free fire, but preemption-
 *       fragile refill). Kept for a bench/door A/B against (a).
 * The {at} one-shot bare-metal path is unaffected by this toggle. */
static bool     s_stream_prefer_transmit = true;
static int      s_last_fire_path = 0;   /* diag: 0 none / 1 one-shot bare-metal / 2 bare-metal stream / 3 rmt_transmit */
static uint32_t s_last_nsym = 0;        /* diag: symbol count of the last armed frame */

/* ---- bare-metal streaming state (long frames: the READ reply overflows the 192-word channel) -------
 * A frame bigger than channel memory can't be resident for the one-shot fire, and rmt_transmit() adds
 * back the ~90 us dispatch the one-shot exists to avoid. So fire it the same deterministic way, but
 * ping-pong: load the first 192 symbols, fire (2 regs, on-grid), then refill each 96-word half from
 * s_sym as the transmitter drains it (polled on TX_THRES — ~210 us of airtime per half vs ~us to
 * refill). A zero-duration EOF marker appended at s_sym[nsym] stops the transmitter. */
#define NOCSIF_RMT_STREAM_HALF 96u     /* refill granularity = half the 192-word channel */
static size_t   s_stream_total  = 0;   /* real symbols + 1 EOF marker still to clock out */
static size_t   s_stream_cursor = 0;   /* next s_sym index to copy into the channel */
static uint32_t s_stream_half   = 0;   /* which 96-word half the next TX_THRES refills */

static inline bool bm_effective(void) { return s_bm_available && s_bm_enabled; }

/* ---- edge-list builder (Flipper-style pre-render + concatenate) ------------------------------
 * Flipper renders the two bit-cell waveforms (Zero, One) ONCE at listener start
 * (iso14443_3a_signal_bank_fill), each from a fresh sub-tick remainder, then per-tx only
 * concatenates them (digital_sequence_add_signal) — no per-bit edge math on the FDT-critical path.
 * We do the same: render the '1' and '0' cell templates (the SOF is a '1' cell) at arm into
 * half-arrays via ds_ticks, then PRE-PACK each into RMT symbol words at arm so per-{at} is a block-copy
 * of the right cell run per bit — no half-buffer, no pack pass. ZERO ds_ticks (64-bit divides) per {at} — that per-edge divide-mill, run on
 * every reply AFTER the FDT stamp, was the ~30 us that pushed the {at} SOF past the 86.4 us grid.
 * Each template is self-contained (fresh remainder, no cross-bit carry), exactly as Flipper renders
 * each from 0 — more faithful AND far faster than the old whole-frame build that carried the
 * remainder across the entire frame and divided per edge. Adjacent lows at a cell boundary become two
 * half-slots instead of one merged low: identical on the wire (the line stays low across both), and
 * Flipper likewise never merges across templates. */
static rmt_symbol_word_t *s_sym;  /* [NOCSIF_RMT_MAX_FRAME_SYMBOLS + 2]: +slot for the appended EOF marker. Internal RAM, from the first emulation on:
                                   * 3.6 KB that every boot would pay for as static data. */

/* Working half-buffer: one bit cell while its template is rendered (8 or 9 halves). */
#define NOCSIF_RMT_CELL_HALVES 16u
static uint16_t s_half_dur[NOCSIF_RMT_CELL_HALVES];
static uint8_t  s_half_lvl[NOCSIF_RMT_CELL_HALVES];
static size_t   s_nhalf;
static bool     s_overflow;

/* Pre-rendered cell templates (rendered once at arm). '1' cell = 8 halves; '0' cell = 9 halves, then
 * even-aligned to 10 (its leading low split in two — wire-identical) so BOTH pack to a whole number of
 * RMT symbols and a frame is a per-bit block-copy with no cross-cell phase. [10] holds the aligned '0'. */
static uint16_t s_tpl1_dur[10]; static uint8_t s_tpl1_lvl[10]; static size_t s_tpl1_n;
static uint16_t s_tpl0_dur[10]; static uint8_t s_tpl0_lvl[10]; static size_t s_tpl0_n;
static bool     s_tpl_ready;

/* The two cell templates PRE-PACKED into RMT symbol words (Flipper streams pre-rendered cells). Per
 * {at}, build_frame copies the right run per bit — no half-buffer, no pack pass. '1' = 4 symbols,
 * '0' = 5 symbols; [8] is headroom. */
static rmt_symbol_word_t s_cell1[8]; static size_t s_cell1_n;
static rmt_symbol_word_t s_cell0[8]; static size_t s_cell0_n;

/* Remainder-carry + pending-merge state — used ONLY while rendering the two templates at arm. */
static int32_t  s_rem;
static bool     s_pend_valid;
static bool     s_pend_level;
static uint32_t s_pend_dur10ps;

/* Quantise one 10 ps duration to RMT ticks, carrying the sub-tick remainder (port of Flipper's
 * digital_signal_add_period rounding). Called only at template-render time, never per {at}. */
static uint32_t ds_ticks(uint32_t dur10ps)
{
    int64_t duration = (int64_t)dur10ps + (int64_t)s_rem;
    int64_t reload = duration / (int64_t)NOCSIF_RMT_T_TIM_10PS;
    int64_t remainder = duration - reload * (int64_t)NOCSIF_RMT_T_TIM_10PS;
    if(remainder >= (int64_t)(NOCSIF_RMT_T_TIM_10PS / 2u)) {
        reload += 1;
        remainder -= (int64_t)NOCSIF_RMT_T_TIM_10PS;
    }
    s_rem = (int32_t)remainder;
    if(reload < 1) { reload = 1; }
    if(reload > 32767) { reload = 32767; } /* 15-bit field; never reached for our periods */
    return (uint32_t)reload;
}

/* Append one rendered half (ticks, level) to the working half-buffer. */
static void put_half(uint32_t ticks, bool level)
{
    if(s_nhalf >= (size_t)NOCSIF_RMT_CELL_HALVES) { s_overflow = true; return; }
    s_half_dur[s_nhalf] = (uint16_t)ticks;
    s_half_lvl[s_nhalf] = level ? 1u : 0u;
    s_nhalf++;
}

static void flush_pending(void)
{
    if(!s_pend_valid) { return; }
    put_half(ds_ticks(s_pend_dur10ps), s_pend_level);
    s_pend_valid = false;
}

/* Append one edge period, merging into the previous one when the level is unchanged (Flipper's
 * digital_signal_add_period_with_level / extend_last_period). Render-time only. */
static void emit(bool level, uint32_t dur10ps)
{
    if(s_pend_valid && (s_pend_level == level)) {
        s_pend_dur10ps += dur10ps;
        return;
    }
    flush_pending();
    s_pend_level = level;
    s_pend_dur10ps = dur10ps;
    s_pend_valid = true;
}

/* One load-modulated bit cell (Flipper iso14443_3a_signal_set_bit). Render-time only. */
static void emit_bit(bool one)
{
    if(one) {
        /* subcarrier burst in the first half, quiet-low tail: H L H L H L H  then long L */
        for(int i = 0; i < 7; i++) { emit((i & 1) == 0, T_SIG_X8); }
        emit(false, T_SIG_X8_X9);
    } else {
        /* quiet-low first half, then subcarrier burst: long L  then H L H L H L H L */
        emit(false, T_SIG_X8_X8);
        for(int i = 0; i < 8; i++) { emit((i & 1) == 0, T_SIG_X8); }
    }
}

/* Render one bit-cell template from a FRESH remainder (Flipper renders each template from 0). */
static void render_template(uint16_t *dur, uint8_t *lvl, size_t *n, bool one)
{
    s_nhalf = 0;
    s_rem = 0;
    s_pend_valid = false;
    s_overflow = false;
    emit_bit(one);
    flush_pending();
    *n = s_nhalf;
    for(size_t i = 0; i < s_nhalf; i++) { dur[i] = s_half_dur[i]; lvl[i] = s_half_lvl[i]; }
}

/* Split a rendered template's first low half in two so its half count is even (two adjacent lows are
 * one continuous low on the wire — identical RF). Needed so each cell packs to whole RMT symbols. */
static void even_align(uint16_t *dur, uint8_t *lvl, size_t *n)
{
    if(((*n) & 1u) == 0u) { return; }                     /* already even ('1' cell) */
    size_t i = 0;
    while(i < *n && lvl[i] != 0u) { i++; }                /* first low half */
    if(i >= *n) { return; }                               /* no low half (never for our cells) */
    for(size_t j = *n; j > i + 1u; j--) { dur[j] = dur[j - 1u]; lvl[j] = lvl[j - 1u]; }
    const uint16_t d = dur[i];
    dur[i]      = (uint16_t)(d / 2u);
    dur[i + 1u] = (uint16_t)(d - d / 2u);                 /* the two halves sum to d → identical duration */
    lvl[i + 1u] = 0u;                                     /* both low */
    *n += 1u;
}

/* Pack an even-length half template into RMT symbol words (two halves per word). Returns symbol count. */
static size_t pack_cell(const uint16_t *dur, const uint8_t *lvl, size_t n, rmt_symbol_word_t *out)
{
    const size_t ns = n / 2u;
    for(size_t i = 0; i < ns; i++) {
        out[i].duration0 = dur[2u * i];      out[i].level0 = lvl[2u * i];
        out[i].duration1 = dur[2u * i + 1u]; out[i].level1 = lvl[2u * i + 1u];
    }
    return ns;
}

/* Render the '1' and '0' cell templates once, even-align them, and pre-pack each into RMT symbol words
 * (call at arm, after the channel is up). After this, build_frame is a pure per-bit block-copy. */
static void render_templates(void)
{
    s_tpl_ready = false;
    render_template(s_tpl1_dur, s_tpl1_lvl, &s_tpl1_n, true);
    render_template(s_tpl0_dur, s_tpl0_lvl, &s_tpl0_n, false);
    if(s_overflow) { return; }
    even_align(s_tpl1_dur, s_tpl1_lvl, &s_tpl1_n);        /* '1' already even — no-op */
    even_align(s_tpl0_dur, s_tpl0_lvl, &s_tpl0_n);        /* '0' 9 -> 10 halves */
    s_cell1_n = pack_cell(s_tpl1_dur, s_tpl1_lvl, s_tpl1_n, s_cell1);
    s_cell0_n = pack_cell(s_tpl0_dur, s_tpl0_lvl, s_tpl0_n, s_cell0);
    s_tpl_ready = true;
}

/* Build the whole {at} frame directly into the RMT symbol array by copying the pre-packed cell runs
 * (SOF + per-bit data/parity cells) — Flipper streams pre-rendered cells; no half-buffer, no pack pass,
 * no per-edge math on the FDT-critical path. Returns the symbol count (0 on overflow). IRAM_ATTR. */
static size_t IRAM_ATTR build_frame(const uint8_t *data, const uint8_t *parity, size_t nbytes)
{
    size_t nsym = 0;

#define NOCSIF_APPEND_CELL(one) do {                                      \
        const rmt_symbol_word_t *cc_ = (one) ? s_cell1 : s_cell0;         \
        const size_t             cn_ = (one) ? s_cell1_n : s_cell0_n;     \
        if(nsym + cn_ > (size_t)NOCSIF_RMT_MAX_FRAME_SYMBOLS) { return 0; }\
        for(size_t k_ = 0; k_ < cn_; k_++) { s_sym[nsym + k_] = cc_[k_]; }\
        nsym += cn_;                                                      \
    } while(0)

    NOCSIF_APPEND_CELL(true); /* Start of frame = '1' cell */
    for(size_t b = 0; b < nbytes; b++) {
        const uint8_t byte = data[b];
        for(int bit = 0; bit < 8; bit++) { NOCSIF_APPEND_CELL(((byte >> bit) & 1u) != 0u); } /* LSB first */
        NOCSIF_APPEND_CELL(parity[b] != 0u);
    }
#undef NOCSIF_APPEND_CELL

    return nsym;
}

/* ---- public API ------------------------------------------------------------------------------ */
bool nocsif_iso14443a_rmt_init(int mosi_gpio, int sck_gpio)
{
    if(s_sym == NULL) {
        s_sym = (rmt_symbol_word_t *)heap_caps_calloc(NOCSIF_RMT_MAX_FRAME_SYMBOLS + 2, sizeof *s_sym, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if(s_sym == NULL) { ESP_LOGW(TAG, "no memory for the frame; {at} falls back to the FIFO reply"); return false; }
    }
    if(s_ready) { return true; }
    s_mosi = mosi_gpio;
    s_sck  = sck_gpio;

    /* Current output signal that drives MOSI = the SPI3 D-out; capture it so we can hand the pad
     * back after each waveform. Likewise capture the SPI3 clock signal on SCK so we can release
     * SCK to high-Z for the waveform (Flipper frees the SPI pins) and restore it afterwards. */
    s_spi_out_sig = GPIO.func_out_sel_cfg[mosi_gpio].func_sel;
    if(s_sck >= 0) { s_sck_out_sig = GPIO.func_out_sel_cfg[s_sck].func_sel; }

    rmt_tx_channel_config_t cc = {};
    cc.gpio_num = (gpio_num_t)mosi_gpio;
    cc.clk_src = RMT_CLK_SRC_DEFAULT;
    cc.resolution_hz = NOCSIF_RMT_RESOLUTION_HZ;
    cc.trans_queue_depth = 2;
    cc.flags.invert_out = false;
    cc.flags.with_dma = false;
    cc.flags.init_level = 0; /* idle low before the first edge (no subcarrier) */
    /* Prefer the full 4-block size so the whole {at} frame lives in channel memory (no refill ISR =
     * glitch-proof waveform); fall back to 2 blocks (driver streams via the threshold ISR) so the RMT
     * path still comes up rather than dropping to the FIFO reply. Both are DMA-free: zero int-DMA cost. */
    cc.mem_block_symbols = NOCSIF_RMT_MAX_SYMBOLS; /* 192 = 4 x 48-word blocks */
    if(rmt_new_tx_channel(&cc, &s_chan) != ESP_OK) {
        s_chan = NULL;
        cc.mem_block_symbols = 96; /* 2 blocks: always allocatable, whole-frame via ping-pong refill */
        if(rmt_new_tx_channel(&cc, &s_chan) != ESP_OK) {
            s_chan = NULL;
            ESP_LOGW(TAG, "rmt_new_tx_channel failed; {at} falls back to the FIFO reply");
            return false;
        }
    }
    s_mem_symbols = cc.mem_block_symbols; /* 192 => whole {at} frame resident => bare-metal capable */

    /* The driver just routed the RMT channel onto the MOSI pad; learn its signal index, then put
     * the pad back on SPI3 so ordinary chip register traffic keeps working until an {at}. */
    s_rmt_out_sig = GPIO.func_out_sel_cfg[mosi_gpio].func_sel;
    if(s_rmt_out_sig < RMT_SIG_OUT0_IDX) { s_rmt_out_sig = RMT_SIG_OUT0_IDX; } /* paranoia fallback */
    esp_rom_gpio_connect_out_signal((uint32_t)mosi_gpio, s_spi_out_sig, false, false);

    rmt_copy_encoder_config_t ec = {};
    if(rmt_new_copy_encoder(&ec, &s_encoder) != ESP_OK) {
        rmt_del_channel(s_chan);
        s_chan = NULL;
        ESP_LOGW(TAG, "rmt_new_copy_encoder failed");
        return false;
    }
    if(rmt_enable(s_chan) != ESP_OK) {
        rmt_del_encoder(s_encoder);
        rmt_del_channel(s_chan);
        s_encoder = NULL;
        s_chan = NULL;
        ESP_LOGW(TAG, "rmt_enable failed");
        return false;
    }

    /* Bare-metal fire eligibility: the RMT TX channels drive MOSI through the GPIO matrix via the
     * per-channel signals RMT_SIG_OUT0_IDX..OUT3_IDX, so the captured output signal names the channel
     * index directly. The deterministic fire loads the channel's own SRAM and triggers tx_start, so it
     * needs the WHOLE frame resident (the full 192-word channel) — the 2-block fallback streams through
     * the driver's threshold ISR and keeps rmt_transmit(). */
    {
        const uint32_t ch = s_rmt_out_sig - (uint32_t)RMT_SIG_OUT0_IDX;
        if(ch <= 3u && s_mem_symbols >= (uint32_t)NOCSIF_RMT_MAX_SYMBOLS) {
            s_rmt_ch = (int)ch;
            s_bm_available = true;
            /* Idle-low between frames; ENABLE memory wrap. The bare-metal one-shot {at} (<=192 words) still
             * stops at its zero-duration EOF marker before TX ever reaches the memory boundary, so wrap is a
             * no-op there. But the long READ reply (~730-820 symbols) streams via rmt_transmit, and the
             * driver's ping-pong refill only continues past the 192-word channel when wrap is on — with wrap
             * off the frame truncates at one channel's worth (PM3: 18 B came out as 5 bytes). */
            rmt_ll_tx_enable_wrap(&RMT, ch, true);
            rmt_ll_tx_fix_idle_level(&RMT, ch, 0, true);
        } else {
            s_rmt_ch = -1;
            s_bm_available = false;
        }
    }

    s_ready = true;
    /* W5-F2: pre-render the '1'/'0' cell templates ONCE here (Flipper's bank-fill), so each {at} is a
     * memcpy-concatenate with zero per-edge divides on the FDT-critical path. */
    render_templates();
    if(!s_tpl_ready) { ESP_LOGW(TAG, "cell template render overflowed; {at} RMT path disabled"); }
    ESP_LOGI(TAG, "RMT load-mod ready on GPIO%d (spi_sig=%u rmt_sig=%u ch=%d mem=%u baremetal=%d tpl1=%u tpl0=%u)",
             mosi_gpio, (unsigned)s_spi_out_sig, (unsigned)s_rmt_out_sig, s_rmt_ch, (unsigned)s_mem_symbols,
             (int)s_bm_available, (unsigned)s_tpl1_n, (unsigned)s_tpl0_n);
    return true;
}

/* Between two sessions: the frame's memory only, init() gets it again. The channel stays: rmt_del_channel() switches the pad's output off,
 * and the pad is MOSI of the bus that NFC, SD and LoRa share. */
void nocsif_iso14443a_rmt_rest(void)
{
    s_armed = false;
    heap_caps_free(s_sym);
    s_sym = NULL;
}

void nocsif_iso14443a_rmt_deinit(void)
{
    if(!s_ready && (s_chan == NULL)) { return; }
    /* If we masked the channel's TX interrupts for a bare-metal fire, restore the driver's mask. */
    if(s_bm_available && (s_rmt_ch >= 0) && (s_saved_ena != 0u)) {
        rmt_ll_enable_interrupt(&RMT, s_saved_ena, true);
        s_saved_ena = 0u;
    }
    /* Make sure the pad is back on SPI before we tear the channel down. */
    if(s_mosi >= 0) { esp_rom_gpio_connect_out_signal((uint32_t)s_mosi, s_spi_out_sig, false, false); }
    if(s_chan != NULL) {
        rmt_disable(s_chan);
        if(s_encoder != NULL) { rmt_del_encoder(s_encoder); s_encoder = NULL; }
        rmt_del_channel(s_chan);
        s_chan = NULL;
    }
    s_ready = false;
    s_armed = false;
    s_bm_available = false;
    s_rmt_ch = -1;
    s_mem_symbols = 0;
}

bool nocsif_iso14443a_rmt_ready(void) { return s_ready; }

/* Hand the MOSI pad to the RMT output, then release SCK. Flipper frees the SPI pins
 * (furi_hal_spi_bus_handle_deinit) around the signal so the chip's transparent-mode I/O — not the
 * host SPI peripheral — owns the interface. The one piece that matters on the shared SPI3 bus is the
 * clock: its deinit leaves SCK a PULLED-UP INPUT, not floating. A floating SCLK input glitches, and
 * the chip reads the noise as SPI clock edges and drops out of transparent mode — so MOSI toggles but
 * the load never mirrors it. Hold SCK at a stable high: release the output, enable the input buffer +
 * internal pull-up. We hold the bus (fast mode + sdcard lock), so no other SPI3 user touches SCK. */
static inline __attribute__((always_inline)) void pad_to_rmt_release_sck(void)
{
    /* Route MOSI -> RMT with a direct GPIO-matrix mux swap (just the output source), not a ROM call:
     * init already established the pad's output-enable/invert via esp_rom_gpio_connect_out_signal, so
     * only func_sel changes per {at}. Symmetric with the s_rmt_out_sig/s_spi_out_sig reads at init. */
    GPIO.func_out_sel_cfg[(uint32_t)s_mosi].func_sel = s_rmt_out_sig;
    if(s_sck >= 0) {
        GPIO.func_out_sel_cfg[s_sck].oen_sel = 1;          /* output-enable governed by GPIO_ENABLE */
        gpio_ll_output_disable(&GPIO, (gpio_num_t)s_sck);  /* stop driving SCK */
        gpio_ll_pullup_en(&GPIO, (gpio_num_t)s_sck);       /* defined high (Flipper: input + pull-up) */
        gpio_ll_input_enable(&GPIO, (gpio_num_t)s_sck);
    }
}

/* Restore SCK to the SPI3 clock (output-enable back to the peripheral) BEFORE the MOSI hand-back, so
 * the UNMASK_RECEIVE_DATA command + RX FSM that follow clock normally. */
static inline __attribute__((always_inline)) void pad_to_spi_restore_sck(void)
{
    if(s_sck >= 0) {
        gpio_ll_pullup_dis(&GPIO, (gpio_num_t)s_sck);      /* drop the transparent-mode pull-up */
        GPIO.func_out_sel_cfg[s_sck].oen_sel = 0;          /* output-enable back to the SPI peripheral */
        gpio_ll_output_enable(&GPIO, (gpio_num_t)s_sck);
    }
    GPIO.func_out_sel_cfg[(uint32_t)s_mosi].func_sel = s_spi_out_sig;   /* hand MOSI back to SPI3 (direct mux swap) */
}

/* TX interrupt bits for our channel. The bare-metal fire masks these so the IDF driver's TX ISR
 * can't act on OUR done event (it has no transaction queued), then we poll int_raw ourselves. */
static inline __attribute__((always_inline)) uint32_t bm_txbits(void)
{
    const uint32_t ch = (uint32_t)s_rmt_ch;
    return RMT_LL_EVENT_TX_DONE(ch) | RMT_LL_EVENT_TX_THRES(ch) | RMT_LL_EVENT_TX_ERROR(ch);
}

/* build_and_arm(): the reader-independent part of prepare() — build the waveform, load it into channel
 * SRAM (one-shot) or preload the first halves + arm the threshold (streaming), and mask our TX ISR. Does
 * NOT touch the MOSI pad, so it is safe to run while the chip is still doing SPI (e.g. pre-building the
 * READ reply during the {at}'s follow-RX idle, with the pad still on SPI for that RX). Sets s_armed. */
static bool IRAM_ATTR build_and_arm(const uint8_t *data, const uint8_t *parity, size_t nbytes)
{
    s_armed = false;
    if(!s_ready || !s_tpl_ready || (s_sym == NULL) || (data == NULL) || (parity == NULL) || (nbytes == 0u)) { return false; }

    const size_t nsym = build_frame(data, parity, nbytes);
    if(s_overflow || (nsym == 0u)) { return false; }
    s_pending_nsym = nsym;
    s_last_nsym = (uint32_t)nsym;

    /* One-shot bare-metal if the whole frame + EOF fits channel memory. A frame too big for the one-shot
     * either streams via the IDF ISR rmt_transmit (s_stream_prefer_transmit, default — preemption-proof
     * refill; see the note at the toggle) or, for A/B, via the hand-rolled bare-metal busy-poll stream.
     * When bare-metal isn't available at all (rare 96-word fallback channel) it always uses rmt_transmit. */
    s_fire_bm     = bm_effective() && ((nsym + 1u) <= (size_t)s_mem_symbols);
    s_fire_stream = bm_effective() && !s_fire_bm && !s_stream_prefer_transmit;
    s_last_fire_path = s_fire_bm ? 1 : (s_fire_stream ? 2 : 3);

    if(s_fire_bm) {
        /* Load the pre-built symbols straight into the channel's own SRAM and append the zero-duration
         * EOF marker (the transmitter stops there and raises TX_DONE). Then reset the read pointer and
         * mask our channel's TX interrupts so the driver ISR stays out of our hand-rolled done. */
        volatile uint32_t *mem = &RMTMEM[(uint32_t)s_rmt_ch * NOCSIF_RMT_WORDS_PER_CH];
        for(size_t i = 0; i < nsym; i++) { mem[i] = s_sym[i].val; }
        mem[nsym] = 0u; /* EOF */
        s_saved_ena = RMT.int_ena.val & bm_txbits();
        rmt_ll_enable_interrupt(&RMT, bm_txbits(), false);
        rmt_ll_clear_interrupt_status(&RMT, bm_txbits());
        rmt_ll_tx_reset_pointer(&RMT, (uint32_t)s_rmt_ch);
    } else if(s_fire_stream) {
        /* Streaming: append the EOF to s_sym so it rides the refill into channel memory and stops TX.
         * Preload both 96-word halves, arm the threshold at the half mark (fires each half consumed),
         * then finish() ping-pong-refills from s_sym. Wrap is on (init), so TX rolls 0->1->0 while we
         * refill the half it just left. Mask the driver ISR and poll the raw status, like the one-shot. */
        s_sym[nsym].val = 0u;                 /* EOF marker (s_sym is sized nsym+2) */
        s_stream_total  = nsym + 1u;
        volatile uint32_t *mem = &RMTMEM[(uint32_t)s_rmt_ch * NOCSIF_RMT_WORDS_PER_CH];
        const size_t pre = (s_stream_total < (size_t)s_mem_symbols) ? s_stream_total : (size_t)s_mem_symbols;
        for(size_t i = 0; i < pre; i++) { mem[i] = s_sym[i].val; }
        s_stream_cursor = pre;                /* next s_sym index to stream in */
        s_stream_half   = 0u;                 /* first TX_THRES refills half 0 (the first one consumed) */
        s_saved_ena = RMT.int_ena.val & bm_txbits();
        rmt_ll_enable_interrupt(&RMT, bm_txbits(), false);
        rmt_ll_clear_interrupt_status(&RMT, bm_txbits());
        rmt_ll_tx_set_limit(&RMT, (uint32_t)s_rmt_ch, NOCSIF_RMT_STREAM_HALF);
        rmt_ll_tx_reset_pointer(&RMT, (uint32_t)s_rmt_ch);
    }

    s_armed = true;
    return true;
}

/* prepare(): everything slow/jittery, BEFORE the FDT gate. Build + arm, then route MOSI->RMT and release
 * SCK. The chip must already be in transparent mode. Returns false (pad left on SPI) if the build fails. */
bool IRAM_ATTR nocsif_iso14443a_rmt_prepare(const uint8_t *data, const uint8_t *parity, size_t nbytes)
{
    if(!build_and_arm(data, parity, nbytes)) { return false; }
    pad_to_rmt_release_sck();
    return true;
}

/* prebuild(): build + arm ONLY — no pad, no transparent mode. For arming a reply ahead of its FDT window
 * (the READ reply, built during the {at}'s follow-RX idle while the pad is still on SPI). Fire it later by
 * entering transparent mode, calling arm_pad(), then fire()/finish(). */
bool IRAM_ATTR nocsif_iso14443a_rmt_prebuild(const uint8_t *data, const uint8_t *parity, size_t nbytes)
{
    return build_and_arm(data, parity, nbytes);
}

/* arm_pad(): route MOSI->RMT + release SCK for an already-armed (prebuilt) frame, at fire time. Returns
 * whether a frame is actually armed (false if the prebuild failed, so the caller can skip fire/finish). */
bool IRAM_ATTR nocsif_iso14443a_rmt_arm_pad(void)
{
    if(!s_armed) { return false; }
    pad_to_rmt_release_sck();
    return true;
}

static bool s_last_fire_ok = false;

/* fire(): start the armed waveform AT the FDT grid edge. Bare-metal = two register writes
 * (conf_update + tx_start), deterministic and jitter-free; else the IDF rmt_transmit dispatch. */
bool IRAM_ATTR nocsif_iso14443a_rmt_fire(void)
{
    if(!s_armed) { return false; }
    if(s_fire_bm || s_fire_stream) {
        rmt_ll_tx_start(&RMT, (uint32_t)s_rmt_ch); /* conf_update + tx_start (same 2-reg jitter-free start) */
        s_last_fire_ok = true;
    } else {
        rmt_transmit_config_t txc = {};
        txc.loop_count = 0;
        txc.flags.eot_level = 0; /* leave the line low after the last edge (no subcarrier) */
        s_last_fire_ok = (rmt_transmit(s_chan, s_encoder, s_sym,
                                       s_pending_nsym * sizeof(rmt_symbol_word_t), &txc) == ESP_OK);
    }
    return s_last_fire_ok;
}

/* finish(): block until the waveform has clocked out, restore SCK + hand MOSI back to SPI3. */
void IRAM_ATTR nocsif_iso14443a_rmt_finish(void)
{
    if(!s_armed) { return; }

    if(s_fire_bm) {
        if(s_last_fire_ok) {
            /* Poll specifically the TX-DONE bit (the driver's own EOF-marker idiom, rmt_tx.c). NOT the
             * raw helper's full mask: that also carries TX_THRES, which our multi-symbol frame trips at
             * the channel's mid-point mid-flight — exiting on it would restore the pad before the frame
             * finished. The frame airtime is ~nbits*9.44 us (<~0.4 ms for the {at}); cap the wait so a
             * stall can never wedge the worker. */
            const uint32_t done = RMT_LL_EVENT_TX_DONE((uint32_t)s_rmt_ch);
            const int64_t deadline = esp_timer_get_time() + 3000; /* us */
            while(!(rmt_ll_tx_get_interrupt_status_raw(&RMT, (uint32_t)s_rmt_ch) & done)) {
                if(esp_timer_get_time() >= deadline) { rmt_ll_tx_stop(&RMT, (uint32_t)s_rmt_ch); break; }
            }
        }
        rmt_ll_clear_interrupt_status(&RMT, bm_txbits());
        if(s_saved_ena != 0u) { rmt_ll_enable_interrupt(&RMT, s_saved_ena, true); } /* restore driver's mask */
    } else if(s_fire_stream) {
        if(s_last_fire_ok) {
            /* Ping-pong refill: each time the transmitter finishes a 96-word half (TX_THRES), copy the
             * next run of s_sym into the half it just left. TX is reading the OTHER half meanwhile (wrap
             * on), and a half is ~210 us of airtime vs ~us to copy, so a busy-poll keeps well ahead. The
             * appended EOF marker rides in with the final run and stops TX (raises TX_DONE). Cap the whole
             * wait so a stall (e.g. a long preemption) can never wedge the worker. */
            const uint32_t thres = RMT_LL_EVENT_TX_THRES((uint32_t)s_rmt_ch);
            const uint32_t done  = RMT_LL_EVENT_TX_DONE((uint32_t)s_rmt_ch);
            volatile uint32_t *mem = &RMTMEM[(uint32_t)s_rmt_ch * NOCSIF_RMT_WORDS_PER_CH];
            const int64_t deadline = esp_timer_get_time() + 5000; /* us: >> ~1.6 ms for an 18-byte frame */
            while(s_stream_cursor < s_stream_total) {
                const uint32_t raw = rmt_ll_tx_get_interrupt_status_raw(&RMT, (uint32_t)s_rmt_ch);
                if(raw & thres) {
                    rmt_ll_clear_interrupt_status(&RMT, thres);
                    const uint32_t base = s_stream_half * NOCSIF_RMT_STREAM_HALF;
                    size_t n = s_stream_total - s_stream_cursor;
                    if(n > NOCSIF_RMT_STREAM_HALF) { n = NOCSIF_RMT_STREAM_HALF; }
                    for(size_t i = 0; i < n; i++) { mem[base + i] = s_sym[s_stream_cursor + i].val; }
                    for(size_t i = n; i < NOCSIF_RMT_STREAM_HALF; i++) { mem[base + i] = 0u; } /* EOF pad */
                    s_stream_cursor += n;
                    s_stream_half ^= 1u;
                }
                if(esp_timer_get_time() >= deadline) { rmt_ll_tx_stop(&RMT, (uint32_t)s_rmt_ch); break; }
            }
            /* All symbols (and the EOF) are queued; wait for the transmitter to clock out and stop. */
            while(!(rmt_ll_tx_get_interrupt_status_raw(&RMT, (uint32_t)s_rmt_ch) & done)) {
                if(esp_timer_get_time() >= deadline) { rmt_ll_tx_stop(&RMT, (uint32_t)s_rmt_ch); break; }
            }
        }
        rmt_ll_clear_interrupt_status(&RMT, bm_txbits());
        if(s_saved_ena != 0u) { rmt_ll_enable_interrupt(&RMT, s_saved_ena, true); }
    } else {
        if(s_last_fire_ok) { (void)rmt_tx_wait_all_done(s_chan, 20 /* ms */); }
    }

    pad_to_spi_restore_sck();
    s_armed = false;
}

bool nocsif_iso14443a_rmt_tx(const uint8_t *data, const uint8_t *parity, size_t nbytes)
{
    if(!nocsif_iso14443a_rmt_prepare(data, parity, nbytes)) { return false; }
    const bool ok = nocsif_iso14443a_rmt_fire();
    nocsif_iso14443a_rmt_finish();
    return ok;
}

/* Bench diagnostic (bridge `attime` via nocsif_emu_at_profile): split the two reader-independent {at}
 * transport segments — the waveform BUILD and the RMTMEM symbol LOAD — using synthetic data, so the
 * ~97 us turnaround cost can be attributed WITHOUT a reader present. Touches no chip register and no
 * shared pad: it writes only the private RMT channel RAM, which every real fire reloads first, so it is
 * safe to call while idle. Reports the MIN over a few iterations (a preemption, e.g. the SD worker, can
 * only inflate a sample, so MIN is the true cost). Run with NO reader near the watch — it shares the
 * static build buffers with the live {at} path. us assumes the 240 MHz CPU clock. */
void IRAM_ATTR nocsif_iso14443a_rmt_profile(const uint8_t *data, const uint8_t *parity, size_t nbytes,
                                            uint32_t *build_us, uint32_t *load_us, uint32_t *nsym_out)
{
    if(build_us) { *build_us = 0; }
    if(load_us)  { *load_us  = 0; }
    if(nsym_out) { *nsym_out = 0; }
    if(!s_ready || !s_tpl_ready || (s_sym == NULL) || (data == NULL) || (parity == NULL) || (nbytes == 0u)) { return; }

    uint32_t bmin = 0xFFFFFFFFu, lmin = 0xFFFFFFFFu;
    size_t   nsym = 0u;
    for(int k = 0; k < 8; k++) {
        const uint32_t t0 = esp_cpu_get_cycle_count();
        nsym = build_frame(data, parity, nbytes);
        const uint32_t t1 = esp_cpu_get_cycle_count();
        if((nsym != 0u) && bm_effective() && ((nsym + 1u) <= (size_t)s_mem_symbols)) {
            volatile uint32_t *mem = &RMTMEM[(uint32_t)s_rmt_ch * NOCSIF_RMT_WORDS_PER_CH];
            for(size_t i = 0; i < nsym; i++) { mem[i] = s_sym[i].val; }
            mem[nsym] = 0u;
        }
        const uint32_t t2 = esp_cpu_get_cycle_count();
        const uint32_t b = (t1 - t0) / 240u;
        const uint32_t l = (t2 - t1) / 240u;
        if(b < bmin) { bmin = b; }
        if(l < lmin) { lmin = l; }
    }
    if(build_us) { *build_us = bmin; }
    if(load_us)  { *load_us  = lmin; }
    if(nsym_out) { *nsym_out = (uint32_t)nsym; }
}

bool nocsif_iso14443a_rmt_baremetal_available(void) { return s_bm_available; }
void nocsif_iso14443a_rmt_set_baremetal(bool enable) { s_bm_enabled = enable; }
bool nocsif_iso14443a_rmt_get_baremetal(void) { return bm_effective(); }

void nocsif_iso14443a_rmt_set_stream_transmit(bool prefer_transmit) { s_stream_prefer_transmit = prefer_transmit; }
bool nocsif_iso14443a_rmt_get_stream_transmit(void) { return s_stream_prefer_transmit; }
int  nocsif_iso14443a_rmt_last_fire_path(void) { return s_last_fire_path; }
uint32_t nocsif_iso14443a_rmt_last_nsym(void) { return s_last_nsym; }
