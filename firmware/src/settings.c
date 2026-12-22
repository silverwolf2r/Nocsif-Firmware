/*
 * Persistent settings store implementation. See settings.h.
 *
 * Thin wrapper over a single NVS handle in the "nocsif" namespace. The two button-binding
 * values (FN launch target, PWR double-press shortcut) are also mirrored into a small RAM
 * cache so a button-action callback on the LVGL task can read them without a flash access.
 *
 * Flash-safe from any stack: every NVS call below goes through nocsif_flash_safe_call()
 * (flash_safe.h), so a PSRAM-stacked caller (taskLVGL, the weather worker, the bridge) runs the
 * op on the shared internal stack instead of tripping IDF's cache-disabled SP assert. The op
 * bodies hold only the NVS calls; logging and the PIN hash stay on the caller's stack.
 */
#include "settings.h"

#include <string.h>

#include "nvs_flash.h"
#include "nvs.h"
#include "esp_random.h"
#include "mbedtls/sha256.h"
#include "mbedtls/platform_util.h"   /* for mbedtls_platform_zeroize, which optimizers won't strip even at -O2 */
#include "esp_log.h"
#include "flash_safe.h"

static const char *TAG = "settings";

#define NS              "nocsif"
#define KEY_FN_TARGET   "fn.target"     /* app id the FN button launches */
#define KEY_PWR_DOUBLE  "pwr.double"    /* app id a PWR double-press launches */
#define DEF_FN_TARGET   "wifi"          /* default FN target; must be a screen that is actually enabled */
#define BIND_MAX        32              /* longest app id string the cache needs to hold */

#define KEY_DEV_NAME    "dev.name"      /* the friendly name shown on the network; also the WiFi hostname source */
#define DEF_DEV_NAME    "NocSif watch"  /* fallback identity when no name has been set */
#define DEVNAME_MAX     32              /* cache buffer size; the name is shown as typed, the hostname is sanitized separately */

#define KEY_PIN_SALT    "pin.salt"      /* random per-passcode salt, stored as a blob */
#define KEY_PIN_HASH    "pin.hash"      /* SHA-256(salt || pin), stored as a blob */
#define PIN_SALT_LEN    16
#define PIN_HASH_LEN    32
#define PIN_INPUT_MAX   16              /* longest pin this module will hash; the on-screen keypad sends at most 8 digits */

static nvs_handle_t s_nvs;
static bool         s_ready;

/* RAM cache for the button bindings — see the header for why it's safe on the LVGL task. */
static char s_fn_target[BIND_MAX]  = DEF_FN_TARGET;
static char s_pwr_double[BIND_MAX] = "";

/* RAM cache for the device name, primed at init and safe to read on the LVGL task. */
static char s_dev_name[DEVNAME_MAX] = DEF_DEV_NAME;

/* RAM cache tracking whether a passcode is set, for the settings screen's live tag. */
static bool s_has_pin;

/* ---- routed NVS ops (run via nocsif_flash_safe_call; NVS calls only) ------------------------ */

typedef struct {
    const char *key;
    const char *sval;       /* set_str value                         */
    char       *out;        /* get_str destination                   */
    size_t     *len;        /* get_str / get_blob in-out length      */
    int32_t     ival;       /* set_i32 value                         */
    int32_t    *iout;       /* get_i32 destination                   */
    void       *blob;       /* get_blob destination                  */
} kv_op_t;

static esp_err_t op_get_str(void *a)  { kv_op_t *o = a; return nvs_get_str(s_nvs, o->key, o->out, o->len); }
static esp_err_t op_get_i32(void *a)  { kv_op_t *o = a; return nvs_get_i32(s_nvs, o->key, o->iout); }
static esp_err_t op_get_blob(void *a) { kv_op_t *o = a; return nvs_get_blob(s_nvs, o->key, o->blob, o->len); }

static esp_err_t op_set_str(void *a)
{
    kv_op_t *o = a;
    esp_err_t err = nvs_set_str(s_nvs, o->key, o->sval);
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}

static esp_err_t op_set_i32(void *a)
{
    kv_op_t *o = a;
    esp_err_t err = nvs_set_i32(s_nvs, o->key, o->ival);
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}

static esp_err_t op_erase(void *a)
{
    kv_op_t *o = a;
    esp_err_t err = nvs_erase_key(s_nvs, o->key);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;     /* already absent */
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}

typedef struct {
    const uint8_t *salt;
    const uint8_t *hash;
} pin_op_t;

static esp_err_t op_set_pin(void *a)
{
    pin_op_t *o = a;
    esp_err_t err = nvs_set_blob(s_nvs, KEY_PIN_SALT, o->salt, PIN_SALT_LEN);
    if (err == ESP_OK) err = nvs_set_blob(s_nvs, KEY_PIN_HASH, o->hash, PIN_HASH_LEN);
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    return err;
}

