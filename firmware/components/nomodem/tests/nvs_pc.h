/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Just enough of ESP-IDF for watch_test.c. */
#ifndef NVS_PC_H_
#define NVS_PC_H_

typedef int esp_err_t;
typedef int nvs_handle_t;
typedef int SemaphoreHandle_t;
enum { ESP_OK = 0, ESP_ERR_NVS_NOT_FOUND = 0x1102, NVS_READONLY = 0, NVS_READWRITE = 1, MALLOC_CAP_SPIRAM = 0, portMAX_DELAY = 0 };
static int pc_say;		/* 1: the log, too */
#define ESP_LOGI(tag, ...) (pc_say ? (void)(printf("%s: ", tag), printf(__VA_ARGS__), printf("\n")) : (void)0)
#define heap_caps_calloc(n, size, caps) calloc(n, size)
#define heap_caps_free free
#define xSemaphoreCreateMutex() 1
#define xSemaphoreTake(s, t) ((void)(s))
#define xSemaphoreGive(s) ((void)(s))

static struct pc_nvs { char key[16]; size_t len; unsigned char data[4096]; } pc_nvs[4];
static struct pc_nvs *pc_nvs_find(const char *key)
{
	for (int i = 0; i < 4; i++) if (pc_nvs[i].len && !strcmp(pc_nvs[i].key, key)) return &pc_nvs[i];
	return NULL;
}
static void pc_nvs_wrote(void);
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) { (void)ns, (void)mode; *h = 1; return ESP_OK; }
static void nvs_close(nvs_handle_t h) { (void)h; }
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *to, size_t *len)
{
	const struct pc_nvs *k = pc_nvs_find(key);
	(void)h;
	if (!k) return ESP_ERR_NVS_NOT_FOUND;
	if (k->len > *len) return -1;
	memcpy(to, k->data, *len = k->len);
	return ESP_OK;
}
static esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *from, size_t len)
{
	struct pc_nvs *k = pc_nvs_find(key);
	(void)h;
	for (int i = 0; !k && i < 4; i++) if (!pc_nvs[i].len) k = &pc_nvs[i];
	snprintf(k->key, sizeof(k->key), "%s", key);
	memcpy(k->data, from, k->len = len);
	pc_nvs_wrote();
	return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
	struct pc_nvs *k = pc_nvs_find(key);
	(void)h;
	pc_nvs_wrote();
	if (!k) return ESP_ERR_NVS_NOT_FOUND;
	k->len = 0;
	return ESP_OK;
}
static esp_err_t nocsif_flash_safe_call(esp_err_t (*op)(void *), void *arg) { return op(arg); }
#endif
