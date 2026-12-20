#include "sht31.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"

#define SHT31_ADDR 0x44

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_lock;

static uint8_t crc8(const uint8_t *data, int len)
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

esp_err_t sht31_begin(gpio_num_t sda, gpio_num_t scl)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        return err;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHT31_ADDR,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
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

static esp_err_t read_unlocked(float *temp_c, float *hum_pct)
{
#if CONFIG_BOARD_SENSOR_DUMMY
    return dummy_read(temp_c, hum_pct);
#endif
    const uint8_t cmd[2] = {0x24, 0x00};
    uint8_t buf[6];

    esp_err_t err = i2c_master_transmit(s_dev, cmd, sizeof(cmd), 50);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    err = i2c_master_receive(s_dev, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        return err;
    }
    if (crc8(&buf[0], 2) != buf[2] || crc8(&buf[3], 2) != buf[5]) {
        return ESP_ERR_INVALID_CRC;
    }
    uint16_t raw_t = (uint16_t)((buf[0] << 8) | buf[1]);
    uint16_t raw_h = (uint16_t)((buf[3] << 8) | buf[4]);
    *temp_c = -45.0f + 175.0f * raw_t / 65535.0f;
    *hum_pct = 100.0f * raw_h / 65535.0f;
    return ESP_OK;
}

esp_err_t sht31_read(float *temp_c, float *hum_pct)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = read_unlocked(temp_c, hum_pct);
    xSemaphoreGive(s_lock);
    return err;
}
