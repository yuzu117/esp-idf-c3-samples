// 第10章 出荷前の検査モード
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "soc/soc_caps.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
// ESP32-C3：ボードのUSB端子（USB Serial/JTAG）で受け答えする
#include "driver/usb_serial_jtag.h"
#if __has_include("driver/usb_serial_jtag_vfs.h")
#include "driver/usb_serial_jtag_vfs.h"           // ESP-IDF v5.3以降
#define USE_JTAG_VFS() usb_serial_jtag_vfs_use_driver()
#else
#include "esp_vfs_usb_serial_jtag.h"              // v5.2まで
#define USE_JTAG_VFS() esp_vfs_usb_serial_jtag_use_driver()
#endif
#else
// 初代ESP32：USBシリアル変換IC経由のUART0で受け答えする
#include "driver/uart.h"
#if __has_include("driver/uart_vfs.h")
#include "driver/uart_vfs.h"                      // ESP-IDF v5.3以降
#define USE_UART_VFS(n) uart_vfs_dev_use_driver(n)
#else
#include "esp_vfs_dev.h"                          // v5.2まで
#define USE_UART_VFS(n) esp_vfs_dev_uart_use_driver(n)
#endif
#endif
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "app_wifi.h"
#include "sht31.h"
#include "board.h"

static const char *TAG = "factory";

#define LED_GPIO     BOARD_LED_GPIO
#define BUTTON_GPIO  BOARD_BUTTON_GPIO

static bool factory_tested(void)
{
    nvs_handle_t h;
    uint8_t tested = 0;
    if (nvs_open_from_partition("factory_nvs", "dev", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "tested", &tested);
        nvs_close(h);
    }
    return tested == 1;
}

static esp_err_t mark_tested(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition("factory_nvs", "dev", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, "tested", 1);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void read_serial_no(char *out, size_t size)
{
    strncpy(out, "-", size);
    nvs_handle_t h;
    if (nvs_open_from_partition("factory_nvs", "dev", NVS_READONLY, &h) == ESP_OK) {
        size_t len = size;
        if (nvs_get_str(h, "serial", out, &len) != ESP_OK) {
            strncpy(out, "-", size);
        }
        nvs_close(h);
    }
}

static void console_init(void)
{
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    USE_JTAG_VFS();                             // stdin/stdout をドライバ経由にする
#else
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0));
    USE_UART_VFS(UART_NUM_0);                   // stdin/stdout をドライバ経由にする
#endif
    setvbuf(stdin, NULL, _IONBF, 0);
}

// WIFI <SSID> <パスワード>：つないでRSSIを返し、すぐ切断する。設定はRAMだけに置く
static void cmd_wifi(const char *args)
{
    static char ssid[33], pass[65];
    static bool started;

    pass[0] = '\0';
    if (sscanf(args, "%32s %64s", ssid, pass) < 1) {
        printf("NG args\n");
        return;
    }

    esp_err_t err;
    if (!started) {
        const app_wifi_config_t wcfg = { .ssid = ssid, .password = pass, .max_backoff_sec = 0 };
        err = app_wifi_start(&wcfg);            // WIFI_STORAGE_RAM で起動する
        started = (err == ESP_OK);
    } else {
        wifi_config_t wc = { 0 };
        strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
        strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        printf("NG start %s\n", esp_err_to_name(err));
        return;
    }

    // 直前の機器の接続がルーター側に残っていると、1回目だけ失敗することがある。
    // そのため1回だけやり直す
    wifi_ap_record_t ap;
    bool ok = app_wifi_wait_connected(pdMS_TO_TICKS(15000));
    if (!ok) {
        ESP_LOGW(TAG, "Wi-Fi接続をやり直します（理由 %d）", app_wifi_last_reason());
        esp_wifi_disconnect();
        esp_wifi_connect();
        ok = app_wifi_wait_connected(pdMS_TO_TICKS(15000));
    }
    if (ok && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        printf("OK rssi=%d\n", ap.rssi);
    } else {
        printf("NG connect reason=%d\n", app_wifi_last_reason());
    }
    esp_wifi_stop();
}

static void test_mode_run(void)
{
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&btn);
    bool sensor_ok = sht31_begin(BOARD_I2C_SDA, BOARD_I2C_SCL) == ESP_OK;

    console_init();
    printf("TESTMODE READY\n");

    char line[128];
    while (1) {
        if (fgets(line, sizeof(line), stdin) == NULL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';

        if (strcmp(line, "PING") == 0) {
            printf("OK PONG\n");

        } else if (strcmp(line, "INFO") == 0) {
            uint8_t mac[6];
            char sn[32];
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            read_serial_no(sn, sizeof(sn));
            printf("OK fw=%s mac=%02x%02x%02x%02x%02x%02x sn=%s\n",
                   esp_app_get_description()->version,
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], sn);

        } else if (strcmp(line, "SHT") == 0) {
            float t, h;
            if (sensor_ok && sht31_read(&t, &h) == ESP_OK) {
                printf("OK t=%.2f h=%.1f\n", t, h);
            } else {
                printf("NG sensor\n");
            }

        } else if (strncmp(line, "LED ", 4) == 0) {
            gpio_set_level(LED_GPIO, line[4] == '1');
            printf("OK\n");

        } else if (strcmp(line, "BTN") == 0) {
            int waited = 0;
            while (gpio_get_level(BUTTON_GPIO) != 0 && waited < 10000) {
                vTaskDelay(pdMS_TO_TICKS(20));
                waited += 20;
            }
            printf(waited < 10000 ? "OK pressed\n" : "NG timeout\n");

        } else if (strncmp(line, "WIFI ", 5) == 0) {
            cmd_wifi(line + 5);

        } else if (strcmp(line, "DONE") == 0) {
            printf(mark_tested() == ESP_OK ? "OK\n" : "NG write\n");

        } else {
            printf("NG unknown\n");
        }
        fflush(stdout);
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init_partition("factory_nvs");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory_nvs を開けません (%s)。検査モードに入ります", esp_err_to_name(err));
    }
    if (err != ESP_OK || !factory_tested()) {
        test_mode_run();       // 戻ってこない
    }

    char sn[32];
    read_serial_no(sn, sizeof(sn));
    ESP_LOGI(TAG, "検査済みの機器です（%s）。ここから第5〜9章のふつうの動作に入ります", sn);
    // 例として、検査済みの印を消して検査をやり直す方法は samples/README.md を参照
}
