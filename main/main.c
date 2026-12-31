/*
 * HoloCubic-style holographic effect player for the Waveshare
 * ESP32-S3-Touch-AMOLED-1.8 V2.
 *
 * The board lies flat, screen up, with a 50:50 beam-splitter cube on
 * the glass. Only the prism window (see fx.h) is drawn, on pure black;
 * everything outside it is cleared once at boot and never touched
 * again. The prism optics flip the image vertically (bench-verified:
 * the 45-degree coating turns screen depth into height), so the panel
 * is hardware-mirrored in Y only -- never X.
 *
 * Board bring-up mirrors the verified Muse port for this board
 * (board_waveshare_s3_18.c): Waveshare BSP 2.0.3 for the CO5300 panel,
 * TCA9554 expander reset pulse, AXP2101 rails trimmed to DCDC1+ALDO1,
 * panel X gap 16 set explicitly, CST820 touch read directly over I2C.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_io_expander.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "fx.h"
#include "badapple.h"
#include "cyber.h"
#include "lyric.h"
#include "mp3_player.h"
#include "pocket_lyric.h"
#include "super8.h"

static const char *TAG = "holocubic-fx";

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_panel_io;

/* ---------------- AXP2101: rails + battery gauge ----------------
 * Rail setup follows xiaozhi's Pmic init for this board. The gauge
 * registers and read logic are copied from the Muse port's muse_pmu.c,
 * verified on this same board: 0xA4 = state of charge, 0x34/0x35 =
 * battery voltage (1 mV per count), ADC channel enabled via 0x30 bit0.
 * The device handle is kept (not removed) for runtime battery reads. */

#define AXP2101_ADDR 0x34
#define AXP_REG_STATUS1 0x00     /* bit5 VBUS present, bit3 battery present */
#define AXP_REG_STATUS2 0x01     /* bits[6:5] == 01: charging */
#define AXP_REG_ADC_ENABLE 0x30  /* bit0 = battery voltage channel */
#define AXP_REG_VBAT_H 0x34      /* bits[4:0]; with 0x35 gives mV */
#define AXP_REG_VBAT_L 0x35
#define AXP_REG_BAT_PERCENT 0xA4

static i2c_master_dev_handle_t s_pmic_dev;

static void axp_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    if (i2c_master_transmit(dev, buf, sizeof(buf), 100) != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 write 0x%02x failed", reg);
    }
}

static esp_err_t axp_read(uint8_t reg, uint8_t *val)
{
    if (!s_pmic_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_pmic_dev, &reg, 1, val, 1, 100);
}

static void pmic_init(void)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP2101_ADDR,
        .scl_speed_hz = 400 * 1000,
    };
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &s_pmic_dev) != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not added; rails left at defaults");
        s_pmic_dev = NULL;
        return;
    }
    axp_write(s_pmic_dev, 0x80, 0x01); /* enable only DCDC1 */
    axp_write(s_pmic_dev, 0x90, 0x00); /* all LDOs off ... */
    axp_write(s_pmic_dev, 0x91, 0x00);
    axp_write(s_pmic_dev, 0x82, (3300 - 1500) / 100); /* DCDC1 = 3.3 V */
    axp_write(s_pmic_dev, 0x92, (3300 - 500) / 100);  /* ALDO1 = 3.3 V */
    axp_write(s_pmic_dev, 0x90, 0x01);                /* ... except ALDO1 */
    /* Battery voltage ADC on, or 0x34/0x35 stay frozen (muse_pmu.c
     * does the same read-modify-write). */
    uint8_t v;
    if (axp_read(AXP_REG_ADC_ENABLE, &v) == ESP_OK) {
        axp_write(s_pmic_dev, AXP_REG_ADC_ENABLE, v | 0x01);
    }
}

typedef struct {
    int pct; /* 0..100, -1 = no battery / unreadable */
    int mv;  /* battery voltage in mV, 0 = unknown */
    bool present;
    bool usb;
    bool charging;
    uint8_t raw_s1;
    uint8_t raw_s2;
} battery_info_t;

/* Follows muse_pmu_read_power(). Returns false only when the PMIC
 * did not answer at all; with no battery fitted, pct stays -1. */
static bool battery_read(battery_info_t *out)
{
    uint8_t s1, s2, pct, hi, lo;
    out->pct = -1;
    out->mv = 0;
    out->present = false;
    out->usb = false;
    out->charging = false;
    if (axp_read(AXP_REG_STATUS1, &s1) != ESP_OK ||
        axp_read(AXP_REG_STATUS2, &s2) != ESP_OK) {
        return false;
    }
    out->usb = s1 & (1u << 5);
    out->present = s1 & (1u << 3);
    out->charging = out->present && (((s2 >> 5) & 0x3) == 0x1);
    out->raw_s1 = s1;
    out->raw_s2 = s2;
    if (out->present) {
        if (axp_read(AXP_REG_BAT_PERCENT, &pct) == ESP_OK && pct <= 100) {
            out->pct = pct;
        }
        if (axp_read(AXP_REG_VBAT_H, &hi) == ESP_OK &&
            axp_read(AXP_REG_VBAT_L, &lo) == ESP_OK) {
            out->mv = ((hi & 0x1F) << 8) | lo;
        }
    }
    return true;
}

/* ------------- battery forensics in NVS -------------
 * The gauge reading is saved once a minute so the next boot can tell
 * from the log whether an unexpected power loss (the auto-screen-off
 * seen on the bench) was simply a flat battery. NVS trouble must
 * never stop the player, so every failure here only logs. */

#define BATT_NVS_NS "batt"
#define BATT_NVS_KEY "last"
#define BATT_NVS_KEY_BATT "lastbat"
#define BATT_REC_MAGIC 0x42415432u /* "BAT2" */

typedef struct {
    uint32_t magic;
    int16_t pct;
    uint16_t mv;
    uint8_t raw_s1;
    uint8_t raw_s2;
} batt_rec_t;

static bool s_nvs_ok;

