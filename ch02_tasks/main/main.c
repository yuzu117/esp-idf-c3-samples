// 第2章 タスクとキュー（測定値は作り物）
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "queue_demo";

typedef struct {
    int64_t timestamp_us;
    float temperature_c;
    float humidity_pct;
} measurement_t;

static QueueHandle_t s_queue;

static void sensor_task(void *arg)
{
    float t = 20.0f;
    while (1) {
        measurement_t m = {
            .timestamp_us = esp_timer_get_time(),
            .temperature_c = t,
            .humidity_pct = 50.0f,
        };
        t += 0.1f;
        if (xQueueSend(s_queue, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "キューが満杯のため測定値を捨てました");
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void sender_task(void *arg)
{
    measurement_t m;
    while (1) {
        if (xQueueReceive(s_queue, &m, portMAX_DELAY) == pdTRUE) {
            ESP_LOGI(TAG, "t=%lld ms 温度 %.1f℃ 湿度 %.1f%%",
                     m.timestamp_us / 1000, m.temperature_c, m.humidity_pct);
            UBaseType_t remain = uxTaskGetStackHighWaterMark(NULL);
            ESP_LOGD(TAG, "送信役スタックの残り（最小）: %u", (unsigned)remain);
        }
        // 送信が遅い状況を試すには、次の行のコメントを外す
        // vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void app_main(void)
{
    s_queue = xQueueCreate(10, sizeof(measurement_t));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "キューを作れませんでした");
        return;
    }
    xTaskCreate(sensor_task, "sensor", 3072, NULL, 6, NULL);
    xTaskCreate(sender_task, "sender", 4096, NULL, 5, NULL);
}
