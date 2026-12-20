// 第6章 測る→送る→眠る（ディープスリープ）
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#if CONFIG_IDF_TARGET_ESP32
#include "driver/rtc_io.h"
#endif
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "app_wifi.h"
#include "sht31.h"
#include "board.h"

static const char *TAG = "sleep";

#define SLEEP_MAX_SEC     (60 * 60)
#define AWAKE_LIMIT_MS    15000
#define WAKE_BUTTON_GPIO  BOARD_WAKE_GPIO   // C3はGPIO0〜5、ESP32はRTC GPIOだけが使える

// ディープスリープ中も残る値（電源を抜くと消える）
static RTC_DATA_ATTR uint32_t s_boot_count;
static RTC_DATA_ATTR uint32_t s_fail_streak;
static RTC_DATA_ATTR uint8_t s_last_bssid[6];
static RTC_DATA_ATTR uint8_t s_last_channel;

#define MQTT_CONNECTED_BIT BIT0
#define MQTT_PUBLISHED_BIT BIT1
static EventGroupHandle_t s_mqtt_events;
static esp_mqtt_client_handle_t s_client;
static int s_wait_msg_id = -1;
static char s_device_id[13];
static char s_topic_data[64];

static void go_to_sleep(void)
{
    uint32_t sec = CONFIG_SLEEP_NORMAL_SEC;
    for (uint32_t i = 0; i < s_fail_streak && sec < SLEEP_MAX_SEC; i++) {
        sec *= 2;
    }
    if (sec > SLEEP_MAX_SEC) {
        sec = SLEEP_MAX_SEC;
    }

#if CONFIG_IDF_TARGET_ESP32
    // 初代ESP32はRTC GPIOをext0で見張る（眠っている間もRTC側のプルアップを使う）
    rtc_gpio_pullup_en(WAKE_BUTTON_GPIO);
    rtc_gpio_pulldown_dis(WAKE_BUTTON_GPIO);
    esp_err_t err = esp_sleep_enable_ext0_wakeup(WAKE_BUTTON_GPIO, 0);
#else
    gpio_pullup_en(WAKE_BUTTON_GPIO);
    gpio_pulldown_dis(WAKE_BUTTON_GPIO);
    esp_err_t err = esp_deep_sleep_enable_gpio_wakeup(1ULL << WAKE_BUTTON_GPIO,
                                                      ESP_GPIO_WAKEUP_GPIO_LOW);
#endif
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ボタンでの起床を設定できませんでした (%s)", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "%" PRIu32 "秒眠ります（起きていた時間 %lld ms）",
             sec, esp_timer_get_time() / 1000);
    esp_sleep_enable_timer_wakeup((uint64_t)sec * 1000000ULL);
    esp_deep_sleep_start();
}

static bool stay_awake_requested(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << WAKE_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    // 起動直後の待ち時間のあいだ、ボタンが押されるかを見る
    // （ESP32のBOOTボタンは、押したまま電源を入れると書き込みモードになるため、起動してから押す）
    // ボタンで起こしたときは、起こすために押した指がまだ残っている。
    // まず離されるのを待ち（最大1秒）、そのあと「もう一度押されたか」を見る
    int t = 0;
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) {
        while (gpio_get_level(WAKE_BUTTON_GPIO) == 0 && t < 1000) {
            vTaskDelay(pdMS_TO_TICKS(10));
            t += 10;
        }
        if (t >= 1000) {
            return false;   // 押しっぱなしは「眠らずに待つ」の合図にしない
        }
    }
    for (int w = 0; w < CONFIG_STARTUP_DELAY_MS || w == 0; w += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (gpio_get_level(WAKE_BUTTON_GPIO) == 0) {
            return true;
        }
    }
    return false;
}

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        xEventGroupSetBits(s_mqtt_events, MQTT_CONNECTED_BIT);
        break;
    case MQTT_EVENT_PUBLISHED:
        if (e->msg_id == s_wait_msg_id) {
            xEventGroupSetBits(s_mqtt_events, MQTT_PUBLISHED_BIT);
        }
        break;
    default:
        break;
    }
}