static void batt_log_print_rec(nvs_handle_t h, const char *key, const char *label)
{
    batt_rec_t rec;
    size_t len = sizeof(rec);
    esp_err_t err = nvs_get_blob(h, key, &rec, &len);
    if (err == ESP_OK && len == sizeof(rec) && rec.magic == BATT_REC_MAGIC) {
        unsigned dir = (rec.raw_s2 >> 5) & 0x3;
        ESP_LOGI(TAG, "%s: %d%% (%.2fV) [s1=0x%02x s2=0x%02x dir=%u usb=%d chg=%d]",
                 label, rec.pct, rec.mv / 1000.0, rec.raw_s1, rec.raw_s2, dir,
                 !!(rec.raw_s1 & (1u << 5)),
                 (int)((rec.raw_s1 & (1u << 3)) && dir == 1));
    } else {
        ESP_LOGI(TAG, "%s: none", label);
    }
}

static void batt_log_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase (%s); reinitialising", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS init failed (%s); battery log disabled", esp_err_to_name(err));
        return;
    }
    s_nvs_ok = true;
    nvs_handle_t h;
    if (nvs_open(BATT_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no previous battery record");
        return;
    }
    batt_log_print_rec(h, BATT_NVS_KEY, "last recorded battery before power loss");
    batt_log_print_rec(h, BATT_NVS_KEY_BATT, "last on-battery record");
    nvs_close(h);
}

static void batt_log_save(const battery_info_t *b)
{
    if (!s_nvs_ok || b->pct < 0) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(BATT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    batt_rec_t rec = {
        .magic = BATT_REC_MAGIC,
        .pct = (int16_t)b->pct,
        .mv = (uint16_t)b->mv,
        .raw_s1 = b->raw_s1,
        .raw_s2 = b->raw_s2,
    };
    if (nvs_set_blob(h, BATT_NVS_KEY, &rec, sizeof(rec)) == ESP_OK) {
        if (!b->usb) {
            /* Dedicated slot: plugged-in saves never overwrite it, so
             * the most recent on-battery reading survives replugging. */
            nvs_set_blob(h, BATT_NVS_KEY_BATT, &rec, sizeof(rec));
        }
        nvs_commit(h);
    }
    nvs_close(h);
}

/* ------------- TCA9554 reset pulse for panel / touch / codec --------------- */

static void expander_reset_pulse(void)
{
    const uint32_t pins = IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1 |
                          IO_EXPANDER_PIN_NUM_2;
    esp_io_expander_handle_t ex = bsp_io_expander_init();
    if (!ex) {
        ESP_LOGW(TAG, "no IO expander; reset pulse skipped");
        return;
    }
    if (esp_io_expander_set_dir(ex, pins, IO_EXPANDER_OUTPUT) != ESP_OK ||
        esp_io_expander_set_level(ex, pins, 1) != ESP_OK) {
        ESP_LOGW(TAG, "IO expander reset setup failed");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_io_expander_set_level(ex, pins, 0);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_io_expander_set_level(ex, pins, 1);
}

/* ---------------- volume (Bad Apple music) ---------------- */

#define CFG_NVS_NS "cfg"

static void volume_load(void)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t v;
    if (nvs_get_i32(h, "vol", &v) == ESP_OK) {
        ba_volume_set((int)v);
        ESP_LOGI(TAG, "volume loaded %d", (int)v);
    }
    nvs_close(h);
}

static void volume_save(void)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_i32(h, "vol", ba_volume_get()) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

/* Ten-segment volume indicator, shown briefly after a change. The
 * range variant lets the strip-rendered lyric mode paint it into each
 * DMA strip instead of a full-window framebuffer. */
static void vol_osd_draw_range(uint16_t *fb, int y0, int y1)
{
    const int segs = 10, sw = 16, sh = 14, gap = 4;
    const int total = segs * sw + (segs - 1) * gap;
    const int x0 = (WIN_W - total) / 2;
    const int oy = WIN_H - 36;
    if (y1 <= oy || y0 >= oy + sh) return;
    const int filled = (ba_volume_get() + 5) / 10;
    const uint16_t on = fx_rgb565(0, 235, 255);
    const uint16_t off = fx_rgb565(48, 48, 48);
    for (int s = 0; s < segs; s++) {
        const uint16_t col = s < filled ? on : off;
        for (int y = oy < y0 ? y0 : oy; y < (oy + sh < y1 ? oy + sh : y1); y++) {
            uint16_t *row = fb + (size_t)(y - y0) * WIN_W + x0 + s * (sw + gap);
            for (int x = 0; x < sw; x++) {
                row[x] = col;
            }
        }
    }
}

static void vol_osd_draw(uint16_t *fb)
{
    vol_osd_draw_range(fb, 0, WIN_H);
}

/* ---------------- CST820 touch, read directly (Muse v4 approach) ----------- */

#define TP_ADDR 0x15
#define TP_REG_POINTS 0x02
#define TP_REG_CHIP_ID 0xA7
#define TP_CHIP_ID_CST820 0xB7
#define TP_REG_NO_AUTO_SLEEP 0xFE
#define TP_KEEP_AWAKE_MS 5000

static i2c_master_dev_handle_t s_tp_dev;
static uint8_t s_tp_chip_id;
static int64_t s_tp_last_awake_us;

static void tp_keep_awake(bool force)
{
    int64_t now = esp_timer_get_time();
    if (!force && now - s_tp_last_awake_us < (int64_t)TP_KEEP_AWAKE_MS * 1000) {
        return;
    }
    s_tp_last_awake_us = now;
    const uint8_t cmd[2] = {TP_REG_NO_AUTO_SLEEP, 0x01};
    if (i2c_master_transmit(s_tp_dev, cmd, sizeof(cmd), 50) != ESP_OK) {
        ESP_LOGW(TAG, "touch not answering");
    }
}

static void touch_init(void)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TP_ADDR,
        .scl_speed_hz = 400 * 1000,
    };
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &s_tp_dev) != ESP_OK) {
        ESP_LOGW(TAG, "touch device add failed; BOOT key only");
        s_tp_dev = NULL;
        return;
    }
    uint8_t reg = TP_REG_CHIP_ID;
    if (i2c_master_transmit_receive(s_tp_dev, &reg, 1, &s_tp_chip_id, 1, 50) == ESP_OK) {
        ESP_LOGI(TAG, "touch chip id 0x%02x%s", s_tp_chip_id,
                 s_tp_chip_id == TP_CHIP_ID_CST820 ? " (CST820)" : "");
    } else {
        ESP_LOGW(TAG, "touch chip id unreadable");
    }
    tp_keep_awake(true);
}