static esp_err_t op_clear_pin(void *a)
{
    (void)a;
    /* erase_key returns NOT_FOUND if absent — fine, ignore. */
    (void)nvs_erase_key(s_nvs, KEY_PIN_SALT);
    (void)nvs_erase_key(s_nvs, KEY_PIN_HASH);
    return nvs_commit(s_nvs);
}

esp_err_t nocsif_settings_get_str(const char *key, char *out, size_t len, const char *dflt)
{
    if (out == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ready) {
        size_t n = len;
        kv_op_t o = { .key = key, .out = out, .len = &n };
        esp_err_t err = nocsif_flash_safe_call(op_get_str, &o);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "get_str('%s') -> %s (using default)", key, esp_err_to_name(err));
        }
    }
    /* key absent, store not ready, or an error occurred: fall back to the default */
    if (dflt) {
        strlcpy(out, dflt, len);
    } else {
        out[0] = '\0';
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nocsif_settings_set_str(const char *key, const char *val)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    kv_op_t o = { .key = key, .sval = val ? val : "" };
    esp_err_t err = nocsif_flash_safe_call(op_set_str, &o);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_str('%s') -> %s", key, esp_err_to_name(err));
    }
    return err;
}

int32_t nocsif_settings_get_i32(const char *key, int32_t dflt)
{
    if (!s_ready) {
        return dflt;
    }
    int32_t v = 0;
    kv_op_t o = { .key = key, .iout = &v };
    esp_err_t err = nocsif_flash_safe_call(op_get_i32, &o);
    if (err == ESP_OK) {
        return v;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "get_i32('%s') -> %s (using default)", key, esp_err_to_name(err));
    }
    return dflt;
}

esp_err_t nocsif_settings_set_i32(const char *key, int32_t val)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    kv_op_t o = { .key = key, .ival = val };
    esp_err_t err = nocsif_flash_safe_call(op_set_i32, &o);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_i32('%s') -> %s", key, esp_err_to_name(err));
    }
    return err;
}

esp_err_t nocsif_settings_erase(const char *key)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    kv_op_t o = { .key = key };
    esp_err_t err = nocsif_flash_safe_call(op_erase, &o);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase('%s') -> %s", key, esp_err_to_name(err));
    }
    return err;
}

/* ---- button bindings ------------------------------------------------------- */

const char *nocsif_settings_fn_target(void)  { return s_fn_target;  }
const char *nocsif_settings_pwr_double(void) { return s_pwr_double; }

void nocsif_settings_set_fn_target(const char *id)
{
    strlcpy(s_fn_target, (id && id[0]) ? id : DEF_FN_TARGET, sizeof s_fn_target);
    nocsif_settings_set_str(KEY_FN_TARGET, s_fn_target);
    ESP_LOGI(TAG, "FN target = '%s'", s_fn_target);
}

void nocsif_settings_set_pwr_double(const char *id)
{
    strlcpy(s_pwr_double, (id && id[0]) ? id : "", sizeof s_pwr_double);
    nocsif_settings_set_str(KEY_PWR_DOUBLE, s_pwr_double);
    ESP_LOGI(TAG, "PWR double = '%s'", s_pwr_double[0] ? s_pwr_double : "(none)");
}

/* ---- device name ---------------------------------------------------------- */

const char *nocsif_settings_device_name(void) { return s_dev_name; }

void nocsif_settings_set_device_name(const char *name)
{
    strlcpy(s_dev_name, (name && name[0]) ? name : DEF_DEV_NAME, sizeof s_dev_name);
    nocsif_settings_set_str(KEY_DEV_NAME, s_dev_name);
    ESP_LOGI(TAG, "device name = '%s'", s_dev_name);
}

/* ---- hashed passcode -------------------------------------------------- */

/* Computes out[32] = SHA-256(salt[16] || pin). Wipes its scratch buffer before returning. */
static void pin_hash(const uint8_t salt[PIN_SALT_LEN], const char *pin, uint8_t out[PIN_HASH_LEN])
{
    uint8_t buf[PIN_SALT_LEN + PIN_INPUT_MAX];
    size_t plen = strnlen(pin, PIN_INPUT_MAX);
    memcpy(buf, salt, PIN_SALT_LEN);
    memcpy(buf + PIN_SALT_LEN, pin, plen);
    mbedtls_sha256(buf, PIN_SALT_LEN + plen, out, 0);   /* is224 = 0 selects SHA-256 rather than SHA-224 */
    mbedtls_platform_zeroize(buf, sizeof buf);          /* wipe the temporary salt||pin buffer so it doesn't linger on the stack */
}

