#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_WIFI_CONNECTED_BIT BIT0

typedef struct {
    const char *ssid;
    const char *password;
    int max_backoff_sec;      // 再接続の最大間隔。0なら再接続しない（第6章の眠る機器向け）
    const uint8_t *bssid;     // 前回のアクセスポイント（NULLならスキャンする）
    uint8_t channel;          // 前回のチャンネル（0なら指定しない）
} app_wifi_config_t;

// NVSの初期化、esp_netif・イベントループの作成までまとめて行う（第4章）
esp_err_t app_wifi_start(const app_wifi_config_t *cfg);

// IPをもらえるまで待つ。つながったら true
bool app_wifi_wait_connected(TickType_t timeout);

EventGroupHandle_t app_wifi_events(void);

// 直前の切断理由（つながる前に失敗したとき用）。なければ0
int app_wifi_last_reason(void);

#ifdef __cplusplus
}
#endif
