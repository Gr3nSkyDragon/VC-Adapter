/* Licensed under GPLv3 or any later version, as display.c.
 *
 * The ideaspark ESP32 board's 1.9-inch colour screen (UDS_DISPLAY_IDEASPARK19), in place of display.c's OLED: a 170x320
 * ST7789 on SPI, turned to landscape (320x170), with scene.h's 128x64 frame drawn at 2x in the middle of it, in two colours.
 * The same task as display.c's: a priority-1 task on the last core draws the frame every 50 ms and sends it only when it
 * changed (65 KB, ~15 ms at 40 MHz). BOOT (GPIO0) wakes a dimmed or dark screen. The backlight is the dim and the dark: PWM
 * on GPIO32, and the picture stays in RAM.
 *
 * The pins are the board's: CS GPIO15, DC GPIO2, SCK GPIO18, MOSI GPIO23, RST GPIO4, backlight GPIO32 (lit while high). CS
 * and DC are strapping pins, plain outputs once the chip runs. This panel stays black unless CS rises after every command
 * (command()).
 */
#include "display.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "screen.h"

#define CS_GPIO 15
#define DC_GPIO 2
#define SCK_GPIO 18
#define MOSI_GPIO 23
#define RST_GPIO 4
#define BACKLIGHT_GPIO 32
#define BOOT_GPIO 0

#define SPI_HOST_ID SPI3_HOST
#define SPI_HZ 40000000
#define FRAME_MS 50

#define PANEL_W 320
#define PANEL_H 170
#define ROW_OFFSET 35 /* where the 170-row window starts in the controller's 240 rows, with MADCTL's landscape */
#define MADCTL 0x60   /* swap_xy (MV) and mirror_x (MX), RGB */
#define SCALE 2
#define LEFT ((PANEL_W - SCREEN_W * SCALE) / 2)
#define TOP ((PANEL_H - SCREEN_H * SCALE) / 2)

/* RGB565, high byte first on the wire. The panel is inverted (command 0x21), as these IPS modules need. */
#define WIRE(c) ((uint16_t)(((c) << 8) | ((c) >> 8)))
#define DARK WIRE(0x0000)
#define LIT WIRE(0xDF5F)

/* By enum scene_power, of the 13-bit duty at 5 kHz. */
#define DUTY_MAX 8191
static const uint32_t kBacklight[] = {DUTY_MAX * 95 / 100, DUTY_MAX * 12 / 100, 0};

/* Static: the screen is this build's only one, and the pixels go out by DMA, which wants internal RAM. */
static spi_device_handle_t s_spi;
static uint16_t s_row[SCREEN_W * SCALE * SCALE]; /* SCALE panel rows of the frame's one row */
static uint8_t s_fb[SCREEN_BYTES];
static uint8_t s_shown[SCREEN_BYTES];
static display_status_t s_status;
static volatile uint32_t s_wakes;

static void select_panel(bool on)
{
    gpio_set_level(CS_GPIO, on ? 0 : 1);
}

static bool send(const void *data, size_t length)
{
    spi_transaction_t t = {.length = length * 8, .tx_buffer = data};
    return spi_device_transmit(s_spi, &t) == ESP_OK;
}

/* One command and its data under one CS, released after it: the panel does not take them with CS held low throughout. */
static bool command(uint8_t op, const uint8_t *args, size_t length)
{
    select_panel(true);
    gpio_set_level(DC_GPIO, 0);
    bool ok = send(&op, 1);
    gpio_set_level(DC_GPIO, 1);
    ok = ok && (!length || send(args, length));
    select_panel(false);
    return ok;
}

/* The window and a memory write into it. CS stays low for the pixels that follow, and is the caller's to release. */
static bool begin_pixels(int x, int y, int w, int h)
{
    y += ROW_OFFSET;
    const uint8_t columns[] = {x >> 8, x & 0xFF, (x + w - 1) >> 8, (x + w - 1) & 0xFF};
    const uint8_t rows[] = {y >> 8, y & 0xFF, (y + h - 1) >> 8, (y + h - 1) & 0xFF};
    const uint8_t memory_write = 0x2C;
    if (!command(0x2A, columns, 4) || !command(0x2B, rows, 4)) return false;
    select_panel(true);
    gpio_set_level(DC_GPIO, 0);
    const bool ok = send(&memory_write, 1);
    gpio_set_level(DC_GPIO, 1);
    return ok;
}