esp_err_t nocsif_settings_set_pin(const char *pin)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (pin == NULL || pin[0] == '\0') {
        return nocsif_settings_clear_pin();
    }
    uint8_t salt[PIN_SALT_LEN], hash[PIN_HASH_LEN];
    esp_fill_random(salt, sizeof salt);
    pin_hash(salt, pin, hash);                     /* hashed on the caller's stack, never the shared one */
    pin_op_t o = { .salt = salt, .hash = hash };
    esp_err_t err = nocsif_flash_safe_call(op_set_pin, &o);
    mbedtls_platform_zeroize(hash, sizeof hash);   /* don't leave the hash on the stack */
    if (err == ESP_OK) {
        s_has_pin = true;
        ESP_LOGI(TAG, "passcode set");
    } else {
        ESP_LOGE(TAG, "set_pin -> %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t nocsif_settings_clear_pin(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = nocsif_flash_safe_call(op_clear_pin, NULL);
    if (err == ESP_OK) {
        s_has_pin = false;   /* only clear the in-RAM flag once the erase has actually committed */
        ESP_LOGI(TAG, "passcode cleared");
    } else {
        ESP_LOGE(TAG, "clear_pin commit -> %s (passcode still stored)", esp_err_to_name(err));
    }
    return err;
}

bool nocsif_settings_has_pin(void)
{
    return s_has_pin;
}

bool nocsif_settings_verify_pin(const char *pin)
{
    if (!s_ready || !s_has_pin || pin == NULL) {
        return false;
    }
    uint8_t salt[PIN_SALT_LEN], stored[PIN_HASH_LEN], calc[PIN_HASH_LEN];
    size_t sl = sizeof salt, hl = sizeof stored;
    kv_op_t os = { .key = KEY_PIN_SALT, .blob = salt,   .len = &sl };
    if (nocsif_flash_safe_call(op_get_blob, &os) != ESP_OK || sl != PIN_SALT_LEN) {
        return false;
    }
    kv_op_t oh = { .key = KEY_PIN_HASH, .blob = stored, .len = &hl };
    if (nocsif_flash_safe_call(op_get_blob, &oh) != ESP_OK || hl != PIN_HASH_LEN) {
        return false;
    }
    pin_hash(salt, pin, calc);                     /* caller's stack (SHA DMA must not see RTC-fast RAM) */
    uint8_t diff = 0;
    for (int i = 0; i < PIN_HASH_LEN; i++) {
        diff |= (uint8_t)(calc[i] ^ stored[i]);   /* XOR every byte so the loop time doesn't depend on where a mismatch occurs */
    }
    mbedtls_platform_zeroize(calc, sizeof calc);
    mbedtls_platform_zeroize(stored, sizeof stored);
    return diff == 0;
}

const char *nocsif_settings_pin_str(void)
{
    return s_has_pin ? "set" : "none";
}

esp_err_t nocsif_settings_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    /* The shared flash-op stack first (main task, early boot): every PSRAM-stacked task that can reach
     * an NVS call (taskLVGL, nocsif_wx, the bridge) is created after this. Non-fatal: without it those
     * callers' ops are refused (defaults / an error), never the cache assert. */
    (void)nocsif_flash_safe_init();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* The partition is either brand new or was written by an incompatible NVS version.
         * Erase and retry once — nothing durable lives there yet, since every setting has a
         * usable default it can fall back to. */
        ESP_LOGW(TAG, "nvs_flash_init -> %s; erasing NVS partition and retrying", esp_err_to_name(err));
        if ((err = nvs_flash_erase()) == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s — settings will use defaults (RAM only)",
                 esp_err_to_name(err));
        return err;
    }
    if ((err = nvs_open(NS, NVS_READWRITE, &s_nvs)) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open('%s') failed: %s — settings will use defaults (RAM only)",
                 NS, esp_err_to_name(err));
        return err;
    }
    s_ready = true;

    /* Load the button-binding cache from flash, defaulting anything that isn't set. */
    nocsif_settings_get_str(KEY_FN_TARGET,  s_fn_target,  sizeof s_fn_target,  DEF_FN_TARGET);
    nocsif_settings_get_str(KEY_PWR_DOUBLE, s_pwr_double, sizeof s_pwr_double, "");
    nocsif_settings_get_str(KEY_DEV_NAME,   s_dev_name,   sizeof s_dev_name,   DEF_DEV_NAME);
    /* Determine whether a passcode is stored by checking the blob's length. Passing a
     * NULL output buffer to nvs_get_blob returns the stored size instead of the data,
     * or NOT_FOUND if it doesn't exist. */
    size_t hl = 0;
    kv_op_t oh = { .key = KEY_PIN_HASH, .blob = NULL, .len = &hl };
    s_has_pin = (nocsif_flash_safe_call(op_get_blob, &oh) == ESP_OK && hl == PIN_HASH_LEN);
    ESP_LOGI(TAG, "settings up (nvs '%s'): FN='%s' PWR-double='%s' passcode=%s",
             NS, s_fn_target, s_pwr_double[0] ? s_pwr_double : "(none)", s_has_pin ? "set" : "none");
    return ESP_OK;
}
