/*
 * NocSif — UI apps framework: per-screen state lifecycle. See ui_app.h.
 *
 * One PSRAM block per open screen: a small header (which app it belongs to) followed by the app's state
 * struct. The block's address rides as the user_data of the root's LV_EVENT_DELETE handler, so each root
 * frees exactly the state it was opened with, even if the app's slot has since been re-pointed.
 */
#include "ui_app.h"

#include <stdint.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "ui_app";

/* Precedes the state. 8-byte aligned so the state that follows it is aligned for any member type. */
typedef struct {
    const nocsif_app_desc_t *desc;
    uint32_t                 magic;
} __attribute__((aligned(8))) app_blk_t;

#define APP_BLK_MAGIC 0x41505031u   /* "APP1" — catches a stale/double free in a debug log */

static inline void *blk_state(app_blk_t *blk)
{
    return blk->desc->state_size ? (void *)(blk + 1) : NULL;
}

static void app_blk_release(app_blk_t *blk)
{
    const nocsif_app_desc_t *d = blk->desc;
    void *st = blk_state(blk);
    if (d->state && *d->state == st) *d->state = NULL;   /* only if no newer instance re-pointed it */
    blk->magic = 0;
    heap_caps_free(blk);
}

static void app_root_delete_cb(lv_event_t *e)
{
    app_blk_t *blk = (app_blk_t *)lv_event_get_user_data(e);
    if (blk == NULL) return;
    if (blk->magic != APP_BLK_MAGIC) {
        ESP_LOGE(TAG, "root delete: bad state block %p (magic %08lx)", (void *)blk, (unsigned long)blk->magic);
        return;
    }
    if (blk->desc->exit) blk->desc->exit(blk_state(blk));
    app_blk_release(blk);
}

lv_obj_t *nocsif_app_open(const nocsif_app_desc_t *d, void *arg)
{
    if (d == NULL || d->enter == NULL) return NULL;

    app_blk_t *blk = NULL;
    if (d->state_size || d->exit) {
        blk = (app_blk_t *)heap_caps_calloc(1, sizeof *blk + d->state_size, MALLOC_CAP_SPIRAM);
        if (blk == NULL) {
            ESP_LOGE(TAG, "'%s': state calloc(%u) failed — not opened", d->id ? d->id : "?",
                     (unsigned)d->state_size);
            return NULL;
        }
        blk->desc  = d;
        blk->magic = APP_BLK_MAGIC;
        if (d->state) {
            if (*d->state) ESP_LOGW(TAG, "'%s' opened while a previous instance is alive", d->id ? d->id : "?");
            *d->state = blk_state(blk);
        }
    }

    lv_obj_t *root = d->enter(arg);
    if (root == NULL) {
        if (blk) app_blk_release(blk);
        return NULL;
    }
    /* Added after enter(): the app's own root DELETE callbacks run first, with the state still valid. */
    if (blk) lv_obj_add_event_cb(root, app_root_delete_cb, LV_EVENT_DELETE, blk);
    return root;
}

void nocsif_app_label_set(lv_obj_t *label, const char *text)
{
    if (label && text && strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}
