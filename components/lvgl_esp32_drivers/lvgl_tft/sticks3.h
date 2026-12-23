#ifndef STICKS3_H
#define STICKS3_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* M5Stack StickS3: the LCD supply and the 5 V rail are switched by an M5PM1
 * power controller on the internal I2C bus; two keys are on plain GPIOs. */
esp_err_t sticks3_init(void);
/* Battery voltage and USB presence as measured by the M5PM1. */
esp_err_t sticks3_read_power(uint16_t *battery_mv, bool *usb_present);
/* key: 0 = KEY1, 1 = KEY2 */
bool sticks3_key_pressed(int key);

#endif