static bool draw(const uint8_t *fb)
{
    bool ok = begin_pixels(LEFT, TOP, SCREEN_W * SCALE, SCREEN_H * SCALE);
    for (int y = 0; ok && y < SCREEN_H; ++y) {
        for (int x = 0; x < SCREEN_W; ++x) {
            const uint16_t colour = (fb[x + SCREEN_W * (y >> 3)] >> (y & 7)) & 1 ? LIT : DARK;
            for (int k = 0; k < SCALE; ++k) s_row[x * SCALE + k] = colour;
        }
        for (int k = 1; k < SCALE; ++k)
            memcpy(s_row + k * SCREEN_W * SCALE, s_row, SCREEN_W * SCALE * sizeof(s_row[0]));
        ok = send(s_row, sizeof(s_row));
    }
    select_panel(false);
    return ok;
}

static bool backlight(uint8_t power)
{
    return ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, kBacklight[power]) == ESP_OK &&
           ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) == ESP_OK;
}

static void display_task(void *arg)
{
    (void)arg;
    uint8_t power = SCENE_ON; /* display_start's */
    bool shown = false;
    int button = 1;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        /* A press, not a hold: one wake per falling edge, sampled every frame (50 ms debounces it). */
        const int level = gpio_get_level(BOOT_GPIO);
        if (!level && button) ++s_wakes;
        button = level;

        scene_status_t status = {0};
        s_status(&status);
        status.wakes = s_wakes;
        const uint8_t want = scene_draw(s_fb, &status, (uint32_t)(esp_timer_get_time() / 1000));

        if (want != SCENE_OFF && (!shown || memcmp(s_shown, s_fb, SCREEN_BYTES))) {
            shown = draw(s_fb); /* a failed send is repeated in full next frame */
            if (shown) memcpy(s_shown, s_fb, SCREEN_BYTES);
        }
        if (want != power && backlight(want)) power = want;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(FRAME_MS));
    }
}

bool display_start(display_status_t status)
{
    const gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << CS_GPIO) | (1ULL << DC_GPIO) | (1ULL << RST_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_13_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t channel = {
        .gpio_num = BACKLIGHT_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    const spi_bus_config_t bus = {
        .mosi_io_num = MOSI_GPIO,
        .miso_io_num = -1,
        .sclk_io_num = SCK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = sizeof(s_row),
    };
    const spi_device_interface_config_t device = {
        .clock_speed_hz = SPI_HZ,
        .mode = 0,
        .spics_io_num = -1, /* CS is select_panel's */
        .queue_size = 1,
    };
    if (gpio_config(&outputs) != ESP_OK || ledc_timer_config(&timer) != ESP_OK ||
        ledc_channel_config(&channel) != ESP_OK) return false;
    select_panel(false);
    if (spi_bus_initialize(SPI_HOST_ID, &bus, SPI_DMA_CH_AUTO) != ESP_OK ||
        spi_bus_add_device(SPI_HOST_ID, &device, &s_spi) != ESP_OK) return false;

    gpio_set_level(RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    const uint8_t rgb565 = 0x55, madctl = MADCTL;
    bool ok = command(0x01, NULL, 0); /* software reset */
    vTaskDelay(pdMS_TO_TICKS(150));
    ok = ok && command(0x11, NULL, 0); /* sleep out */
    vTaskDelay(pdMS_TO_TICKS(120));
    ok = ok && command(0x3A, &rgb565, 1) && command(0x36, &madctl, 1) && command(0x21, NULL, 0);
    ok = ok && begin_pixels(0, 0, PANEL_W, PANEL_H); /* all of it dark, before the display comes on */
    for (size_t i = 0; i < sizeof(s_row) / sizeof(s_row[0]); ++i) s_row[i] = DARK;
    for (size_t left = PANEL_W * PANEL_H; ok && left;) {
        const size_t n = left < sizeof(s_row) / sizeof(s_row[0]) ? left : sizeof(s_row) / sizeof(s_row[0]);
        ok = send(s_row, n * sizeof(s_row[0]));
        left -= n;
    }
    select_panel(false);
    ok = ok && command(0x29, NULL, 0); /* display on */
    if (!ok || !backlight(SCENE_ON)) return false;

    const gpio_config_t boot = {
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&boot);
    s_status = status;
    xTaskCreatePinnedToCore(display_task, "display", 4096, NULL, 1, NULL, configNUMBER_OF_CORES - 1);
    return true;
}

void display_wake(void)
{
    ++s_wakes;
}