/* True while exactly one finger is down; on success the corrected
 * coordinates are stored in *out_x / *out_y (panel space). The
 * correction is the way the Muse port does it (CST820 stretches Y;
 * see fx notes). */
static bool touch_pressed(int *out_x, int *out_y)
{
    if (!s_tp_dev) {
        return false;
    }
    uint8_t reg = TP_REG_POINTS;
    uint8_t b[5];
    if (i2c_master_transmit_receive(s_tp_dev, &reg, 1, b, sizeof(b), 50) != ESP_OK ||
        (b[0] & 0x0F) != 1) {
        tp_keep_awake(false);
        return false;
    }
    int x = (b[1] & 0x0F) << 8 | b[2];
    int y = (b[3] & 0x0F) << 8 | b[4];
    if (s_tp_chip_id == TP_CHIP_ID_CST820) {
        y = (y + 15) * 7 / 8;
    }
    *out_x = x;
    *out_y = y;
    ESP_LOGD(TAG, "touch at %d,%d", x, y);
    return true;
}

/* ---------------- display ---------------- */

/* Dirty-strip tracking: unchanged 40-row strips are not re-sent over
 * QSPI. Cuts DMA work and stops us hammering GRAM on static/black
 * bands (review P0). Forced re-send after any panel clear or mode
 * switch. */
static uint32_t s_strip_hash[9];
static bool s_strip_dirty_all = true;

static void panel_clear(void);

static void display_init(void)
{
    s_strip_dirty_all = true;
    const bsp_display_config_t cfg = {
        /* Widest strip either renderer submits. The native
         * display_flush strips are WIN_W wide, but the PocketJS adapter
         * always sends full-panel-width rows (PANEL_W x STRIP_ROWS in
         * pocket_lyric.c). Sizing this off WIN_W alone made every staged
         * transfer fail the moment the prism window became narrower than
         * the panel. */
        .max_transfer_sz = PANEL_W * 40 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(bsp_display_new(&cfg, &s_panel, &s_panel_io));

    /* Visible window starts 16 columns into the panel GRAM. The BSP
     * sets this only as a side effect of its touch probing, which this
     * firmware does not use -- set it explicitly or the image shifts
     * left and unwritten GRAM shows as a green strip on the right. */
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel, 16, 0));

    /* Prism optics flip vertically only (bench-verified). */
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, false, true));

    ESP_ERROR_CHECK(bsp_display_brightness_set(70));   /* AMOLED overexposure / prism flare */

    panel_clear();
}

/* Clear the whole panel to black. At boot, and on mode switches
 * where the incoming renderer only repaints its own window. */
static void panel_clear(void)
{
    uint16_t *strip = heap_caps_calloc(PANEL_W * 16, sizeof(uint16_t),
                                       MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!strip) {
        return;
    }
    for (int y = 0; y < PANEL_H; y += 16) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, y, PANEL_W, y + 16, strip);
    }
    /* Barrier: draw_bitmap only queues; freeing before the DMA
     * drains hands live transfer storage back to the heap. */
    esp_lcd_panel_io_tx_param(s_panel_io, -1, NULL, 0);
    free(strip);
}

/* Flush the PSRAM framebuffer to the panel through internal-SRAM
 * strips. Streaming a full frame straight out of PSRAM starves the
 * QSPI DMA (the CPU is writing the other PSRAM buffer at the same
 * time): the first frame lands, then "DMA TX underflow detected"
 * kills a transaction and the panel IO wedges -- every later
 * draw_bitmap fails in tx_param's recycle step and the image freezes
 * (bench log, 2026-12-03). Internal SRAM strips -- the same pattern
 * the boot clear above uses -- keep the DMA fed. Two strips
 * alternate; the driver drains the previous transfer before issuing
 * the next strip's window commands, so a strip is never rewritten
 * while its DMA is still in flight. */
#define STRIP_LINES 40
/* Half-window internal DMA buffer. The field diagnostic (static
 * pattern, seam markers intact, no rainbow rows) proved the moving
 * rainbow line is a tear: the CO5300 scans GRAM while we write, and
 * nine 40-row transactions spread the write front over ~40 ms so it
 * crosses the scan front every update frame. Two 161-row transactions
 * of ~2.5 ms shrink that exposure ~8x; the buffer is reused only
 * after the controller signals transaction done. */
/* display_flush (modes 1/2) keeps its own small strip pair. */
static uint16_t *s_strip[2];

static void display_flush(const uint16_t *fb)
{
    int cur = 0;
    for (int y = 0; y < WIN_H; y += STRIP_LINES) {
        int rows = WIN_H - y < STRIP_LINES ? WIN_H - y : STRIP_LINES;
        /* The CO5300 expects RGB565 big-endian on the wire (the
         * Arduino_GFX path in 1x1-flappy writes the high byte first;
         * LVGL swaps too). draw_bitmap sends the buffer as stored,
         * so swap each pixel while copying into the strip buffer —
         * without this every color renders byte-swapped (gray comes
         * out green, charging green comes out pink-red). */
        const uint16_t *src = fb + (size_t)y * WIN_W;
        uint16_t *dst = s_strip[cur];
        size_t n = (size_t)rows * WIN_W;
        for (size_t i = 0; i < n; i++) {
            dst[i] = __builtin_bswap16(src[i]);
        }
        esp_err_t err = esp_lcd_panel_draw_bitmap(
            s_panel, WIN_X0, WIN_Y0 + y, WIN_X0 + WIN_W, WIN_Y0 + y + rows,
            s_strip[cur]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "flush strip y=%d: %s", y, esp_err_to_name(err));
        }
        cur ^= 1;
    }
}

