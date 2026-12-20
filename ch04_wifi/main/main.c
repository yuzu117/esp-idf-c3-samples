// 第4章 Wi-Fi接続と指数バックオフによる再接続、RSSIの記録
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "sht31.h"
#include "board.h"

static const char *TAG = "wifi";

typedef struct {
    int64_t timestamp_us;
    float temperature_c;
    float humidity_pct;
} measurement_t;

static QueueHandle_t s_queue;
static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

static esp_timer_handle_t s_retry_timer;
static int s_backoff_sec = 1;
static int s_fail_count = 0;

static void retry_cb(void *arg)
{
    ESP_LOGI(TAG, "再接続を試みます");
    esp_wifi_connect();
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();

    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        s_fail_count++;

        ESP_LOGW(TAG, "切断されました（理由 %d）。%d秒後に再接続します",
                 e->reason, s_backoff_sec);

        esp_timer_stop(s_retry_timer);   // 【要実機確認】二重の切断イベント対策
        esp_timer_stop(s_retry_timer);   // 動いていれば止めてから
        esp_timer_start_once(s_retry_timer, (uint64_t)s_backoff_sec * 1000000ULL);

        s_backoff_sec *= 2;
        if (s_backoff_sec > CONFIG_WIFI_MAX_BACKOFF_SEC) {
            s_backoff_sec = CONFIG_WIFI_MAX_BACKOFF_SEC;
        }
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    ESP_LOGI(TAG, "IPアドレス: " IPSTR "（失敗%d回のあと接続）",
             IP2STR(&e->ip_info.ip), s_fail_count);
    s_backoff_sec = 1;
    s_fail_count = 0;
    xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
}

static void wifi_start(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL, NULL));

    const esp_timer_create_args_t targs = { .callback = retry_cb, .name = "wifi_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    wifi_config_t cfg = { 0 };
    strncpy((char *)cfg.sta.ssid, CONFIG_WIFI_SSID, sizeof(cfg.sta.ssid));
    strncpy((char *)cfg.sta.password, CONFIG_WIFI_PASSWORD, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void sensor_task(void *arg)
{
    while (1) {
        measurement_t m = { .timestamp_us = esp_timer_get_time() };
        esp_err_t err = sht31_read(&m.temperature_c, &m.humidity_pct);
        if (err == ESP_OK) {
            xQueueSend(s_queue, &m, pdMS_TO_TICKS(100));
        } else {
            ESP_LOGW(TAG, "読み取り失敗 (%s)", esp_err_to_name(err));
        }
        vTaskDelay(pdMS_TO_TICKS(60000));   // 1分ごと
    }
}

static void sender_task(void *arg)
{
    measurement_t m;
    while (1) {
        xQueueReceive(s_queue, &m, portMAX_DELAY);
        EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT,
                                               pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
        if (!(bits & WIFI_CONNECTED_BIT)) {
            ESP_LOGW(TAG, "未接続のため送信を見送りました");
            continue;
        }
        // 第5章でMQTTにする。ここではログに出すだけ
        ESP_LOGI(TAG, "送信（仮）: %.2f℃ %.1f%%", m.temperature_c, m.humidity_pct);
    }
}

static void rssi_task(void *arg)
{
    while (1) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(TAG, "RSSI %d dBm（チャンネル %d）", ap.rssi, ap.primary);
        }
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

void app_main(void)
{
    s_queue = xQueueCreate(10, sizeof(measurement_t));
    if (sht31_begin(BOARD_I2C_SDA, BOARD_I2C_SCL) != ESP_OK) {
        ESP_LOGE(TAG, "I2Cの初期化に失敗しました");
    }
    wifi_start();
    xTaskCreate(sensor_task, "sensor", 3072, NULL, 6, NULL);
    xTaskCreate(sender_task, "sender", 4096, NULL, 5, NULL);
    xTaskCreate(rssi_task, "rssi", 3072, NULL, 3, NULL);
}
