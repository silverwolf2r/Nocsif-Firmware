/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* sub_rx.h. Numbers: SX1261/2 data sheet, rev 2.1; the endless packet: the chip counts the bytes it has put into its 256 bytes of memory against
 * register 0x06BB; who keeps moving that number ahead of the counter gets a packet without an end. */
#include <errno.h>
#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sub_rx.h"

enum { PIN_SCK = 35, PIN_MISO = 33, PIN_MOSI = 34, PIN_CS = 36, PIN_DIO1 = 14, PIN_RST = 47, PIN_BUSY = 48 };
enum { C_STANDBY = 0x80, C_RX = 0x82, C_SLEEP = 0x84, C_FREQ = 0x86, C_CALIBRATE = 0x89, C_TYPE = 0x8A, C_MODULATION = 0x8B, C_PACKET = 0x8C, C_BASE = 0x8F, C_REGULATOR = 0x96,
       C_TCXO = 0x97, C_IMAGE = 0x98, C_SWITCH = 0x9D, C_IRQ = 0x08, C_IRQ_CLEAR = 0x02, C_ERRORS_CLEAR = 0x07, C_ERRORS = 0x17, C_IRQ_GET = 0x12, C_RSSI = 0x15,
       C_REG_WRITE = 0x0D, C_REG_READ = 0x1D, C_BUF_READ = 0x1E };
enum { R_VERSION = 0x0320, R_CLOCK = 0x06AC, R_LENGTH = 0x06BB, R_SYNC = 0x06C0, R_POINTER = 0x0803, R_GAIN = 0x08AC };
enum { IRQ_RX_DONE = 1 << 1, IRQ_SYNC = 1 << 3, XTAL = 32000000, BUF = 272 };

static const struct sub_board *board;
static spi_device_handle_t dev;
static uint8_t *tx, *rx;
static bool powered;
static int image_of;	/* MHz / 4 the image was calibrated for */

static bool ready(uint32_t us)
{
	for (const int64_t end = esp_timer_get_time() + us; gpio_get_level(PIN_BUSY);) if (esp_timer_get_time() > end) return false;
	return true;
}

/* n bytes out of tx; in: they come back in rx (then a multiple of 4, or the SPI driver wants memory). */
static bool transfer(size_t n, bool in)
{
	spi_transaction_t t = {.length = n * 8, .tx_buffer = tx, .rx_buffer = in ? rx : NULL, .rxlength = in ? n * 8 : 0};
	if (!ready(20000)) return false;
	gpio_set_level(PIN_CS, 0);
	const esp_err_t e = spi_device_polling_transmit(dev, &t);
	gpio_set_level(PIN_CS, 1);
	esp_rom_delay_us(1);	/* BUSY rises 600 ns after */
	return e == ESP_OK;
}

static bool command(uint8_t c, const void *arg, size_t n)
{
	if (c == 0x83 || c == 0xD1 || c == 0xD2 || c == 0x0E || c == 0x95 || c == 0x8E) return false;	/* what sends, or prepares it */
	tx[0] = c, memcpy(tx + 1, arg, n);
	return transfer(n + 1, false);
}
#define CMD(c, ...) command(c, (const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}))

static bool reg_write(uint16_t at, const uint8_t *v, size_t n)
{
	tx[0] = C_REG_WRITE, tx[1] = (uint8_t)(at >> 8), tx[2] = (uint8_t)at, memcpy(tx + 3, v, n);
	return transfer(n + 3, false);
}
static const uint8_t *reg_read(uint16_t at, size_t n)
{
	memset(tx, 0, n + 8);
	tx[0] = C_REG_READ, tx[1] = (uint8_t)(at >> 8), tx[2] = (uint8_t)at;
	return transfer((n + 4 + 3) & ~3U, true) ? rx + 4 : NULL;
}
static const uint8_t *answer(uint8_t c, size_t n)	/* of a command that reads: behind the status */
{
	memset(tx, 0, n + 8);
	tx[0] = c;
	return transfer((n + 2 + 3) & ~3U, true) ? rx + 2 : NULL;
}

static bool take(void) { return board->bus(true); }
static void give(void) { board->bus(false); }

