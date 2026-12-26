/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* ESP32-S3 原生 USB OTG（GPIO19=D-, GPIO20=D+）作为 USB Host，
 * 枚举 Canon G2810 (G2010 series, VID=0x04A9 PID=0x183A) 的 Printer Class (0x07)
 * 接口并流式写入 bulk OUT。 */
esp_err_t usb_printer_init(void);
bool      usb_printer_ready(void);

/* 阻塞写入，带 10 s 有界超时；len 不限（内部按 16 KB 分片提交）。 */
esp_err_t usb_printer_write(const uint8_t *data, size_t len);

/* 从 bulk IN 读一次 GetStatusResponse XML（约 1 s 轮询一次即可）。 */
esp_err_t usb_printer_read_status(uint8_t *buf, size_t buf_size, size_t *out_len);

/* 只发 SOFT_RESET 控制请求，用于取消作业。 */
esp_err_t usb_printer_soft_reset(void);

/* 作业失败后统一恢复：中止 bulk OUT 管道 + SOFT_RESET，保证后续作业可继续。 */
esp_err_t usb_printer_recover(void);

/* 跨模块作业锁：旧 IPP(631) 与 AirPrint(6631) 共用，保证两条 IVEC/BJRaster3 流
 * 不会交错送入打印机；timeout_ms 内拿不到返回 ESP_ERR_TIMEOUT。 */
esp_err_t print_job_lock(uint32_t timeout_ms);
void      print_job_unlock(void);
bool      print_job_busy(void);