/* ---------------- 5x7 dot-matrix text ----------------
 * Only the glyphs the battery screens need: digits, %, '.', V, U, S,
 * B. Rows run top to bottom, bit4 = leftmost pixel. Text is drawn in
 * framebuffer space, so it passes through the same panel Y mirror as
 * the effects and reads correctly in the prism. Solid overwrite, not
 * additive: a splash screen should read crisply, not glow. */

typedef struct {
    char ch;
    uint8_t rows[7];
} glyph_t;

static const glyph_t GLYPHS[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
};

static const uint8_t *glyph_rows(char ch)
{
    for (size_t i = 0; i < sizeof(GLYPHS) / sizeof(GLYPHS[0]); i++) {
        if (GLYPHS[i].ch == ch) {
            return GLYPHS[i].rows;
        }
    }
    return NULL;
}

static void draw_block(uint16_t *fb, int x, int y, int size, uint16_t c)
{
    for (int dy = 0; dy < size; dy++) {
        for (int dx = 0; dx < size; dx++) {
            fx_px(fb, x + dx, y + dy, c);
        }
    }
}

/* Each glyph cell is 6 units wide (5 px glyph + 1 spacing). */
static int text_width(const char *s, int scale)
{
    size_t n = strlen(s);
    return n ? (int)n * 6 * scale - scale : 0;
}

static void draw_text(uint16_t *fb, int x, int y, int scale, uint16_t c, const char *s)
{
    for (; *s; s++) {
        const uint8_t *g = glyph_rows(*s);
        if (g) {
            for (int r = 0; r < 7; r++) {
                for (int col = 0; col < 5; col++) {
                    if (g[r] & (0x10 >> col)) {
                        draw_block(fb, x + col * scale, y + r * scale, scale, c);
                    }
                }
            }
        }
        x += 6 * scale;
    }
}

static void draw_text_centered(uint16_t *fb, int y, int scale, uint16_t c, const char *s)
{
    draw_text(fb, (WIN_W - text_width(s, scale)) / 2, y, scale, c, s);
}

/* Boot self-check: battery state big in the prism window, held 3 s
 * before the effect rotation starts. No battery (USB-only power)
 * shows "USB" instead of a percentage. */
static void boot_battery_screen(uint16_t *fb, const battery_info_t *b)
{
    fx_clear(fb);
    char buf[16];
    if (b->pct >= 0) {
        snprintf(buf, sizeof(buf), "%d%%", b->pct);
        draw_text_centered(fb, WIN_H / 2 - 60, 8, fx_rgb565(235, 235, 235), buf);
        if (b->mv > 0) {
            snprintf(buf, sizeof(buf), "%.2fV", b->mv / 1000.0);
            draw_text_centered(fb, WIN_H / 2 + 18, 3, fx_rgb565(150, 150, 150), buf);
        }
    } else {
        draw_text_centered(fb, WIN_H / 2 - 60, 8, fx_rgb565(235, 235, 235), "USB");
    }
    display_flush(fb);
    vTaskDelay(pdMS_TO_TICKS(3000));
}

/* Corner battery icon, overlaid on the finished effect frame before
 * flush: 34x16 line frame + nub, up to 4 cells inside, plain
 * overwrite. Red under 20%, green while charging, dim grey otherwise
 * so it never steals the show. Not drawn when there is no battery. */
static void battery_icon_draw(uint16_t *fb, const battery_info_t *b)
{
    if (b->pct < 0) {
        return;
    }
    uint16_t c;
    if (b->usb && b->charging) {
        c = fx_rgb565(48, 220, 90);
    } else if (b->pct < 20) {
        c = fx_rgb565(255, 48, 48);
    } else {
        c = fx_rgb565(105, 105, 105);
    }
    const int x0 = WIN_W - 6 - 39; /* frame 34 + gap 2 + nub 3 */
    const int y0 = 8;
    for (int x = x0; x < x0 + 34; x++) {
        fx_px(fb, x, y0, c);
        fx_px(fb, x, y0 + 15, c);
    }
    for (int y = y0; y < y0 + 16; y++) {
        fx_px(fb, x0, y, c);
        fx_px(fb, x0 + 33, y, c);
    }
    for (int y = y0 + 5; y < y0 + 11; y++) {
        for (int x = x0 + 36; x < x0 + 39; x++) {
            fx_px(fb, x, y, c);
        }
    }
    int cells = (b->pct * 4 + 99) / 100; /* 1-25 -> 1 ... 76-100 -> 4 */
    if (cells > 4) {
        cells = 4;
    }
    for (int i = 0; i < cells; i++) {
        int cx0 = x0 + 2 + i * 8; /* 6 px cell + 2 px gap */
        for (int y = y0 + 2; y < y0 + 14; y++) {
            for (int x = cx0; x < cx0 + 6; x++) {
                fx_px(fb, x, y, c);
            }
        }
    }
}

/* ---------------- main loop ---------------- */

static int s_fx_index;
static int64_t s_fx_start_us;

static void fx_switch(int index, uint16_t *fb)
{
    s_fx_index = ((index % FX_COUNT) + FX_COUNT) % FX_COUNT;
    fx_clear(fb);
    FX_LIST[s_fx_index].init();
    s_fx_start_us = esp_timer_get_time();
    ESP_LOGI(TAG, "effect %d/%d: %s", s_fx_index + 1, FX_COUNT, FX_LIST[s_fx_index].name);
}

static void *cyber_dram_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "cyber canvas dram alloc %u -> %p (free int=%u)", (unsigned)n, p,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return p;
}

