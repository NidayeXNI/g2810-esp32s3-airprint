/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define PROV_AP_SSID "G2810-Print-Setup"
#define PROV_AP_IP   "192.168.4.1"

/* 从 NVS 读取已保存的 Wi-Fi 凭据；返回 ESP_OK 表示存在 */
esp_err_t prov_load_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len);
esp_err_t prov_save_wifi(const char *ssid, const char *pass);
esp_err_t prov_clear_wifi(void);

/* 启动 SoftAP 配网门户 (HTTP :80) */
esp_err_t prov_portal_start(void);

/* 供 app_main 查询当前关联的 SSID / 是否已有 NVS 凭据 */
void prov_get_connected_ssid(char *out, size_t len);
bool prov_has_saved_wifi(void);
