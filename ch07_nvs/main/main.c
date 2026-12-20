// 第7章 NVSに設定を保存し、設定モード（SoftAP＋Webフォーム）で入力を受け付ける
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "app_wifi.h"
#include "board.h"

static const char *TAG = "nvs";

#define LED_GPIO     BOARD_LED_GPIO
#define BUTTON_GPIO  BOARD_BUTTON_GPIO
#define SETUP_TIMEOUT_MS (10 * 60 * 1000)

static char s_ap_pass[65] = CONFIG_SETUP_AP_PASSWORD;

// ---- 7.2 読み書きの基本 ----
static esp_err_t load_str(nvs_handle_t h, const char *key, char *out, size_t out_size)
{
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, key, NULL, &len);
    if (err != ESP_OK) {
        return err;
    }
    if (len > out_size) {
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    return nvs_get_str(h, key, out, &len);
}

static uint32_t load_u32(const char *ns, const char *key, uint32_t def)
{
    nvs_handle_t h;
    uint32_t v = def;
    if (nvs_open(ns, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, key, &v);
        nvs_close(h);
    }
    return v;
}

static esp_err_t save_u32(const char *ns, const char *key, uint32_t v)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u32(h, key, v);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

// ---- 7.4 Wi-Fiの設定をNVSに置く ----
typedef struct {
    char ssid[33];
    char pass[65];
} wifi_cred_t;

static bool load_wifi_cred(wifi_cred_t *c)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    bool ok = load_str(h, "ssid", c->ssid, sizeof(c->ssid)) == ESP_OK &&
              load_str(h, "pass", c->pass, sizeof(c->pass)) == ESP_OK &&
              c->ssid[0] != '\0';
    nvs_close(h);
    return ok;
}

static esp_err_t save_wifi_cred(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("wifi", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "pass", pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

// ---- 7.7 工場出荷用の値 ----
static void load_factory_values(void)
{
    esp_err_t err = nvs_flash_init_partition("factory_nvs");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "factory_nvs を開けません (%s)。既定値で動きます", esp_err_to_name(err));
        return;
    }
    nvs_handle_t h;
    if (nvs_open_from_partition("factory_nvs", "dev", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "factory_nvs に値がありません");
        return;
    }
    char serial[32];
    if (load_str(h, "serial", serial, sizeof(serial)) == ESP_OK) {
        ESP_LOGI(TAG, "シリアル番号: %s", serial);
    }
    char pass[65];
    if (load_str(h, "ap_pass", pass, sizeof(pass)) == ESP_OK && strlen(pass) >= 8) {
        strcpy(s_ap_pass, pass);
    }
    nvs_close(h);
}

// ---- 7.5 設定モード ----
static void start_setup_ap(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);

    wifi_config_t ap = {
        .ap = {
            .channel = 1,
            .max_connection = 2,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    int n = snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid),
                     "SENSOR-SETUP-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = n;
    strncpy((char *)ap.ap.password, s_ap_pass, sizeof(ap.ap.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "設定用アクセスポイント %s を出しました（http://192.168.4.1/）", ap.ap.ssid);
}

static const char FORM_HTML[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width'>"
    "<title>Wi-Fi設定</title></head><body>"
    "<h1>Wi-Fi設定</h1>"
    "<form method='POST' action='/save'>"
    "<p>SSID<br><input name='ssid' maxlength='32' required></p>"
    "<p>パスワード<br><input name='pass' type='password' maxlength='64'></p>"
    "<p><button type='submit'>保存して再起動</button></p>"
    "</form></body></html>";

static esp_err_t get_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, FORM_HTML, HTTPD_RESP_USE_STRLEN);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool url_decode(const char *in, char *out, size_t out_size)
{
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; i++) {
        if (o + 1 >= out_size) return false;
        if (in[i] == '+') {
            out[o++] = ' ';
        } else if (in[i] == '%') {
            int hi = hex_value(in[i + 1]);
            int lo = (hi < 0) ? -1 : hex_value(in[i + 2]);
            if (lo < 0) return false;
            out[o++] = (char)(hi * 16 + lo);
            i += 2;
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = '\0';
    return true;
}

static esp_err_t post_save(httpd_req_t *req)
{
    char body[256];
    if (req->content_len >= sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too long");
        return ESP_FAIL;
    }
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';

    char raw[200], ssid[33] = "", pass[65] = "";
    if (httpd_query_key_value(body, "ssid", raw, sizeof(raw)) != ESP_OK ||
        !url_decode(raw, ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad ssid");
        return ESP_FAIL;
    }
    if (httpd_query_key_value(body, "pass", raw, sizeof(raw)) == ESP_OK) {
        if (!url_decode(raw, pass, sizeof(pass))) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad password");
            return ESP_FAIL;
        }
    }

    if (save_wifi_cred(ssid, pass) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }
    save_u32("app", "auth_fail", 0);
    ESP_LOGI(TAG, "SSID「%s」を保存しました。再起動します", ssid);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req, "<meta charset='utf-8'><p>保存しました。数秒後に再起動します。</p>");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static void start_setup_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));

    const httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = get_root };
    const httpd_uri_t save = { .uri = "/save", .method = HTTP_POST, .handler = post_save };
    httpd_register_uri_handler(server, &root);
    httpd_register_uri_handler(server, &save);
}