static bool mqtt_send_once(float t, float h, bool valid, int64_t remain_ms)
{
    if (remain_ms <= 0) {
        return false;
    }
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_device_id, sizeof(s_device_id), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_topic_data, sizeof(s_topic_data), "devices/%s/data", s_device_id);

    s_mqtt_events = xEventGroupCreate();
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_MQTT_URI,
        .credentials.client_id = s_device_id,
        // つながらないときに止めるまで長く待たないよう、短めにして自動再接続も切る
        .network.timeout_ms = 3000,
        .network.disable_auto_reconnect = true,
    };
    s_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL);
    esp_mqtt_client_start(s_client);

    EventBits_t bits = xEventGroupWaitBits(s_mqtt_events, MQTT_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(remain_ms));
    if (!(bits & MQTT_CONNECTED_BIT)) {
        ESP_LOGW(TAG, "ブローカーにつながりませんでした");
        return false;
    }

    char payload[160];
    int len;
    if (valid) {
        len = snprintf(payload, sizeof(payload),
                       "{\"t\":%.2f,\"h\":%.1f,\"boot\":%" PRIu32 ",\"fail\":%" PRIu32 "}",
                       t, h, s_boot_count, s_fail_streak);
    } else {
        len = snprintf(payload, sizeof(payload),
                       "{\"sensor_error\":true,\"boot\":%" PRIu32 ",\"fail\":%" PRIu32 "}",
                       s_boot_count, s_fail_streak);
    }

    s_wait_msg_id = esp_mqtt_client_publish(s_client, s_topic_data, payload, len, 1, 0);
    if (s_wait_msg_id < 0) {
        return false;
    }
    bits = xEventGroupWaitBits(s_mqtt_events, MQTT_PUBLISHED_BIT,
                               pdFALSE, pdTRUE, pdMS_TO_TICKS(3000));
    return (bits & MQTT_PUBLISHED_BIT) != 0;
}

static void mqtt_stop(void)
{
    if (s_client == NULL) {
        return;
    }
    esp_mqtt_client_disconnect(s_client);   // 正しく切断すれば Last Will は流れない
    esp_mqtt_client_stop(s_client);
    esp_mqtt_client_destroy(s_client);
    s_client = NULL;
}

void app_main(void)
{
    s_boot_count++;

    if (stay_awake_requested()) {
        ESP_LOGW(TAG, "ボタンが押されたため、眠らずに待ちます");
        while (1) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    ESP_LOGI(TAG, "起動%" PRIu32 "回目（起床理由 %d、リセット理由 %d）",
             s_boot_count, cause, esp_reset_reason());

    int64_t deadline_ms = AWAKE_LIMIT_MS + CONFIG_STARTUP_DELAY_MS;

    // 1. 測る
    float t = 0, h = 0;
    esp_err_t err = sht31_begin(BOARD_I2C_SDA, BOARD_I2C_SCL);
    if (err == ESP_OK) {
        err = sht31_read(&t, &h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "センサーの読み取りに失敗しました (%s)", esp_err_to_name(err));
    }

    // 2. つなぐ（前回のアクセスポイントを使い、再接続はしない）
    const app_wifi_config_t wcfg = {
        .ssid = CONFIG_WIFI_SSID,
        .password = CONFIG_WIFI_PASSWORD,
        .max_backoff_sec = 0,
        .bssid = s_last_channel ? s_last_bssid : NULL,
        .channel = s_last_channel,
    };
    ESP_ERROR_CHECK(app_wifi_start(&wcfg));
    int64_t remain = deadline_ms - esp_timer_get_time() / 1000;
    if (!app_wifi_wait_connected(pdMS_TO_TICKS(remain > 0 ? remain : 1))) {
        ESP_LOGW(TAG, "Wi-Fiにつながりませんでした（理由 %d）", app_wifi_last_reason());
        if (app_wifi_last_reason() == WIFI_REASON_NO_AP_FOUND) {
            s_last_channel = 0;     // 覚えたアクセスポイントが見つからない。次はスキャンする
        }
        s_fail_streak++;
        esp_wifi_stop();
        go_to_sleep();
    }

    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        memcpy(s_last_bssid, ap.bssid, 6);
        s_last_channel = ap.primary;
    }

    // 3. 送る
    bool ok = mqtt_send_once(t, h, err == ESP_OK, deadline_ms - esp_timer_get_time() / 1000);

    // 4. きちんと切断して眠る
    mqtt_stop();
    esp_wifi_stop();
    s_fail_streak = ok ? 0 : s_fail_streak + 1;
    go_to_sleep();
}
