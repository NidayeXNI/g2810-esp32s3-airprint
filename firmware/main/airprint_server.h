/* SPDX-License-Identifier: MIT */
/* AirPrint（iOS / macOS 系统打印，image/urf）服务：端口 6631，明文 IPP over HTTP */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define AIRPRINT_PORT      6631
#define AIRPRINT_INSTANCE  "Canon G2810"
#define AIRPRINT_URF_TXT   "V1.4,CP1,PQ3-5,RS600,SRGB24,W8,IS1,MT1"

esp_err_t airprint_server_start(void);
bool airprint_is_busy(void);
/* 打印机 UUID：urn 形式用于 IPP printer-uuid，bare 形式用于 mDNS TXT 的 UUID= */
void airprint_get_uuid(char *urn, size_t urn_cap, char *bare, size_t bare_cap);