// 10分たっても設定されなければ再起動して通常動作を試す
static void setup_timeout_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(SETUP_TIMEOUT_MS));
    ESP_LOGW(TAG, "設定モードの時間切れです。再起動します");
    esp_restart();
}

// ---- 7.6 いつ設定モードに入るか ----
// 起動後5秒の受付中（点滅中）に押し始め、3秒押し続けたら true
static bool setup_button_held(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);

    int held_ms = 0;
    for (int t = 0; t < 5000 || held_ms > 0; t += 50) {
        gpio_set_level(LED_GPIO, held_ms > 0 ? 1 : (t / 250) % 2);   // 押している間は点灯
        if (gpio_get_level(BUTTON_GPIO) == 0) {
            held_ms += 50;
            if (held_ms >= 3000) break;
        } else {
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    gpio_set_level(LED_GPIO, 0);
    return held_ms >= 3000;
}

static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

void app_main(void)
{
    init_nvs();
    load_factory_values();

    uint32_t boots = load_u32("app", "boots", 0) + 1;
    save_u32("app", "boots", boots);     // 書き込み回数の例（実機では毎回書くと寿命を縮める点に注意）
    ESP_LOGI(TAG, "起動%" PRIu32 "回目", boots);

    wifi_cred_t cred;
    bool has_cred = load_wifi_cred(&cred);
    uint32_t auth_fail = load_u32("app", "auth_fail", 0);

    if (!has_cred || setup_button_held() || auth_fail >= 3) {
        ESP_LOGW(TAG, "設定モードに入ります（保存済み=%d、認証失敗=%" PRIu32 "）",
                 has_cred, auth_fail);
        start_setup_ap();
        start_setup_server();
        xTaskCreate(setup_timeout_task, "setup_to", 2048, NULL, 1, NULL);
        return;
    }

    const app_wifi_config_t wcfg = {
        .ssid = cred.ssid,
        .password = cred.pass,
        .max_backoff_sec = 60,
    };
    ESP_ERROR_CHECK(app_wifi_start(&wcfg));

    if (app_wifi_wait_connected(pdMS_TO_TICKS(30000))) {
        ESP_LOGI(TAG, "つながりました");
        if (auth_fail != 0) {
            save_u32("app", "auth_fail", 0);
        }
        return;
    }

    int reason = app_wifi_last_reason();
    ESP_LOGW(TAG, "30秒つながりません（理由 %d）", reason);
    if (reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
        reason == WIFI_REASON_HANDSHAKE_TIMEOUT) {
        save_u32("app", "auth_fail", auth_fail + 1);
        ESP_LOGW(TAG, "認証失敗%" PRIu32 "回目。再起動します", auth_fail + 1);
        esp_restart();
    }
    // それ以外（ルーターの電源が落ちている等）は app_wifi が再接続を続ける
}
