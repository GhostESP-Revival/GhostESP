#ifndef NESSO_N1_H
#define NESSO_N1_H

#include <stdbool.h>
#include "esp_err.h"

/* Arduino Nesso N1: LCD reset and backlight, the two keys and the LoRa rails
 * sit behind two PI4IOE5V6408 I/O expanders on the touch I2C bus. */
esp_err_t nesso_n1_init(void);
void nesso_n1_set_backlight(bool on);
/* key: 0 = KEY1, 1 = KEY2 */
bool nesso_n1_key_pressed(int key);
/* The LNA must be off while the radio transmits: do not transmit unless
 * switching it off returned ESP_OK. */
esp_err_t nesso_n1_lora_lna(bool on);

#endif
