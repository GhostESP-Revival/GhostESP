/**
 * @file nesso_n1.c
 *
 * Arduino Nesso N1 board bring-up.
 */
#include "nesso_n1.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl_i2c/i2c_manager.h"

#define TAG "NESSO_N1"

#define EXP0_ADDR 0x43 /* keys and LoRa */
#define EXP1_ADDR 0x44 /* power, LCD, Grove, LED */

#define REG_RESET       0x01
#define REG_DIRECTION   0x03
#define REG_OUTPUT      0x05
#define REG_HIGH_Z      0x07
#define REG_PULL_ENABLE 0x0B
#define REG_PULL_SELECT 0x0D
#define REG_INPUT       0x0F
#define REG_INT_MASK    0x11

/* expander 0 */
#define E0_KEY1      (1U << 0)
#define E0_KEY2      (1U << 1)
#define E0_LORA_LNA  (1U << 5)
#define E0_LORA_ANT  (1U << 6)
#define E0_LORA_EN   (1U << 7)
/* expander 1 */
#define E1_POWEROFF  (1U << 0)
#define E1_LCD_RST   (1U << 1)
#define E1_GROVE_EN  (1U << 2)
#define E1_LCD_BL    (1U << 6)
#define E1_LED       (1U << 7)

#define LCD_CS_GPIO   17
#define LORA_NSS_GPIO 23

#define CHARGER_ADDR 0x49 /* AW32001E */

static uint8_t s_out0, s_out1;
static bool s_done;
static esp_err_t s_result = ESP_FAIL;

static esp_err_t reg_write(uint8_t addr, uint8_t reg, uint8_t value)
{
    return lvgl_i2c_write(CONFIG_LV_I2C_TOUCH_PORT, addr, reg, &value, 1);
}

static esp_err_t out_set(uint8_t addr, uint8_t *shadow, uint8_t mask, bool level)
{
    if (level) *shadow |= mask;
    else *shadow &= (uint8_t)~mask;
    return reg_write(addr, REG_OUTPUT, *shadow);
}

static esp_err_t expander_setup(uint8_t addr, uint8_t outputs, uint8_t initial, uint8_t pullups)
{
    esp_err_t ret = reg_write(addr, REG_RESET, 0x01);
    if (ret == ESP_OK) ret = reg_write(addr, REG_INT_MASK, 0xFF);
    /* Set the latch before enabling the drivers: a glitch on POWEROFF would
     * switch the board off. */
    if (ret == ESP_OK) ret = reg_write(addr, REG_OUTPUT, initial);
    if (ret == ESP_OK) ret = reg_write(addr, REG_PULL_SELECT, pullups);
    if (ret == ESP_OK) ret = reg_write(addr, REG_PULL_ENABLE, pullups);
    if (ret == ESP_OK) ret = reg_write(addr, REG_HIGH_Z, (uint8_t)~outputs);
    if (ret == ESP_OK) ret = reg_write(addr, REG_DIRECTION, outputs);
    return ret;
}

static void cs_idle(int pin)
{
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 1);
}

esp_err_t nesso_n1_init(void)
{
    if (s_done) return s_result;
    s_done = true;

    /* Display and radio share the SPI bus: keep both deselected. */
    cs_idle(LCD_CS_GPIO);
    cs_idle(LORA_NSS_GPIO);

    esp_err_t ret = lvgl_i2c_init(CONFIG_LV_I2C_TOUCH_PORT);

    /* Charger: 256 mA, watchdog off, charge enabled. */
    static const uint8_t charger[][2] = {{0x02, 0x1F}, {0x05, 0x1A}, {0x01, 0xA2}, {0x00, 0x8F}};
    for (int i = 0; i < 4; i++) {
        if (reg_write(CHARGER_ADDR, charger[i][0], charger[i][1]) != ESP_OK) {
            ESP_LOGW(TAG, "charger setup failed");
            break;
        }
    }

    s_out0 = 0;
    s_out1 = E1_GROVE_EN;
    if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE) {
        ret = expander_setup(EXP0_ADDR, E0_LORA_LNA | E0_LORA_ANT | E0_LORA_EN,
                             s_out0, E0_KEY1 | E0_KEY2);
    }
    if (ret == ESP_OK) {
        ret = expander_setup(EXP1_ADDR, E1_POWEROFF | E1_LCD_RST | E1_GROVE_EN | E1_LCD_BL | E1_LED,
                             s_out1, 0);
    }
    if (ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(100));
        ret = out_set(EXP1_ADDR, &s_out1, E1_LCD_RST, true);
    }
    if (ret == ESP_OK) ret = out_set(EXP0_ADDR, &s_out0, E0_LORA_EN, true);
    if (ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(100));
        ret = out_set(EXP0_ADDR, &s_out0, E0_LORA_LNA | E0_LORA_ANT, true);
    }
    if (ret == ESP_OK) ret = out_set(EXP1_ADDR, &s_out1, E1_LCD_BL, true);

    s_result = ret;
    if (ret == ESP_OK) ESP_LOGI(TAG, "board ready");
    else ESP_LOGE(TAG, "board bring-up failed: %s", esp_err_to_name(ret));
    return ret;
}

void nesso_n1_set_backlight(bool on)
{
    if (s_result == ESP_OK) (void)out_set(EXP1_ADDR, &s_out1, E1_LCD_BL, on);
}

bool nesso_n1_key_pressed(int key)
{
    uint8_t in = 0xFF;
    if (s_result != ESP_OK ||
        lvgl_i2c_read(CONFIG_LV_I2C_TOUCH_PORT, EXP0_ADDR, REG_INPUT, &in, 1) != ESP_OK) {
        return false;
    }
    return (in & (key == 0 ? E0_KEY1 : E0_KEY2)) == 0; /* active low */
}

esp_err_t nesso_n1_lora_lna(bool on)
{
    if (s_result != ESP_OK) return s_result;

    /* The bus is shared with touch, keys and the gauge: retry a lost write. */
    esp_err_t ret = ESP_FAIL;
    for (int i = 0; i < 3 && ret != ESP_OK; i++) {
        ret = out_set(EXP0_ADDR, &s_out0, E0_LORA_LNA, on);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LoRa LNA %s failed: %s", on ? "on" : "off", esp_err_to_name(ret));
    }
    return ret;
}
