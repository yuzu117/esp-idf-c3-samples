#pragma once
#include "esp_err.h"
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

// I2Cバスを作り、SHT31（アドレス0x44）を登録する。第3章の内容をまとめたもの
esp_err_t sht31_begin(gpio_num_t sda, gpio_num_t scl);

// 1回測る。複数のタスクから呼んでも安全（ミューテックスで守っている）
esp_err_t sht31_read(float *temp_c, float *hum_pct);

#ifdef __cplusplus
}
#endif
