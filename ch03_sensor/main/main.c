// 第3章 ボタン割り込みとSHT31（I2C新ドライバ）
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "board.h"

#define BUTTON_GPIO BOARD_BUTTON_GPIO
#define I2C_SDA     BOARD_I2C_SDA
#define I2C_SCL     BOARD_I2C_SCL
#define SHT31_ADDR  0x44

static const char *TAG = "sensor";

typedef struct {
    int64_t timestamp_us;
    float temperature_c;
    float humidity_pct;
} measurement_t;

static QueueHandle_t s_queue;
static TaskHandle_t s_button_task;
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_sht31;
static SemaphoreHandle_t s_sht31_lock;

// ---- I2C / SHT31 ----
static esp_err_t i2c_bus_init(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = -1,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &s_bus);
}

// 0x29にいる距離センサー（ST製ToF）の型番を、ID用のレジスタから見分ける
static void identify_tof(void)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x29,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t dev;
    if (i2c_master_bus_add_device(s_bus, &cfg, &dev) != ESP_OK) {
        return;
    }
    uint8_t v = 0;
    uint8_t r8 = 0xC0;                       // VL53L0X: 0xEE
    uint8_t r16[2] = {0x01, 0x0F};           // VL53L1X: 0xEA
    uint8_t r16b[2] = {0x00, 0x00};          // VL6180X: 0xB4
    const char *name = NULL;
    if (i2c_master_transmit_receive(dev, &r8, 1, &v, 1, 100) == ESP_OK && v == 0xEE) {
        name = "VL53L0X";
    } else if (i2c_master_transmit_receive(dev, r16, 2, &v, 1, 100) == ESP_OK && v == 0xEA) {
        name = "VL53L1X";
    } else if (i2c_master_transmit_receive(dev, r16b, 2, &v, 1, 100) == ESP_OK && v == 0xB4) {
        name = "VL6180X";
    }
    if (name) {
        ESP_LOGI(TAG, "0x29 の距離センサーは %s です", name);
    } else {
        ESP_LOGW(TAG, "0x29 の型番を見分けられませんでした（最後に読めた値 0x%02X）", v);
    }
    i2c_master_bus_rm_device(dev);
}

static void i2c_scan(void)
{
    int found = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(s_bus, addr, 50) == ESP_OK) {
            ESP_LOGI(TAG, "見つかったアドレス: 0x%02X", addr);
            found++;
            if (addr == 0x29) {
                identify_tof();
            }
        }
    }
    if (found == 0) {
        ESP_LOGW(TAG, "応答なし。SDA=%d SCL=%d の配線と電源を確かめてください",
                 (int)I2C_SDA, (int)I2C_SCL);
    }
}

static esp_err_t sht31_init(void)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHT31_ADDR,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(s_bus, &cfg, &s_sht31);
}

static uint8_t sht31_crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

#if CONFIG_BOARD_SENSOR_DUMMY
// センサーがないときの作り物の値（menuconfigで切り替え）
static esp_err_t dummy_read(float *temp_c, float *hum_pct)
{
    static int n;
    n++;
    *temp_c = 22.0f + (n % 20) * 0.1f;
    *hum_pct = 45.0f + (n % 5);
    return ESP_OK;
}
#endif

static esp_err_t sht31_read(float *temp_c, float *hum_pct)
{
#if CONFIG_BOARD_SENSOR_DUMMY
    return dummy_read(temp_c, hum_pct);
#endif
    const uint8_t cmd[2] = {0x24, 0x00};
    uint8_t buf[6];

    esp_err_t err = i2c_master_transmit(s_sht31, cmd, sizeof(cmd), 50);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    err = i2c_master_receive(s_sht31, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        return err;
    }
    if (sht31_crc8(&buf[0], 2) != buf[2] || sht31_crc8(&buf[3], 2) != buf[5]) {
        return ESP_ERR_INVALID_CRC;
    }
    uint16_t raw_t = (uint16_t)((buf[0] << 8) | buf[1]);
    uint16_t raw_h = (uint16_t)((buf[3] << 8) | buf[4]);
    *temp_c = -45.0f + 175.0f * raw_t / 65535.0f;
    *hum_pct = 100.0f * raw_h / 65535.0f;
    return ESP_OK;
}

static esp_err_t sht31_read_locked(float *t, float *h)
{
    if (xSemaphoreTake(s_sht31_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = sht31_read(t, h);
    xSemaphoreGive(s_sht31_lock);
    return err;
}

// ---- ボタン ----
static void IRAM_ATTR button_isr(void *arg)
{
    BaseType_t higher_woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_button_task, &higher_woken);
    portYIELD_FROM_ISR(higher_woken);
}

static void button_task(void *arg)
{
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(30));
        if (gpio_get_level(BUTTON_GPIO) == 0) {
            float t, h;
            if (sht31_read_locked(&t, &h) == ESP_OK) {
                ESP_LOGI(TAG, "ボタンで測定: %.2f℃ %.1f%%", t, h);
            } else {
                ESP_LOGW(TAG, "ボタンで測定: 読み取り失敗");
            }
        }
        ulTaskNotifyTake(pdTRUE, 0);
    }
}

// ---- 測定と送信 ----
static void sensor_task(void *arg)
{
    int fail_count = 0;
    while (1) {
        measurement_t m = { .timestamp_us = esp_timer_get_time() };
        esp_err_t err = sht31_read_locked(&m.temperature_c, &m.humidity_pct);
        if (err == ESP_OK) {
            fail_count = 0;
            if (xQueueSend(s_queue, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGW(TAG, "キューが満杯のため測定値を捨てました");
            }
        } else {
            fail_count++;
            ESP_LOGW(TAG, "読み取り失敗 (%s)、連続%d回", esp_err_to_name(err), fail_count);
            if (fail_count == 5) {
                ESP_LOGE(TAG, "センサーが応答しません。配線を確認してください");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void sender_task(void *arg)
{
    measurement_t m;
    while (1) {
        if (xQueueReceive(s_queue, &m, portMAX_DELAY) == pdTRUE) {
            ESP_LOGI(TAG, "t=%lld ms 温度 %.2f℃ 湿度 %.1f%%",
                     m.timestamp_us / 1000, m.temperature_c, m.humidity_pct);
        }
    }
}

void app_main(void)
{
    // CRC関数の自己確認（データシートの例：0xBE 0xEF → 0x92）
    const uint8_t crc_test[2] = {0xBE, 0xEF};
    if (sht31_crc8(crc_test, 2) != 0x92) {
        ESP_LOGE(TAG, "CRC関数が正しくありません");
    }

    s_queue = xQueueCreate(10, sizeof(measurement_t));
    s_sht31_lock = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(i2c_bus_init());
    i2c_scan();
    ESP_ERROR_CHECK(sht31_init());

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    xTaskCreate(button_task, "button", 3072, NULL, 7, &s_button_task);
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_GPIO, button_isr, NULL));

    xTaskCreate(sensor_task, "sensor", 3072, NULL, 6, NULL);
    xTaskCreate(sender_task, "sender", 4096, NULL, 5, NULL);
}
