// 第4章「Wi-Fiにつなぎ、切れても自分でつなぎ直す」の内容を部品にしたもの
#include <string.h>
#include "app_wifi.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs_flash.h"

static const char *TAG = "app_wifi";

static EventGroupHandle_t s_events;
static esp_timer_handle_t s_retry_timer;
static int s_backoff_sec = 1;
static int s_max_backoff_sec;
static int s_last_reason;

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
        xEventGroupClearBits(s_events, APP_WIFI_CONNECTED_BIT);
        s_last_reason = e->reason;
        if (s_max_backoff_sec <= 0) {
            ESP_LOGW(TAG, "切断されました（理由 %d）", e->reason);
            return;
        }
        ESP_LOGW(TAG, "切断されました（理由 %d）。%d秒後に再接続します", e->reason, s_backoff_sec);
        esp_timer_stop(s_retry_timer);   // 動いていなければエラーが返るだけ
        esp_timer_stop(s_retry_timer);   // 動いていれば止めてから
        esp_timer_start_once(s_retry_timer, (uint64_t)s_backoff_sec * 1000000ULL);
        s_backoff_sec *= 2;
        if (s_backoff_sec > s_max_backoff_sec) {
            s_backoff_sec = s_max_backoff_sec;
        }
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    ESP_LOGI(TAG, "IPアドレス: " IPSTR, IP2STR(&e->ip_info.ip));
    s_backoff_sec = 1;
    s_last_reason = 0;
    xEventGroupSetBits(s_events, APP_WIFI_CONNECTED_BIT);
}

esp_err_t app_wifi_start(const app_wifi_config_t *cfg)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_events = xEventGroupCreate();
    s_max_backoff_sec = cfg->max_backoff_sec;

    ESP_ERROR_CHECK(esp_netif_init());
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   // 既に作ってあれば問題なし
        return err;
    }
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));   // 第7章：設定は自分で持つ

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL, NULL));

    const esp_timer_create_args_t targs = { .callback = retry_cb, .name = "wifi_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid, cfg->ssid, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, cfg->password, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = (cfg->password[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    if (cfg->bssid != NULL && cfg->channel != 0) {
        memcpy(wc.sta.bssid, cfg->bssid, 6);
        wc.sta.bssid_set = true;
        wc.sta.channel = cfg->channel;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    return esp_wifi_start();
}

bool app_wifi_wait_connected(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(s_events, APP_WIFI_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, timeout);
    return (bits & APP_WIFI_CONNECTED_BIT) != 0;
}

EventGroupHandle_t app_wifi_events(void)
{
    return s_events;
}

int app_wifi_last_reason(void)
{
    return s_last_reason;
}
