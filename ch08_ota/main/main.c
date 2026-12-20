// 第8章 OTA更新とロールバック
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "mqtt_client.h"
#include "app_wifi.h"
#include "sht31.h"
#include "board.h"

static const char *TAG = "ota";

#if CONFIG_OTA_USE_LOCAL_CERT
extern const char ca_cert_pem_start[] asm("_binary_ca_cert_pem_start");
#endif

static TaskHandle_t s_ota_task;
static char s_topic_cmd[64];

static void set_tls(esp_http_client_config_t *http)
{
#if CONFIG_OTA_USE_LOCAL_CERT
    http->cert_pem = ca_cert_pem_start;
#else
    http->crt_bundle_attach = esp_crt_bundle_attach;
#endif
}

// 8.4 届いたファームウェアを確かめてから書き込む
static esp_err_t do_ota_checked(const char *url)
{
    ESP_LOGI(TAG, "更新を始めます: %s", url);
    esp_http_client_config_t http = {
        .url = url,
        .timeout_ms = 10000,
        .keep_alive_enable = true,
    };
    set_tls(&http);
    esp_https_ota_config_t ota = { .http_config = &http };
    esp_https_ota_handle_t h = NULL;

    esp_err_t err = esp_https_ota_begin(&ota, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "接続できません (%s)", esp_err_to_name(err));
        return err;
    }

    esp_app_desc_t incoming;
    err = esp_https_ota_get_img_desc(h, &incoming);
    if (err != ESP_OK) {
        goto fail;
    }

    const esp_app_desc_t *running = esp_app_get_description();
    if (strcmp(incoming.project_name, running->project_name) != 0) {
        ESP_LOGE(TAG, "別の製品のファームウェアです: %s", incoming.project_name);
        err = ESP_ERR_INVALID_VERSION;
        goto fail;
    }
    if (strcmp(incoming.version, running->version) == 0) {
        ESP_LOGW(TAG, "同じ版 %s のため更新しません", incoming.version);
        err = ESP_ERR_INVALID_VERSION;
        goto fail;
    }
    ESP_LOGI(TAG, "%s から %s に更新します", running->version, incoming.version);

    int last_kb = 0;
    while ((err = esp_https_ota_perform(h)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        int kb = esp_https_ota_get_image_len_read(h) / 1024;
        if (kb >= last_kb + 100) {
            ESP_LOGI(TAG, "%d KB 受信", kb);
            last_kb = kb;
        }
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(h)) {
        ESP_LOGE(TAG, "受信に失敗しました (%s)", esp_err_to_name(err));
        if (err == ESP_OK) {
            err = ESP_FAIL;
        }
        goto fail;
    }
    err = esp_https_ota_finish(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "書き込みが終わりました。再起動します");
        esp_restart();
    }
    ESP_LOGE(TAG, "仕上げに失敗しました (%s)", esp_err_to_name(err));
    return err;

fail:
    esp_https_ota_abort(h);
    return err;
}

// 8.5 新しい版で最初に起動したときの自己診断
static bool self_test(void)
{
    float t, h;
    if (sht31_read(&t, &h) != ESP_OK) {
        ESP_LOGE(TAG, "自己診断: センサーが読めません");
        return false;
    }
    if (!app_wifi_wait_connected(pdMS_TO_TICKS(30000))) {
        ESP_LOGE(TAG, "自己診断: Wi-Fiにつながりません");
        return false;
    }
    return true;
}

static void confirm_new_firmware_if_needed(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;

    if (esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }

    ESP_LOGI(TAG, "更新後の初回起動です。自己診断をします");
    if (self_test()) {
        ESP_LOGI(TAG, "自己診断に合格しました。この版で確定します");
        esp_ota_mark_app_valid_cancel_rollback();
    } else {
        ESP_LOGE(TAG, "自己診断に失敗しました。前の版に戻します");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

static void ota_task(void *arg)
{
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        do_ota_checked(CONFIG_OTA_URL);   // 成功すればここで再起動する
    }
}

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        esp_mqtt_client_subscribe(e->client, s_topic_cmd, 1);
        break;
    case MQTT_EVENT_DATA:
        if (e->data_len == 3 && strncmp(e->data, "ota", 3) == 0) {
            ESP_LOGI(TAG, "更新の指示を受け取りました");
            xTaskNotifyGive(s_ota_task);
        }
        break;
    default:
        break;
    }
}

void app_main(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    ESP_LOGI(TAG, "ファームウェア %s（%s %s ビルド）、動いている領域 %s",
             desc->version, desc->date, desc->time, esp_ota_get_running_partition()->label);

    sht31_begin(BOARD_I2C_SDA, BOARD_I2C_SCL);
    const app_wifi_config_t wcfg = {
        .ssid = CONFIG_WIFI_SSID,
        .password = CONFIG_WIFI_PASSWORD,
        .max_backoff_sec = 60,
    };
    ESP_ERROR_CHECK(app_wifi_start(&wcfg));

    confirm_new_firmware_if_needed();

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "devices/%02x%02x%02x%02x%02x%02x/cmd",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    xTaskCreate(ota_task, "ota", 8192, NULL, 5, &s_ota_task);   // MQTTより先に作る

    esp_mqtt_client_config_t cfg = { .broker.address.uri = CONFIG_MQTT_URI };
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL);
    esp_mqtt_client_start(client);
    ESP_LOGI(TAG, "%s に \"ota\" を送ると更新します", s_topic_cmd);
}
