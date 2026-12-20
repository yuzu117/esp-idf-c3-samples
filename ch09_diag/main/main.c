// 第9章 現場で困らないための仕込み（時刻、起動理由、ウォッチドッグ、コアダンプ）
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "app_wifi.h"
#include "sht31.h"
#include "board.h"

static const char *TAG = "diag";

typedef struct {
    float temperature_c;
    float humidity_pct;
    int64_t timestamp_us;
} measurement_t;

static QueueHandle_t s_queue;
static esp_mqtt_client_handle_t s_client;
static volatile bool s_mqtt_connected;
static char s_topic_data[64], s_topic_cmd[64], s_topic_crash[64];

// ---- 9.2 時刻 ----
static void sync_time(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&cfg);

    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) != ESP_OK) {
        ESP_LOGW(TAG, "時刻合わせに失敗しました");
        return;
    }

    setenv("TZ", "JST-9", 1);
    tzset();

    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
    ESP_LOGI(TAG, "時刻を合わせました: %s", buf);
}

// ---- 9.3 起動理由 ----
static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "電源投入";
    case ESP_RST_SW:        return "ソフトウェアによる再起動";
    case ESP_RST_PANIC:     return "クラッシュ";
    case ESP_RST_INT_WDT:   return "割り込みウォッチドッグ";
    case ESP_RST_TASK_WDT:  return "タスクウォッチドッグ";
    case ESP_RST_WDT:       return "その他のウォッチドッグ";
    case ESP_RST_DEEPSLEEP: return "ディープスリープからの復帰";
    case ESP_RST_BROWNOUT:  return "電圧低下";
    default:                return "その他";
    }
}

static RTC_NOINIT_ATTR uint32_t s_crash_count;
static RTC_NOINIT_ATTR uint32_t s_magic;
#define MAGIC 0xC0FFEE42

static void count_crashes(void)
{
    esp_reset_reason_t r = esp_reset_reason();

    if (s_magic != MAGIC || r == ESP_RST_POWERON || r == ESP_RST_BROWNOUT) {
        s_magic = MAGIC;
        s_crash_count = 0;
    }
    if (r == ESP_RST_PANIC || r == ESP_RST_TASK_WDT || r == ESP_RST_INT_WDT) {
        s_crash_count++;
    }
    ESP_LOGI(TAG, "起動理由: %s（クラッシュ連続 %" PRIu32 " 回）",
             reset_reason_name(r), s_crash_count);
}

// ---- 9.6 コアダンプの要約を送る ----
static void report_coredump_if_any(void)
{
    if (esp_core_dump_image_check() != ESP_OK) {
        return;
    }
    esp_core_dump_summary_t *s = malloc(sizeof(esp_core_dump_summary_t));
    if (s == NULL) {
        return;
    }
    if (esp_core_dump_get_summary(s) == ESP_OK) {
        char payload[200];
        int len = snprintf(payload, sizeof(payload),
                           "{\"crash_task\":\"%s\",\"pc\":\"0x%08lx\",\"fw\":\"%s\"}",
                           s->exc_task, (unsigned long)s->exc_pc,
                           esp_app_get_description()->version);
        esp_mqtt_client_publish(s_client, s_topic_crash, payload, len, 1, 0);
        ESP_LOGW(TAG, "前回のクラッシュを報告しました: %s", payload);
    }
    free(s);
    esp_core_dump_image_erase();
}

// ---- 9.4 タスクウォッチドッグ ----
static volatile bool s_hang_requested;

static void sensor_task(void *arg)
{
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    while (1) {
        measurement_t m = { .timestamp_us = esp_timer_get_time() };
        if (sht31_read(&m.temperature_c, &m.humidity_pct) == ESP_OK) {
            xQueueSend(s_queue, &m, pdMS_TO_TICKS(100));
        }
        while (s_hang_requested) {
            vTaskDelay(pdMS_TO_TICKS(100));   // わざと止まる（ウォッチドッグの試験）
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

static void sender_task(void *arg)
{
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    measurement_t m;
    int64_t last_stat = 0;

    while (1) {
        if (xQueueReceive(s_queue, &m, pdMS_TO_TICKS(2000)) == pdTRUE && s_mqtt_connected) {
            char payload[96];
            int len = snprintf(payload, sizeof(payload),
                               "{\"t\":%.2f,\"h\":%.1f,\"ts\":%lld}",
                               m.temperature_c, m.humidity_pct, (long long)time(NULL));
            esp_mqtt_client_publish(s_client, s_topic_data, payload, len, 1, 0);
        }
        // 9.5 メモリの残りを1分おきに出す
        if (esp_timer_get_time() - last_stat > 60LL * 1000000) {
            last_stat = esp_timer_get_time();
            UBaseType_t free_words = uxTaskGetStackHighWaterMark(NULL);
            ESP_LOGI(TAG, "スタックの残り（最小）: %u バイト",
                     (unsigned)(free_words * sizeof(StackType_t)));
            ESP_LOGI(TAG, "空きヒープ %" PRIu32 " バイト（起動後の最小 %" PRIu32 " バイト）",
                     esp_get_free_heap_size(), esp_get_minimum_free_heap_size());
        }
        esp_task_wdt_reset();
    }
}

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_mqtt_connected = true;
        esp_mqtt_client_subscribe(e->client, s_topic_cmd, 1);
        report_coredump_if_any();
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_mqtt_connected = false;
        break;
    case MQTT_EVENT_DATA:
        // 試験用の指示。製品では消すこと
        if (e->data_len == 5 && strncmp(e->data, "crash", 5) == 0) {
            ESP_LOGE(TAG, "指示によりわざとクラッシュします");
            volatile int *p = NULL;
            *p = 1;
        } else if (e->data_len == 4 && strncmp(e->data, "hang", 4) == 0) {
            ESP_LOGE(TAG, "指示によりセンサーのタスクを止めます（約10秒でウォッチドッグ）");
            s_hang_requested = true;
        }
        break;
    default:
        break;
    }
}

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_INFO);
    esp_log_level_set("wifi", ESP_LOG_WARN);

    count_crashes();
    ESP_LOGI(TAG, "ファームウェア %s", esp_app_get_description()->version);

    ESP_ERROR_CHECK(sht31_begin(BOARD_I2C_SDA, BOARD_I2C_SCL));
    const app_wifi_config_t wcfg = {
        .ssid = CONFIG_WIFI_SSID,
        .password = CONFIG_WIFI_PASSWORD,
        .max_backoff_sec = 60,
    };
    ESP_ERROR_CHECK(app_wifi_start(&wcfg));
    if (app_wifi_wait_connected(pdMS_TO_TICKS(30000))) {
        sync_time();
    }

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char id[13];
    snprintf(id, sizeof(id), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_topic_data, sizeof(s_topic_data), "devices/%s/data", id);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "devices/%s/cmd", id);
    snprintf(s_topic_crash, sizeof(s_topic_crash), "devices/%s/crash", id);

    s_queue = xQueueCreate(8, sizeof(measurement_t));
    xTaskCreate(sensor_task, "sensor", 3072, NULL, 5, NULL);
    xTaskCreate(sender_task, "sender", 4096, NULL, 4, NULL);

    esp_mqtt_client_config_t cfg = { .broker.address.uri = CONFIG_MQTT_URI };
    s_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL);
    esp_mqtt_client_start(s_client);
    ESP_LOGI(TAG, "%s に crash / hang を送ると試験できます", s_topic_cmd);
}
