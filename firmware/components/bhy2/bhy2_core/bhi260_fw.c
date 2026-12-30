/*
 * NocSif — BHI260AP RAM firmware image accessor. See bhi260_fw.h.
 *
 * This is the ONLY translation unit that includes the big image header, so the
 * blob is defined exactly once.
 */
#include "bhi260_fw.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"               /* tinfl_decompress — in the ESP32-S3 ROM, no flash cost */

/* s_bhi260_fw_z[] + BHI260_FW_RAW_SIZE: Bosch's image (bhi260_fw_image.h, vendored UNMODIFIED from
 * SensorLib v0.3.1) as a zlib stream, packed by gen_fw_image_z.py. */
#include "bhi260_fw_image_z.h"

uint8_t *nocsif_bhi260_fw_unpack(uint32_t *size)
{
    /* The inflate state is ~11 KB: heap, not the caller's 6 KB stack. Both blocks are CPU-only -> PSRAM. */
    uint8_t            *out = heap_caps_malloc(BHI260_FW_RAW_SIZE, MALLOC_CAP_SPIRAM);
    tinfl_decompressor *inf = heap_caps_malloc(sizeof *inf, MALLOC_CAP_SPIRAM);
    size_t       in_len = sizeof s_bhi260_fw_z, out_len = BHI260_FW_RAW_SIZE;
    tinfl_status st     = TINFL_STATUS_FAILED;
    if (out && inf) {
        tinfl_init(inf);
        /* The whole stream in one call. The zlib header flag also makes it check the trailing Adler-32. */
        st = tinfl_decompress(inf, s_bhi260_fw_z, &in_len, out, out, &out_len,
                              TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    }
    heap_caps_free(inf);
    if (st != TINFL_STATUS_DONE || out_len != BHI260_FW_RAW_SIZE) {
        ESP_LOGE("bhi260_fw", "unpack failed: status %d, %u of %u bytes%s", (int)st, (unsigned)out_len,
                 (unsigned)BHI260_FW_RAW_SIZE, (out && inf) ? "" : " (no PSRAM)");
        heap_caps_free(out);
        return NULL;
    }
    *size = BHI260_FW_RAW_SIZE;
    return out;
}
