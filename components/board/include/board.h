#pragma once
// 機種ごとのピン割り当て。idf.py set-target で選んだ機種に合わせて切り替わる
#include "sdkconfig.h"
#include "driver/gpio.h"

#if CONFIG_IDF_TARGET_ESP32C3
#define BOARD_LED_GPIO     GPIO_NUM_5    // 外付けLED（330Ω経由）
#define BOARD_I2C_SDA      GPIO_NUM_6
#define BOARD_I2C_SCL      GPIO_NUM_7
#define BOARD_BUTTON_GPIO  GPIO_NUM_9    // BOOTボタン
#define BOARD_WAKE_GPIO    GPIO_NUM_3    // ディープスリープから起こせるのはGPIO0〜5
#elif CONFIG_IDF_TARGET_ESP32
#define BOARD_LED_GPIO     GPIO_NUM_2    // 多くの開発ボードで基板上のLED。外付けでもよい
#define BOARD_I2C_SDA      GPIO_NUM_21
#define BOARD_I2C_SCL      GPIO_NUM_22
#define BOARD_BUTTON_GPIO  GPIO_NUM_0    // BOOTボタン（GPIO6〜11はフラッシュ用で使えない）
#define BOARD_WAKE_GPIO    GPIO_NUM_0    // BOOTボタン。GPIO0はRTC GPIOなのでext0で起こせる
#else
#error "このサンプルは ESP32-C3 と ESP32 に対応しています"
#endif

// menuconfigでI2Cのピンを指定したときは、そちらを使う
#if CONFIG_BOARD_I2C_CUSTOM_PINS
#undef BOARD_I2C_SDA
#undef BOARD_I2C_SCL
#define BOARD_I2C_SDA ((gpio_num_t)CONFIG_BOARD_I2C_SDA_NUM)
#define BOARD_I2C_SCL ((gpio_num_t)CONFIG_BOARD_I2C_SCL_NUM)
#endif
