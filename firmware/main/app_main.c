/* SPDX-License-Identifier: MIT */
/*
 * app_main 只做初始化与建任务，无死循环。
 * 链路：客户端 --IPP/BJRaster3(BJR520)--> ESP32 --IVEC RAW 封装--> USB bulk OUT --> G2810
 * Wi-Fi：首次上电开启 SoftAP "G2810-Print-Setup" (192.168.4.1) 配网，
 *        凭据写入 NVS；之后 APSTA 共存，STA 自动连已保存路由器。
 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_sntp.h"
#include "esp_psram.h"
#include "sdkconfig.h"
#include <string.h>

#include "usb_printer.h"
#include "ipp_server.h"
#include "airprint_server.h"
#include "mdns_adv.h"
#include "prov_portal.h"

static const char *TAG = "app";
static TickType_t s_last_reconnect = 0;

static void wifi_cb(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (prov_has_saved_wifi()) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        (void)data;
        if (prov_has_saved_wifi() && (xTaskGetTickCount() - s_last_reconnect) > pdMS_TO_TICKS(5000)) {
            s_last_reconnect = xTaskGetTickCount();
            esp_wifi_connect();                 /* 5 秒节流，避免刷屏 */
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "STA got ip: " IPSTR, IP2STR(&e->ip_info.ip));
    }
}

static void wifi_init(void)
{
    /* 顺序固定：nvs → netif → event loop → wifi init → 事件 → config → start */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_cb, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_cb, NULL, NULL));

    /* SoftAP：配网门户始终可用，方便重新配网与状态查询 */
    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s", PROV_AP_SSID);
    ap.ap.ssid_len = strlen(PROV_AP_SSID);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));

    /* STA：从 NVS 读取凭据；无凭据时等待手机配网 */
    char ssid[33] = {0}, pass[65] = {0};
    if (prov_load_wifi(ssid, sizeof(ssid), pass, sizeof(pass)) == ESP_OK && ssid[0]) {
        wifi_config_t sta = {0};
        memcpy(sta.sta.ssid, ssid, strlen(ssid));
        memcpy(sta.sta.password, pass, strlen(pass));
        sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
        ESP_LOGI(TAG, "loaded wifi ssid: %s", ssid);
    } else {
        ESP_LOGI(TAG, "no saved wifi; waiting for SoftAP provisioning");
    }

    ESP_ERROR_CHECK(esp_wifi_start());
}

void app_main(void)
{
    ESP_LOGI(TAG, "PSRAM: %s, size=%zu B",
             esp_psram_is_initialized() ? "OK" : "NOT FOUND", esp_psram_get_size());

    wifi_init();
    ESP_ERROR_CHECK(prov_portal_start());

    /* SNTP：IVEC SetJobConfiguration 需要 14 位时间戳；未同步时用兜底值 */
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();

    ESP_ERROR_CHECK(usb_printer_init());
    /* 先起两个 IPP 服务（631 旧链路 / 6631 AirPrint），再广播 mDNS，
     * 避免 iOS 发现后立刻连接时端口还没监听 */
    ESP_ERROR_CHECK(ipp_server_start());
    ESP_ERROR_CHECK(airprint_server_start());
    ESP_ERROR_CHECK(mdns_adv_start());

    ESP_LOGI(TAG, "ready. AP=%s (%s), legacy IPP=:%d, AirPrint=:%d (_ipp._tcp/_universal)",
             PROV_AP_SSID, PROV_AP_IP, 631, AIRPRINT_PORT);
}
