// 第5章 MQTTで測定値を送る／指示を受け取る／Last Will
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "app_wifi.h"
#include "sht31.h"
#include "board.h"

static const char *TAG = "mqtt";

typedef struct {
    int64_t timestamp_us;
    float temperature_c;
    float humidity_pct;
} measurement_t;

static QueueHandle_t s_queue;
static TaskHandle_t s_measure_task;
static esp_mqtt_client_handle_t s_client;
static char s_device_id[13];
static char s_topic_data[64];
static char s_topic_status[64];
static char s_topic_cmd[64];
static volatile bool s_mqtt_connected = false;

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "ブローカーに接続しました");
        s_mqtt_connected = true;
        esp_mqtt_client_publish(s_client, s_topic_status, "online", 0, 1, 1);
        esp_mqtt_client_subscribe(s_client, s_topic_cmd, 1);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "ブローカーから切断されました");
        s_mqtt_connected = false;
        break;
    case MQTT_EVENT_DATA:
        // topic と data はヌル文字で終わらない。長さと組で扱う
        if (e->topic_len == (int)strlen(s_topic_cmd) &&
            strncmp(e->topic, s_topic_cmd, e->topic_len) == 0 &&
            e->data_len == 7 && strncmp(e->data, "measure", 7) == 0) {
            ESP_LOGI(TAG, "測定の指示を受け取りました");
            xTaskNotifyGive(s_measure_task);
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTTエラー（種類 %d）", e->error_handle->error_type);
        break;
    default:
        break;
    }
}

static void mqtt_start(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_device_id, sizeof(s_device_id), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_topic_data, sizeof(s_topic_data), "devices/%s/data", s_device_id);
    snprintf(s_topic_status, sizeof(s_topic_status), "devices/%s/status", s_device_id);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "devices/%s/cmd", s_device_id);
    ESP_LOGI(TAG, "機器ID: %s", s_device_id);

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_MQTT_URI,
        .credentials.client_id = s_device_id,
        .session.keepalive = 30,
        .session.last_will = {
            .topic = s_topic_status,
            .msg = "offline",
            .qos = 1,
            .retain = 1,
        },
    };
    s_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL);
    esp_mqtt_client_start(s_client);
}

static void measure_task(void *arg)
{
    while (1) {
        measurement_t m = { .timestamp_us = esp_timer_get_time() };
        if (sht31_read(&m.temperature_c, &m.humidity_pct) == ESP_OK) {
            xQueueSend(s_queue, &m, pdMS_TO_TICKS(100));
        } else {
            ESP_LOGW(TAG, "センサーの読み取りに失敗しました");
        }
        // 1分待つ。途中で「measure」の指示が来たらすぐ起きる
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(60000));
    }
}

static void sender_task(void *arg)
{
    measurement_t m;
    char payload[128];

    while (1) {
        xQueueReceive(s_queue, &m, portMAX_DELAY);
        if (!s_mqtt_connected) {
            ESP_LOGW(TAG, "未接続のため測定値を捨てました");
            continue;
        }
        int len = snprintf(payload, sizeof(payload),
                           "{\"t\":%.2f,\"h\":%.1f,\"uptime_ms\":%lld}",
                           m.temperature_c, m.humidity_pct, m.timestamp_us / 1000);
        int msg_id = esp_mqtt_client_publish(s_client, s_topic_data, payload, len, 0, 0);
        if (msg_id < 0) {
            ESP_LOGW(TAG, "送信に失敗しました");
        }
    }
}

void app_main(void)
{
    s_queue = xQueueCreate(10, sizeof(measurement_t));
    if (sht31_begin(BOARD_I2C_SDA, BOARD_I2C_SCL) != ESP_OK) {
        ESP_LOGE(TAG, "I2Cの初期化に失敗しました");
    }

    const app_wifi_config_t wcfg = {
        .ssid = CONFIG_WIFI_SSID,
        .password = CONFIG_WIFI_PASSWORD,
        .max_backoff_sec = 60,
    };
    ESP_ERROR_CHECK(app_wifi_start(&wcfg));
    app_wifi_wait_connected(portMAX_DELAY);   // IPをもらってからMQTTを始める

    // 指示を受けたときに通知する先なので、MQTTより先にタスクを作る（第3章と同じ考え方）
    xTaskCreate(measure_task, "measure", 3072, NULL, 6, &s_measure_task);
    xTaskCreate(sender_task, "sender", 4096, NULL, 5, NULL);
    mqtt_start();
}