void app_main(void)
{
    ESP_ERROR_CHECK(bsp_i2c_init());
    expander_reset_pulse();
    pmic_init();
    batt_log_init();

    /* v8.16: lyric mode is the Super 8 film engine (main/super8.c) --
     * intro vinyl, film gate with leak/burn/scratches and chunked
     * lyric reveal, VHS tear into a DVD screensaver. See
     * SUPER8-v8.16.md. */
    ESP_LOGI(TAG, "holocubic-fx v8.16");
    battery_info_t batt;
    battery_read(&batt);
    if (batt.pct >= 0) {
        ESP_LOGI(TAG, "battery now: %d%% (%.2fV)%s [s1=0x%02x s2=0x%02x dir=%u]",
                 batt.pct, batt.mv / 1000.0,
                 batt.charging ? ", charging" : "",
                 batt.raw_s1, batt.raw_s2, (batt.raw_s2 >> 5) & 0x3);
    } else {
        ESP_LOGI(TAG, "battery now: none detected (usb %s)",
                 batt.usb ? "present" : "absent");
    }

    display_init();
    touch_init();

    gpio_config_t boot_cfg = {
        .pin_bit_mask = 1ULL << GPIO_NUM_0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&boot_cfg));

    fx_common_init();

    uint16_t *fb[2];
    for (int i = 0; i < 2; i++) {
        fb[i] = heap_caps_aligned_alloc(64, WIN_W * WIN_H * sizeof(uint16_t),
                                        MALLOC_CAP_SPIRAM);
        ESP_ERROR_CHECK(fb[i] ? ESP_OK : ESP_ERR_NO_MEM);
        fx_clear(fb[i]);
    }
    /* NOTE: no half-window buffer here. A 105 KB internal allocation
     * for the v8.18.7 half-window scheme starved the mp3 decoder task
     * creation (internal heap 114 KB -> 43 KB) and silenced lyric mode;
     * v8.18.10 returned to 41-row strips, so the buffer had no user. */
    for (int i = 0; i < 2; i++) {
        s_strip[i] = heap_caps_malloc(WIN_W * (STRIP_LINES + 2) * sizeof(uint16_t),
                                      MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        ESP_ERROR_CHECK(s_strip[i] ? ESP_OK : ESP_ERR_NO_MEM);
    }

    int back = 0;
    boot_battery_screen(fb[back], &batt);
    fx_switch(0, fb[back]);

    battery_info_t batt_now = batt;
    int batt_fail_count = 0;
    int64_t last_batt_us = esp_timer_get_time();
    int64_t last_save_us = last_batt_us;

    bool tp_was = false;
    bool boot_was = false;
    int64_t vol_osd_until_us = 0;
    /* 0 = lyric hologram (boot default), 1 = effects, 2 = cyber fireworks.
     * BOOT short press cycles lyric -> effects -> cyber fireworks. */
    cyber_set_dram_alloc(cyber_dram_malloc);
#ifdef HOLO_BOOT_CYBER
    lyric_music_stop();
    cyber_reset(0.0);
#endif
    int64_t ba_start_us = esp_timer_get_time();
#ifdef HOLO_BOOT_CYBER
    int mode = 2;
#else
    int mode = 0;
#endif
    int64_t cyber_last_us = 0;
    float s_cyber_trig_x = 0.5f;
    int s_cyber_trig = 0;
    int64_t lyric_start_us = esp_timer_get_time();
    /* Lyric music is armed before the UI boots and released on the
     * runner's first tick; see lyric_music_start_gated(). */
    bool music_gated = false;
    int64_t music_gate_deadline_us = 0;
    int64_t boot_down_us = 0;
    bool boot_long_fired = false;
    bool batt_manual_on = false;
    int64_t last_us = esp_timer_get_time();
    int64_t fps_window_start = last_us;
    int frames = 0;
    /* Per-frame split of the lyric mode's two halves, averaged over the
     * fps window: super8_frame (render into the PSRAM framebuffer) vs
     * display_flush (byte-swap into DMA strips + QSPI DMA). 11.5 fps on
     * device is 87 ms and this is the measurement that says which half
     * owns it. */
    static int64_t acc_render_us, acc_flush_us;

    volume_load();
    /* Lyric mode is the boot default; its UI is the PocketJS app.
     * If the runtime fails to boot, the native lyric_draw path
     * below still renders the deck. */
    /* Preload the track before the UI starts, so playback touches no
     * flash: an esp_partition_read in the middle of a frame stalls the
     * cache and crackles the speaker. This is an audio-quality fix, not
     * the v8.10 crash fix -- see CRASH-ANALYSIS-v8.11.md. */
    mp3_player_preload();
    /* Arm the player first: the ES8311/I2S bring-up then runs in
     * parallel with whatever the mode-0 renderer needs, instead of
     * landing between "the lyric clock captured zero" and "the first
     * audible sample". The Super 8 engine draws its first frame on the
     * loop's first pass, which is also when the gate releases. */
    lyric_music_start_gated(0.0);
    lyric_start_us = esp_timer_get_time();
    music_gated = true;
    music_gate_deadline_us = lyric_start_us + 8000000;

    while (true) {
        int64_t now = esp_timer_get_time();
        float dt = (now - last_us) / 1e6f;
        last_us = now;
        if (dt > 0.1f) dt = 0.1f;
        if (dt < 0.0f) dt = 0.0f;
        float t = (now - s_fx_start_us) / 1e6f;

        /* Battery: refresh the cached reading every 5 s for the
         * corner icon, persist it every 60 s for power-loss
         * forensics. Both ride the loop; the I2C reads are short. */
        if (now - last_batt_us >= 5000000) {
            battery_info_t fresh;
            if (battery_read(&fresh)) {
                batt_now = fresh;
                batt_fail_count = 0;
            } else if (++batt_fail_count >= 2) {
                /* Never let the icon freeze on a stale reading: after
                 * two failed refreshes the icon hides instead of lying. */
                batt_now.pct = -1;
            }
            last_batt_us = now;
        }
        if (now - last_save_us >= 60000000) {
            batt_log_save(&batt_now);
            last_save_us = now;
        }

        /* Inputs: in lyric mode a tap syncs to the phone playback --
         * centre restarts the deck at 0:00, left/right thirds seek
         * -10 s / +10 s. Touch advances the effect in effects mode
         * and adjusts volume by halves in Bad Apple mode. BOOT short
         * press cycles modes; BOOT long press (>= 1 s) toggles the
         * battery icon override. The icon is otherwise hidden unless
         * the battery is low (< 20%). */
        int tp_x = 0, tp_y = WIN_H;   /* neutral: no y => no volume zone */
        bool tp = false;
        if (mode == 0 && pocket_lyric_running()) {
            /* The PocketJS input source reads touch and seeks the
             * app clock; the same tap arrives here for the music. It
             * carries no y, so the volume zone stays closed there. */
            tp = pocket_lyric_take_tap(&tp_x);
            tp_was = false;
        } else {
            tp = touch_pressed(&tp_x, &tp_y);
        }
        bool advance = tp && !tp_was && mode == 1;
        if (tp && !tp_was && mode == 0 && tp_y < WIN_H / 4) {
            /* Top quarter is the volume zone in lyric mode: left half
             * down, right half up. The lyric synth task polls
             * ba_volume_get() every audio block, so the change is live,
             * and NVS keeps it across reboots. */
            ba_volume_set(ba_volume_get() + (tp_x >= WIN_W / 2 ? 10 : -10));
            vol_osd_until_us = now + 1500000;
            volume_save();
            ESP_LOGI(TAG, "volume %d", ba_volume_get());
        } else if (tp && !tp_was && mode == 0) {
            double pos = (now - lyric_start_us) / 1e6;
            if (tp_x < WIN_W / 3) {
                pos -= 10.0;
            } else if (tp_x > WIN_W * 2 / 3) {
                pos += 10.0;
            } else {
                pos = 0.0;
            }
            if (pos < 0.0) pos = 0.0;
            if (pos >= lyric_duration()) pos = lyric_duration() - 0.1;
            lyric_start_us = now - (int64_t)(pos * 1e6);
            lyric_music_seek(pos);
            ESP_LOGI(TAG, "lyric seek to %.1fs", pos);
        }
        if (tp && !tp_was && mode == 2 && tp_y < WIN_H / 4) {
            ba_volume_set(ba_volume_get() + (tp_x >= WIN_W / 2 ? 10 : -10));
            vol_osd_until_us = now + 1500000;
            volume_save();
            ESP_LOGI(TAG, "volume %d", ba_volume_get());
        } else if (tp && !tp_was && mode == 2) {
            s_cyber_trig = 1;
            s_cyber_trig_x = (float)tp_x / (float)WIN_W;
        }
        tp_was = tp;
        bool boot = gpio_get_level(GPIO_NUM_0) == 0;
        if (boot && !boot_was) {
            boot_down_us = now;
            boot_long_fired = false;
        }
        if (boot && !boot_long_fired && now - boot_down_us >= 1000000) {
            boot_long_fired = true;
            batt_manual_on = !batt_manual_on;
            ESP_LOGI(TAG, "battery icon %s",
                     batt_manual_on ? "forced on" : "auto (low battery only)");
        }
        if (!boot && boot_was && !boot_long_fired) {
            if (mode == 0) {
                panel_clear();
            }
            s_strip_dirty_all = true;
            mode = (mode + 1) % 3;
            if (mode == 2) {
                /* Cyber fireworks mode: stop any lyric audio, run silent. */
                lyric_music_stop();
                ba_music_stop();
                cyber_set_dram_alloc(cyber_dram_malloc);
                cyber_alloc();
                ba_start_us = now;
                cyber_last_us = now;
                cyber_reset(0.0);
                s_strip_dirty_all = true;
                ESP_LOGI(TAG, "mode: cyber fireworks");
            } else {
                ba_music_stop();
                cyber_free();   /* return the 52 KB internal canvas to mp3 */
                if (mode == 0) {
                    panel_clear();
                    lyric_music_start_gated(0.0);
                    lyric_start_us = esp_timer_get_time();
                    music_gated = true;
                    music_gate_deadline_us = lyric_start_us + 8000000;
                    ESP_LOGI(TAG, "mode: lyric");
                } else {
                    lyric_music_stop();
                    back ^= 1;
                    fx_switch(s_fx_index, fb[back]);
                    now = esp_timer_get_time();
                    t = 0.0f;
                    last_us = now;
                    ESP_LOGI(TAG, "mode: effects");
                }
            }
        }
        boot_was = boot;
        if (mode == 1 && (advance || t >= FX_SECONDS_PER_EFFECT)) {
            back ^= 1;
            fx_switch(s_fx_index + 1, fb[back]);
            now = esp_timer_get_time();
            t = 0.0f;
            last_us = now;
        }

        if (mode == 0 && music_gated) {
            /* Release the music on the runner's first tick. That tick's
             * guest frame is where the app captures its wall-clock zero
             * (onFrame runs before after_tick), so card time and audio
             * time start on the same instant. Without a PocketJS UI, or
             * if the first tick never lands, release on the deadline. */
            bool release = !pocket_lyric_running() ||
                           now > music_gate_deadline_us;
            if (!release) {
                pocket_lyric_diag_t gd;
                pocket_lyric_diag(&gd);
                release = gd.ticks >= 1;
            }
            if (release) {
                lyric_music_release();
                music_gated = false;
                lyric_start_us = esp_timer_get_time();
                ESP_LOGI(TAG, "lyric clock zero, music released");
            }
        }

        if (mode == 0 && pocket_lyric_running()) {
            /* PocketJS presents on its runner task; this loop only
             * watches BOOT, taps and the battery. The corner
             * battery icon is native-only for now.
             *
             * The runner reports its own frame timing; xTaskGetHandle()
             * is not called per interval any more. That call suspends
             * the scheduler and walks every task list, and at four times
             * a second it sat right in the middle of the runner's frame
             * budget. The one exception is the single presenter probe
             * below. */
            static int64_t diag_last_us;
            if (now - diag_last_us >= 1000000) {
                diag_last_us = now;
                pocket_lyric_diag_t d;
                pocket_lyric_diag(&d);
                ESP_LOGI(TAG,
                         "diag free int=%u psram=%u hwm main=%u | ticks=%u "
                         "terr=%u status=%d frames=%u skip=%u ferr=%u "
                         "max=%uus",
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                         (unsigned)uxTaskGetStackHighWaterMark(NULL),
                         (unsigned)d.ticks, (unsigned)d.tick_errors,
                         (int)d.last_status, (unsigned)d.frames,
                         (unsigned)d.frames_skipped, (unsigned)d.frame_errors,
                         (unsigned)d.max_frame_us);
                /* One shot, ~3 s in. The v8.12 staged path adds a
                 * presenter task that calls esp_lcd_panel_draw_bitmap on
                 * the adapter's fixed 4 KiB internal stack
                 * (PRESENTER_STACK_BYTES). An overflow there would look
                 * exactly like the noise lines staged mode was meant to
                 * remove, so measure it once instead of trusting it. */
                static bool presenter_probed;
                if (!presenter_probed && d.ticks >= 90) {
                    presenter_probed = true;
                    TaskHandle_t presenter = xTaskGetHandle("pocket_lcd");
                    ESP_LOGI(TAG,
                             "pocket_lcd stack free=%u of 4096%s",
                             presenter
                                 ? (unsigned)uxTaskGetStackHighWaterMark(
                                       presenter)
                                 : 0,
                             presenter ? "" : " (task not found)");
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int64_t render_us = 0, flush_us = 0;
        bool flushed = false;
        static uint32_t lyric_frame;   /* one per visual frame, shared by
                                        * all its strips */
        if (mode == 0) {
            /* Render each DMA strip straight into internal RAM and send
             * it. The profile showed a PSRAM-resident framebuffer costs
             * ~130 cycles per pixel written -- that was the whole render
             * budget. super8_frame_range() writes rows [y, y+rows) into
             * a buffer whose row 0 is y, so this mode has no
             * window-sized framebuffer at all. */
#ifdef HOLO_DIAG
            /* Static diagnostic pattern, written ONCE then never
             * refreshed: any rainbow/garbage row in the photo is a
             * write-seam artifact (its exact row identifies which line
             * of each transaction corrupts), the vertical bars show how
             * much of the right edge the prism optics actually pass. */
            {
                static bool diag_done;
                if (!diag_done) {
                    diag_done = true;
                    ESP_LOGI(TAG, "DIAG BUILD v8.18.6+diag static pattern");
                    for (int y = 0; y < WIN_H; y += STRIP_LINES) {
                        const int y0r = y > 0 ? y - 1 : y;
                        const int y1e = y + STRIP_LINES < WIN_H ? y + STRIP_LINES : WIN_H;
                        uint16_t *strip = s_strip[0];
                        for (int ry = y0r; ry < y1e; ry++) {
                            uint16_t *row = strip + (size_t)(ry - y0r) * WIN_W;
                            int mr = -1;
                            if (ry == 39 || ry == 79 || ry == 119 || ry == 159 ||
                                ry == 199 || ry == 239 || ry == 279 || ry == 319)
                                mr = 0;                    /* seam row   */
                            if (ry == 40 || ry == 80 || ry == 120 || ry == 160 ||
                                ry == 200 || ry == 240 || ry == 280)
                                mr = 1;                    /* row after  */
                            for (int x = 0; x < WIN_W; x++) {
                                int r = 40, g = 40, b = 40;
                                if (mr == 0) { r = 255; g = 255; b = 255; }
                                if (mr == 1) { r = 255; g = 0; b = 255; }
                                const int bars[9][2] = {
                                    {8,12},{64,68},{128,132},{192,196},
                                    {256,260},{288,292},{300,304},{312,316},{318,322} };
                                for (int bi = 0; bi < 9; bi++)
                                    if (x >= bars[bi][0] && x < bars[bi][1]) {
                                        if (bi & 1) { r = 0; g = 255; b = 255; }
                                        else { r = 255; g = 176; b = 0; }
                                    }
                                row[x] = ((uint16_t)(r >> 3) << 11) |
                                         ((uint16_t)(g >> 2) << 5) |
                                         (uint16_t)(b >> 3);
                            }
                        }
                        size_t n = (size_t)(y1e - y0r) * WIN_W;
                        for (size_t i = 0; i + 1 < n; i += 2) {
                            uint32_t v = *(const uint32_t *)(void *)&strip[i];
                            *(uint32_t *)(void *)&strip[i] =
                                ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                        }
                        esp_lcd_panel_draw_bitmap(s_panel, WIN_X0, WIN_Y0 + y0r,
                                                  WIN_X0 + WIN_W, WIN_Y0 + y1e,
                                                  strip);
                    }
                }
                flushed = true;
                const int64_t dtarget = now + 41666;
                int64_t drem = dtarget - esp_timer_get_time();
                if (drem > 2000) vTaskDelay(pdMS_TO_TICKS((uint32_t)(drem / 1000) - 1));
                while (esp_timer_get_time() < dtarget) { }
                now = dtarget;
                frames++;
                continue;
            }
#endif
            double tt = (now - lyric_start_us) / 1e6;
            /* Quasi-static 8 Hz tick: two of three frames at the cap are
             * pixel-identical while the lyric sits still. Skip the whole
             * render+DMA for those: cheaper, and a write that changes
             * nothing cannot tear against the panel scan. */
            const uint32_t f8 = (uint32_t)(tt * 4.0);  /* 4 Hz tick from
                                                        * media time,
                                                        * seek-safe */
            static uint32_t s_last_f8 = 0xFFFFFFFFu;
            const bool quiet = lyric_quiet(tt) && f8 == s_last_f8;
            s_last_f8 = f8;
            int64_t a = esp_timer_get_time();
            if (!quiet) {
                /* De-pin the tear: with no TE pin and no scanline read
                 * on this panel, a 5 ms window write cannot fit the
                 * 4.7 ms the scan spends outside the window, so update
                 * frames can tear. 8 Hz updates phase-locked the tear
                 * to one fixed row ("the line that is always there");
                 * a random release delay randomises the crossing row
                 * per update, turning a permanent line into an
                 * occasional 16 ms flash at a random height. */
                const uint32_t jr = esp_timer_get_time() % 1000;
                const int64_t jtarget = esp_timer_get_time() + (int64_t)jr;
                while (esp_timer_get_time() < jtarget) { }
                /* NOTE: the review's two-pass PSRAM staging (render
                 * all strips into fb[0], then a back-to-back DMA burst)
                 * hangs this QSPI panel io: PSRAM memory cannot be the
                 * DMA source here (hangs regardless of transaction size
                 * or 64 B alignment). Kept the proven internal-RAM
                 * 41-row strip draws; tear exposure is managed by the
                 * 4 Hz quasi-static clock and the random release phase
                 * instead. */
                int cur = 0;
                for (int y = 0; y < WIN_H; y += STRIP_LINES) {
                    const int y1e = y + STRIP_LINES < WIN_H
                                        ? y + STRIP_LINES : WIN_H;
                    const int rows = y1e - y;
                    uint16_t *strip = s_strip[cur];
                    lyric_draw_range(strip, y, y1e, tt, lyric_frame);
                    if (now < vol_osd_until_us)
                        vol_osd_draw_range(strip, y, y1e);
                    const size_t n = (size_t)rows * WIN_W;
                    uint32_t h = 2166136261u;
                    for (size_t i = 0; i + 1 < n; i += 2) {
                        uint32_t v = *(const uint32_t *)(void *)&strip[i];
                        v = ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                        *(uint32_t *)(void *)&strip[i] = v;
                        h = (h ^ v) * 16777619u;
                    }
                    const int si = y / STRIP_LINES;
                    if (s_strip_dirty_all || h != s_strip_hash[si]) {
                        s_strip_hash[si] = h;
                        esp_lcd_panel_draw_bitmap(s_panel, WIN_X0, WIN_Y0 + y,
                                                  WIN_X0 + WIN_W, WIN_Y0 + y1e,
                                                  strip);
                        cur ^= 1;
                    }
                }
                s_strip_dirty_all = false;
            }
            render_us += esp_timer_get_time() - a;
            flushed = true;
            lyric_frame++;
            /* Cap at the top of the brief's 18-24 fps band: the engine
             * now renders faster than the film should run, and the
             * surplus is worth more as power and PSRAM bandwidth (the
             * mp3 decode and the QSPI DMA live on the same bus) than as
             * extra frames nobody asked for. */
            {
                /* 24 fps cap without audio; 20 fps while the decoder
                 * shares a core with the render loop (unpinned decoder
                 * costs ~30 ms/frame when scheduled here, and Core-1
                 * pinning caused PC=0 panics in the field). */
                const int64_t target = now +
                    (lyric_audio_active() ? 50000 : 41666);   /* 20 / 24 fps */
                int64_t rem = target - esp_timer_get_time();
                if (rem > 2000) {
                    vTaskDelay(pdMS_TO_TICKS((uint32_t)(rem / 1000) - 1));
                }
                while (esp_timer_get_time() < target) {
                    /* final sub-tick trim */
                }
                now = target;
            }
        } else if (mode == 1) {
            FX_LIST[s_fx_index].draw(fb[back], t, dt);
        } else {
            double ct = (now - ba_start_us) / 1e6;
            double cdt = (now - cyber_last_us) / 1e6;
            cyber_last_us = now;
            int64_t a = esp_timer_get_time();
            cyber_draw(NULL, ct, cdt, s_cyber_trig_x, s_cyber_trig);
            s_cyber_trig = 0;
            int ccur = 0;
            for (int y = 0; y < WIN_H; y += STRIP_LINES) {
                const int y1e = y + STRIP_LINES < WIN_H ? y + STRIP_LINES : WIN_H;
                uint16_t *strip = s_strip[ccur];
                cyber_blit_strip_ex(strip, y, y1e, 1);   /* already BE swapped */
                if (now < vol_osd_until_us) vol_osd_draw_range(strip, y, y1e);
                esp_lcd_panel_draw_bitmap(s_panel, WIN_X0, WIN_Y0 + y,
                                          WIN_X0 + WIN_W, WIN_Y0 + y1e, strip);
                ccur ^= 1;
            }
            render_us += esp_timer_get_time() - a;
            flushed = true;
        }
        if (!flushed) {
            if (mode == 2 && now < vol_osd_until_us) {
                vol_osd_draw(fb[back]);
            }
            if (batt_manual_on || (batt_now.pct >= 0 && batt_now.pct < 20)) {
                battery_icon_draw(fb[back], &batt_now);
            }
            {
                int64_t a = esp_timer_get_time();
                display_flush(fb[back]);
                flush_us = esp_timer_get_time() - a;
            }
            back ^= 1;
        }

        frames++;
        acc_render_us += render_us;
        acc_flush_us += flush_us;
        if (now - fps_window_start >= 2000000) {
            /* The heap numbers used to live in the PocketJS diag block,
             * which no longer runs now that mode 0 is the native Super 8
             * engine. They matter more here, not less: the engine's blur
             * buffers are ~39 KB of internal BSS and display_flush keeps
             * two DMA strips in internal RAM, so internal headroom is
             * the budget any "fewer, larger strips" change would spend. */
            ESP_LOGI(TAG,
                     "%s: %.1f fps%s%d.%d ms render + %d.%d ms flush | "
                     "int=%u psram=%u",
                     mode == 0 ? "lyric"
                     : mode == 1 ? FX_LIST[s_fx_index].name : "cyber",
                     frames * 1e6 / (double)(now - fps_window_start),
                     mode == 0 ? " = " : "",
                     (int)(acc_render_us / frames / 1000),
                     (int)(acc_render_us / frames / 100) % 10,
                     mode == 0 ? (int)(acc_flush_us / frames / 1000) : 0,
                     mode == 0 ? (int)(acc_flush_us / frames / 100) % 10 : 0,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            if (mode == 0) {
                /* Where the render milliseconds actually go. Averages
                 * over the window and resets; see super8.h. */
                super8_profile_t pf = super8_profile();
                if (pf.frames) {
                    ESP_LOGI(TAG,
                             "render us/frame: base=%u leak=%u burn=%u "
                             "scratch=%u text=%u stage=%u post=%u "
                             "olev=%u odust=%u osweep=%u (n=%u)",
                             (unsigned)pf.base_us, (unsigned)pf.leak_us,
                             (unsigned)pf.burn_us, (unsigned)pf.scratch_us,
                             (unsigned)pf.text_us, (unsigned)pf.stage_us,
                             (unsigned)pf.post_us, (unsigned)pf.olev_us,
                             (unsigned)pf.odust_us, (unsigned)pf.osweep_us,
                             (unsigned)pf.frames);
                }
            }
            frames = 0;
            acc_render_us = 0;
            acc_flush_us = 0;
            fps_window_start = now;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}
