/* SPDX-License-Identifier: MIT */
/*
 * BJRaster3 (BJR520) 数据流校验：只做轻量检查与日志打印，不修改客户端数据。
 * G2810 的页数据由手机端按 600dpi A4（4800x6826）编码，
 * 固件通过 IVEC SendData(format=RAW) 原样流式透传到 USB bulk OUT。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool     has_enter_mode;   /* 是否以 ESC [ K 进入 BJRaster3 模式 */
    bool     has_600dpi;       /* ESC ( d 是否声明 600x600 dpi */
    bool     has_form_feed;    /* 是否含 0x0C 换页符 */
    uint32_t esc_f_blocks;     /* ESC ( F 多扫描行块数 */
    uint32_t bytes_checked;
} bjr520_info_t;

esp_err_t bjr520_inspect(const uint8_t *data, size_t len, bjr520_info_t *out);