static bool wake(void)
{
	gpio_set_level(PIN_RST, 0);
	esp_rom_delay_us(300);
	gpio_set_level(PIN_RST, 1);
	vTaskDelay(pdMS_TO_TICKS(5));
	image_of = 0;
	/* Bit 6: the bit clock runs by itself. Otherwise it follows the edges of the signal: 1 to 2 % off on noise, and wandering. (STM32WL's manual, whose
	 * radio is the same, calls the register GBSYNCR. Measured: bit 4 alone stops the bits.) */
	const uint8_t gain = 0x96, clock = 0x40;
	return ready(50000) && CMD(C_STANDBY, 0) && CMD(C_TCXO, 0x00 /* 1.6 V */, 0, 1, 64 /* 5 ms */) && CMD(C_ERRORS_CLEAR, 0, 0) && CMD(C_CALIBRATE, 0x7F) && ready(50000) &&
	       CMD(C_REGULATOR, 1) && CMD(C_SWITCH, 1) && CMD(C_TYPE, 0) && CMD(C_BASE, 0, 0) && reg_write(R_GAIN, &gain, 1) && reg_write(R_CLOCK, &clock, 1);
}

static int open(int spi_hz)
{
	if (!tx) tx = heap_caps_malloc(BUF, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
	if (!rx) rx = heap_caps_malloc(BUF, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
	if (!tx || !rx) return -ENOMEM;
	if (!powered && !(powered = board->power(true))) return -EBUSY;	/* somebody else has it */
	vTaskDelay(pdMS_TO_TICKS(10));
	const gpio_config_t out = {.pin_bit_mask = 1ULL << PIN_CS | 1ULL << PIN_RST, .mode = GPIO_MODE_OUTPUT}, in = {.pin_bit_mask = 1ULL << PIN_BUSY | 1ULL << PIN_DIO1, .mode = GPIO_MODE_INPUT};
	gpio_set_level(PIN_CS, 1), gpio_set_level(PIN_RST, 1);
	gpio_config(&out), gpio_config(&in);
	gpio_set_level(PIN_CS, 1), gpio_set_level(PIN_RST, 1);
	const spi_bus_config_t bus = {.mosi_io_num = PIN_MOSI, .miso_io_num = PIN_MISO, .sclk_io_num = PIN_SCK, .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096};
	const esp_err_t e = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
	if (e != ESP_OK && e != ESP_ERR_INVALID_STATE /* the SD card has it running */) return -EIO;
	if (!take()) return -EBUSY;
	if (dev) spi_bus_remove_device(dev), dev = NULL;
	const spi_device_interface_config_t d = {.clock_speed_hz = spi_hz, .mode = 0, .spics_io_num = -1, .queue_size = 1};
	int rc = spi_bus_add_device(SPI3_HOST, &d, &dev) == ESP_OK ? 0 : -EIO;
	if (rc == 0 && !wake()) rc = -ENODEV;
	give();
	return rc;
}

int sub_open(const struct sub_board *b, int spi_hz)
{
	board = b;
	const int rc = open(spi_hz);
	if (rc != 0) sub_close();
	return rc;
}

void sub_close(void)
{
	if (dev && take()) {
		(void)CMD(C_STANDBY, 0), (void)CMD(C_SLEEP, 0);
		spi_bus_remove_device(dev), dev = NULL;
		give();
	}
	heap_caps_free(tx), heap_caps_free(rx), tx = rx = NULL;
	if (powered) board->power(false), powered = false;
}

int sub_version(char s[17])
{
	if (!dev || !take()) return -EBUSY;
	const uint8_t *v = reg_read(R_VERSION, 16);
	if (v) memcpy(s, v, 16);
	s[16] = 0;
	const uint8_t *e = answer(C_ERRORS, 2);
	const int rc = e ? e[0] << 8 | e[1] : -EIO;
	give();
	return rc;
}

static bool tune(uint32_t hz, enum sub_bw bw, uint32_t br, uint32_t fdev)
{
	const uint32_t f = (uint32_t)(((uint64_t)hz << 25) / XTAL), b = 32U * XTAL / br, d = (uint32_t)(((uint64_t)fdev << 25) / XTAL);
	const int image = (int)(hz / 4000000U);
	if (!CMD(C_STANDBY, 1)) return false;
	if (image < image_of || image >= image_of + 7) {	/* 28 MHz at a time, as wide as the data sheet's bands */
		if (!CMD(C_IMAGE, (uint8_t)image, (uint8_t)(image + 7)) || !ready(50000)) return false;
		image_of = image;
	}
	return CMD(C_FREQ, (uint8_t)(f >> 24), (uint8_t)(f >> 16), (uint8_t)(f >> 8), (uint8_t)f) &&
	       CMD(C_MODULATION, (uint8_t)(b >> 16), (uint8_t)(b >> 8), (uint8_t)b, 0x08 /* BT 0.3 */, (uint8_t)bw, (uint8_t)(d >> 16), (uint8_t)(d >> 8), (uint8_t)d);
}

/* The chip divides 32 x 32 MHz by a whole number for the bit rate, and makes a step of a 16-bit counter at 32 MHz of that. */
double sub_rate(uint32_t br) { return (double)(65536U * 32U / (32U * XTAL / br)) * XTAL / 65536; }

int sub_tune(uint32_t hz, enum sub_bw bw, uint32_t br, uint32_t fdev)
{
	if (!dev || !take()) return -EBUSY;
	const bool ok = tune(hz, bw, br, fdev) && CMD(C_RX, 0xFF, 0xFF, 0xFF);
	give();
	return ok ? 0 : -EIO;
}

int sub_rssi_x2(void)
{
	if (!dev || !take()) return 0;
	const uint8_t *a = answer(C_RSSI, 1);
	const int v = a ? -(int)a[0] : 0;
	give();
	return v;
}

int sub_peek(uint16_t at, uint8_t *to, int n)
{
	if (!dev || !take()) return -EBUSY;
	const uint8_t *v = reg_read(at, (size_t)n);
	if (v) memcpy(to, v, (size_t)n);
	give();
	return v ? 0 : -EIO;
}

int sub_poke(uint16_t at, uint8_t v)
{
	if (!dev || !take()) return -EBUSY;
	const bool ok = reg_write(at, &v, 1);
	give();
	return ok ? 0 : -EIO;
}

/* How far the chip has written. The byte counts on while it is read, and a value caught in the middle of that is any value: two in a row must
 * agree but for a step. -1: the bus is broken. */
static int pointer(void)
{
	int was = -1;
	for (int i = 0; i < 8; i++) {
		const uint8_t *const p = reg_read(R_POINTER, 1);
		if (!p) return -1;
		if (was >= 0 && (uint8_t)(*p - was) <= 4) return *p;	/* 25 us between them: 3.4 bytes */
		was = *p;
	}
	return was;
}

static void tick(void *task) { xTaskNotifyGive((TaskHandle_t)task); }

int sub_stream(struct sub_stream *s)
{
	enum { stuck_us = 20000, every_us = 500 };	/* the chip's memory is full after 1.9 ms at 1.08 Mbit/s */
	int rc = -EIO;
	esp_timer_handle_t timer;
	const esp_timer_create_args_t args = {.callback = tick, .arg = xTaskGetCurrentTaskHandle(), .name = "sub"};
	s->have = s->logged = s->polls = s->most_new = s->most_us = s->irq = 0;
	if (!dev) return -EBUSY;
	if (esp_timer_create(&args, &timer) != ESP_OK) return -ENOMEM;
	if (!take()) { esp_timer_delete(timer); return -EBUSY; }
	if (CMD(C_STANDBY, 1) && CMD(C_PACKET, 0, 8, 0 /* no preamble wanted */, s->sync_bits, 0, 0 /* fixed length */, 0xFF, 1 /* no CRC */, 0 /* no whitening */) && reg_write(R_SYNC, s->sync, 8) &&
	    CMD(C_IRQ, 0, IRQ_RX_DONE | IRQ_SYNC, 0, IRQ_SYNC, 0, 0, 0, 0) && CMD(C_IRQ_CLEAR, 0xFF, 0xFF) && CMD(C_RX, 0xFF, 0xFF, 0xFF)) {
		const int64_t give_up = esp_timer_get_time() + 1000LL * s->wait_ms;
		uint8_t at = 0;
		rc = 0;
		while (!gpio_get_level(PIN_DIO1)) {
			if (esp_timer_get_time() > give_up) { rc = -ETIMEDOUT; break; }
			if (s->poked && s->poked()) { rc = 1; break; }
			vTaskDelay(1);
		}
		s->t0_us = esp_timer_get_time();
		int64_t moved = s->t0_us;
		(void)ulTaskNotifyTake(pdTRUE, 0);
		esp_timer_start_periodic(timer, every_us);
		while (rc == 0 && s->have < s->want) {
			const int64_t t = esp_timer_get_time();
			const int p = pointer();
			if (p < 0) { rc = -EIO; break; }
			const uint8_t now = (uint8_t)p, ahead = (uint8_t)(now - 1);
			uint32_t n = (uint8_t)(now - at);
			if (n) moved = t;
			else if (t - moved > stuck_us) { rc = -ETIMEDOUT; break; }
			if (!reg_write(R_LENGTH, &ahead, 1)) { rc = -EIO; break; }
			if (n > s->most_new) s->most_new = n;
			if (s->log && s->logged < s->log_max) s->log[s->logged++] = (struct sub_poll){(uint32_t)(t - s->t0_us), s->have + n};
			if (n > s->want - s->have) n = s->want - s->have;
			for (uint32_t m; n; n -= m) {	/* up to the end of the chip's memory, then from its start */
				m = 256U - at < n ? 256U - at : n;
				memset(tx, 0, 4), tx[0] = C_BUF_READ, tx[1] = at;
				if (!transfer((m + 3 + 3) & ~3U, true)) { rc = -EIO; break; }
				memcpy(s->out + s->have, rx + 3, m);
				s->have += m, at = (uint8_t)(at + m);
			}
			const uint8_t *i = answer(C_IRQ_GET, 2);
			s->irq = i ? (uint32_t)(i[0] << 8 | i[1]) : 0xFFFF;
			if (s->irq & IRQ_RX_DONE) rc = -EIO;
			const uint32_t took = (uint32_t)(esp_timer_get_time() - t);
			if (took > s->most_us) s->most_us = took;
			s->polls++;
			if (s->poked && s->poked()) rc = 1;
			if (rc == 0) (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3));
		}
		esp_timer_stop(timer);
		(void)CMD(C_STANDBY, 1);
	}
	give();
	esp_timer_delete(timer);
	(void)ulTaskNotifyTake(pdTRUE, 0);
	return rc;
}

int sub_xtal(uint8_t *bits, uint32_t nbytes, int32_t *ppb)
{
	enum { rate = 600000, polls = 4000 };
	struct sub_stream s = {.out = bits, .want = nbytes, .wait_ms = 100, .sync = {0xFF}, .sync_bits = 5, .log_max = polls};
	s.log = heap_caps_malloc(polls * sizeof(*s.log), MALLOC_CAP_SPIRAM);
	if (!s.log) return -ENOMEM;
	int rc = sub_tune(900000000, SUB_BW_467K, rate, 100000);
	if (rc == 0) rc = sub_stream(&s);
	/* bytes = a + b us, a straight line; looks that came late (> 1.5 bytes off it) are left out the second time. */
	const double want = sub_rate(rate) / 8e6;
	double a = 0, b = want;
	uint32_t n = 0;
	for (int round = 0; round < 3 && rc == 0; round++) {
		double x = 0, y = 0, xx = 0, xy = 0;
		n = 0;
		for (uint32_t i = 0; i < s.logged; i++) {
			const double t = s.log[i].us, d = s.log[i].bytes - want * t;	/* what is left is small: no digits lost */
			if (round && fabs(d - (a + (b - want) * t)) > 1.5) continue;
			n++, x += t, y += d, xx += t * t, xy += t * d;
		}
		if (n < 100 || n < s.logged / 2) { rc = -EIO; break; }
		b = want + (xy - x * y / n) / (xx - x * x / n), a = (y - (b - want) * x) / n;
	}
	if (rc == 0) *ppb = (int32_t)lrint((want / b - 1) * 1e9);
	heap_caps_free(s.log);
	return rc;
}
