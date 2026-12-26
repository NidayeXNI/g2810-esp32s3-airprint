/* SPDX-License-Identifier: MIT */
/*
 * 极简 IPP/1.1 服务（G2810 / BJRaster3 BJR520）：
 *   - Get-Printer-Attributes (0x000B)：声明 application/octet-stream、A4、600dpi
 *   - Print-Job (0x0002)：解析 IPP 属性后，把 BJRaster3 流用 IVEC RAW 封装流式送 USB
 * 内存策略：IPP 属性头最多 8 KB 放内部 SRAM；页数据边收边发，不整页缓存。
 */
#include "ipp_server.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_sntp.h"
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "usb_printer.h"
#include "ivec.h"
#include "bjr520.h"
#include "sdkconfig.h"

static const char *TAG = "ipp_server";

static SemaphoreHandle_t s_job_lock = NULL;   /* 串行化 Print-Job，杜绝并发写 USB */

#define HEAD_CAP     8192      /* IPP 属性头上限（内部 SRAM） */
#define RESP_CAP     2048
#define RASTER_W     4800      /* G2810 A4 可打印区 @600dpi */
#define RASTER_H     6826
#define HOST_ENV     "linux"

/* ---------- 小工具 ---------- */
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static size_t attr_put(uint8_t *b, size_t pos, uint8_t tag, const char *name,
                       const uint8_t *val, uint16_t vlen)
{
    size_t nl = name ? strlen(name) : 0;
    if (pos + 1 + 2 + nl + 2 + vlen > RESP_CAP) return pos;
    uint8_t *p = b + pos;
    *p++ = tag;
    put16(p, (uint16_t)nl); p += 2;
    if (nl) { memcpy(p, name, nl); p += nl; }
    put16(p, vlen); p += 2;
    if (vlen) memcpy(p, val, vlen);
    return (size_t)(p - b);
}

static size_t attr_str(uint8_t *b, size_t pos, uint8_t tag, const char *name, const char *val)
{
    return attr_put(b, pos, tag, name, (const uint8_t *)val, (uint16_t)strlen(val));
}

static size_t attr_int(uint8_t *b, size_t pos, const char *name, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    return attr_put(b, pos, 0x12, name, x, 4);
}

/* ---------- IPP 属性解析 ---------- */
typedef struct {
    uint32_t request_id;
    uint16_t operation_id;
    size_t   raster_offset;
    bool     format_ok;
    bool     has_format;
    bool     monochrome;
    char     format[64];
} ipp_req_t;

static bool parse_ipp_request(const uint8_t *buf, size_t len, ipp_req_t *out)
{
    if (len < 9) return false;
    memset(out, 0, sizeof(*out));
    /* 标准 IPP/1.1 头：version(2) + operation-id(2) + request-id(4) */
    out->operation_id = get16(buf + 2);
    out->request_id = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                      ((uint32_t)buf[6] << 8)  | (uint32_t)buf[7];
    size_t p = 8;

    /* 首个 group tag 必须是 0x01 operation-attributes */
    if (p >= len || buf[p] != 0x01) return false;
    p++;

    while (p < len) {
        uint8_t tag = buf[p++];
        if (tag == 0x03) break;            /* end-of-attributes-tag：后面就是文档数据 */
        if (p + 2 > len) return false;
        uint16_t nl = get16(buf + p); p += 2;
        if (p + nl > len) return false;
        char name[64] = {0};
        if (nl) { size_t n = nl < sizeof(name) - 1 ? nl : sizeof(name) - 1; memcpy(name, buf + p, n); }
        p += nl;
        if (p + 2 > len) return false;
        uint16_t vl = get16(buf + p); p += 2;
        if (p + vl > len) return false;

        /* operation-id 只在 IPP 固定头第 2~3 字节，绝不能从属性值里覆盖：
         * tag=0x02 是 attributes-charset，其值 "utf-8" 前两字节 'u''t' 会被误读成 0x7574 */
        if (strcmp(name, "document-format") == 0 && vl < sizeof(out->format)) {
            memcpy(out->format, buf + p, vl);
            out->format[vl] = 0;
            out->has_format = true;
            /* G2810 只接受 BJRaster3 原始流，不接受 PWG Raster / PDF / URF */
            out->format_ok = (strcmp(out->format, "application/octet-stream") == 0 ||
                              strcmp(out->format, "application/vnd.canon.bjraster3") == 0);
        }
        if (strcmp(name, "print-color-mode") == 0 && vl == 10 &&
            memcmp(buf + p, "monochrome", 10) == 0) {
            out->monochrome = true;
        }
        p += vl;
    }
    out->raster_offset = p;
    return true;
}

/* ---------- IPP 响应 ---------- */
static size_t build_response(uint8_t *b, uint32_t request_id, uint16_t status,
                             bool printer_attrs, uint16_t job_id)
{
    size_t pos = 0;
    b[pos++] = 0x01; b[pos++] = 0x01;            /* IPP/1.1 */
    b[pos++] = (uint8_t)(status >> 8);           /* operation-id = status-code */
    b[pos++] = (uint8_t)status;
    b[pos++] = (uint8_t)(request_id >> 24);
    b[pos++] = (uint8_t)(request_id >> 16);
    b[pos++] = (uint8_t)(request_id >> 8);
    b[pos++] = (uint8_t)request_id;
    b[pos++] = 0x01;                             /* operation-attributes-tag */
    uint8_t status_bytes[4] = {
        (uint8_t)(status >> 24), (uint8_t)(status >> 16),
        (uint8_t)(status >> 8), (uint8_t)status
    };
    pos = attr_put(b, pos, 0x12, "", status_bytes, 4);  /* status-code 名字必须为空 */
    pos = attr_str(b, pos, 0x45, "attributes-charset", "us-ascii");
    pos = attr_str(b, pos, 0x46, "attributes-natural-language", "en-us");

    if (printer_attrs) {
        b[pos++] = 0x04;                         /* printer-attributes-tag */
        pos = attr_str(b, pos, 0x22, "printer-name", "Canon G2810 (ESP32 BJR520 bridge)");
        pos = attr_str(b, pos, 0x44, "printer-uri-supported", "ipp://g2810print.local:631/ipp/print");
        pos = attr_str(b, pos, 0x47, "document-format-supported", "application/octet-stream");
        pos = attr_int(b, pos, "printer-state", 3);          /* idle */
        pos = attr_str(b, pos, 0x22, "printer-state-reasons", "none");
        pos = attr_int(b, pos, "pwg-raster-document-resolution-supported-hres", 600);
        pos = attr_int(b, pos, "pwg-raster-document-resolution-supported-vres", 600);
    } else if (job_id) {
        b[pos++] = 0x02;                         /* job-attributes-tag */
        pos = attr_int(b, pos, "job-id", job_id);
        pos = attr_int(b, pos, "job-state", 9);  /* completed */
        pos = attr_str(b, pos, 0x22, "job-state-reasons", "none");
    }
    b[pos++] = 0x03;                             /* end-of-attributes-tag */
    return pos;
}

static void set_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, GET, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

static esp_err_t h_options(httpd_req_t *req)
{
    set_cors(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t send_ipp_response(httpd_req_t *req, uint32_t request_id, uint16_t status,
                                   bool printer_attrs, uint16_t job_id)
{
    static uint8_t resp[RESP_CAP];
    size_t n = build_response(resp, request_id, status, printer_attrs, job_id);
    /* set_cors 已在 ipp_post_handler 入口调用一次；httpd_resp_set_hdr 是追加而非覆盖，
     * 重复调用会产生两份 Access-Control-Allow-Origin，浏览器按 CORS 规范判 Failed to fetch */
    httpd_resp_set_type(req, "application/ipp");
    httpd_resp_set_status(req, "200 OK");
    return httpd_resp_send(req, (const char *)resp, n);
}

/* ---------- USB sink ---------- */
static int sink_usb(void *ctx, const uint8_t *data, size_t len)
{
    return usb_printer_write(data, len) == ESP_OK ? 0 : -1;
}

static void make_timestamp(char out[15])
{
    time_t now = time(NULL);
    if (now < 1700000000) { strcpy(out, "20260101000000"); return; }  /* SNTP 未同步 */
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(out, 15, "%Y%m%d%H%M%S", &tm);
}

/* ---------- Print-Job ---------- */
static esp_err_t handle_print_job_locked(httpd_req_t *req, const uint8_t *head, size_t head_len,
                                         const ipp_req_t *ir, size_t total_len)
{
    if (!usb_printer_ready()) return send_ipp_response(req, ir->request_id, 0x0503 /* printer-is-busy */, false, 0);
    if (ir->has_format && !ir->format_ok) {
        ESP_LOGW(TAG, "unsupported document-format: %s", ir->format);
        return send_ipp_response(req, ir->request_id, 0x0400 /* document-format-not-supported */, false, 0);
    }

    if (ir->raster_offset >= total_len || ir->raster_offset > head_len) {
        return send_ipp_response(req, ir->request_id, 0x0400, false, 0);
    }
    size_t raster_len = total_len - ir->raster_offset;
    if (raster_len < 64) return send_ipp_response(req, ir->request_id, 0x0400, false, 0);

    bjr520_info_t info;
    if (bjr520_inspect(head + ir->raster_offset, head_len - ir->raster_offset, &info) == ESP_OK) {
        ESP_LOGI(TAG, "BJR520 enter=%d 600dpi=%d ff=%d escF=%u bytes=%u",
                 info.has_enter_mode, info.has_600dpi, info.has_form_feed,
                 (unsigned)info.esc_f_blocks, (unsigned)raster_len);
        if (!info.has_enter_mode) {
            ESP_LOGW(TAG, "missing ESC[K prologue; G2810 may ignore this job");
        }
    }

    char ts[15]; make_timestamp(ts);
    ivec_page_cfg_t cfg = {
        .papersize  = "iso_a4_210x297mm",
        .papertype  = "stationery",
        .borderless = false,
        .monochrome = ir->monochrome,
        .duplex     = false,
        .quality    = NULL,
    };

    if (ivec_write_job_start(sink_usb, NULL, ts, HOST_ENV) != 0 ||
        ivec_write_config(sink_usb, NULL, &cfg) != 0 ||
        ivec_write_page_header(sink_usb, NULL, false, raster_len) != 0) {
        ESP_LOGE(TAG, "IVEC header write failed");
        usb_printer_recover();
        return send_ipp_response(req, ir->request_id, 0x0502 /* device-error */, false, 0);
    }

    /* 先把已收到的 BJRaster3 部分送出去 */
    if (head_len > ir->raster_offset) {
        if (usb_printer_write(head + ir->raster_offset, head_len - ir->raster_offset) != ESP_OK) {
            usb_printer_recover();
            return send_ipp_response(req, ir->request_id, 0x0502, false, 0);
        }
    }

    /* 剩余 HTTP body 边收边发：不整页缓存 */
    uint8_t chunk[4096] __attribute__((aligned(4)));
    size_t remaining = total_len - head_len;
    while (remaining) {
        int want = remaining > sizeof(chunk) ? sizeof(chunk) : (int)remaining;
        int got = httpd_req_recv(req, (char *)chunk, want);
        if (got <= 0) {
            ESP_LOGE(TAG, "body recv error %d", got);
            usb_printer_recover();
            return send_ipp_response(req, ir->request_id, 0x0502, false, 0);
        }
        if (usb_printer_write(chunk, (size_t)got) != ESP_OK) {
            usb_printer_recover();
            return send_ipp_response(req, ir->request_id, 0x0502, false, 0);
        }
        remaining -= (size_t)got;
    }

    if (ivec_write_job_end(sink_usb, NULL) != 0) {
        ESP_LOGE(TAG, "IVEC EndJob failed");
        return send_ipp_response(req, ir->request_id, 0x0502, false, 0);
    }
    ESP_LOGI(TAG, "job done, bjraster3=%u bytes", (unsigned)raster_len);
    return send_ipp_response(req, ir->request_id, 0x0000, false, 1);
}

static esp_err_t ipp_post_handler_locked(httpd_req_t *req);

/* Print-Job 串行化入口：保护静态 head 缓冲并杜绝并发写 USB */
static esp_err_t ipp_post_handler(httpd_req_t *req)
{
    if (s_job_lock && xSemaphoreTake(s_job_lock, pdMS_TO_TICKS(120000)) != pdTRUE) {
        return send_ipp_response(req, 1, 0x0503 /* printer-is-busy */, false, 0);
    }
    /* 与 AirPrint(6631) 共用全局作业锁：对方正在打印时最多等 120 s，避免两条 IVEC 流交错 */
    if (print_job_lock(120000) != ESP_OK) {
        if (s_job_lock) xSemaphoreGive(s_job_lock);
        return send_ipp_response(req, 1, 0x0503, false, 0);
    }
    esp_err_t ret = ipp_post_handler_locked(req);
    print_job_unlock();
    if (s_job_lock) xSemaphoreGive(s_job_lock);
    return ret;
}

/* ---------- HTTP handler ---------- */
static esp_err_t ipp_post_handler_locked(httpd_req_t *req)
{
    set_cors(req);
    /* httpd_req_get_hdr_value_len 返回头值的字符串长度，不是字节数 */
    char clen_str[24] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Length", clen_str, sizeof(clen_str)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad Content-Length");
        return ESP_FAIL;
    }
    size_t total = (size_t)strtoul(clen_str, NULL, 10);
    if (total == 0 || total > 200 * 1024 * 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad Content-Length");
        return ESP_FAIL;
    }

    static uint8_t head[HEAD_CAP] __attribute__((aligned(4)));
    size_t want = total < HEAD_CAP ? total : HEAD_CAP;
    size_t got_total = 0;
    while (got_total < want) {
        int got = httpd_req_recv(req, (char *)(head + got_total), want - got_total);
        if (got <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "short body"); return ESP_FAIL; }
        got_total += (size_t)got;
    }

    ipp_req_t ir;
    if (!parse_ipp_request(head, got_total, &ir)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid IPP");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "IPP op=0x%04x id=%u format=%s mono=%d", ir.operation_id,
             (unsigned)ir.request_id, ir.has_format ? ir.format : "(none)", ir.monochrome);

    if (ir.operation_id == 0x000B) {          /* Get-Printer-Attributes */
        return send_ipp_response(req, ir.request_id, 0x0000, true, 0);
    }
    if (ir.operation_id == 0x0002) {          /* Print-Job */
        return handle_print_job_locked(req, head, got_total, &ir, total);
    }
    return send_ipp_response(req, ir.request_id, 0x0505 /* operation-not-supported */, false, 0);
}

esp_err_t ipp_server_start(void)
{
    if (!s_job_lock) s_job_lock = xSemaphoreCreateMutex();
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port   = 631;
    cfg.ctrl_port     = 32769;   /* 默认 32768 已被配网门户占用，否则 httpd_start 报 EADDRINUSE(112) */
    cfg.stack_size    = 12288;
    cfg.max_uri_handlers = 6;
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;
    httpd_handle_t server = NULL;
    esp_err_t ret = httpd_start(&server, &cfg);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(ret)); return ret; }

    httpd_uri_t uri = {
        .uri = "/ipp/print",
        .method = HTTP_POST,
        .handler = ipp_post_handler,
        .user_ctx = NULL,
    };
    ret = httpd_register_uri_handler(server, &uri);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "register: %s", esp_err_to_name(ret)); return ret; }

    httpd_uri_t opt = {
        .uri = "/ipp/print",
        .method = HTTP_OPTIONS,
        .handler = h_options,
        .user_ctx = NULL,
    };
    ret = httpd_register_uri_handler(server, &opt);
    if (ret != ESP_OK) ESP_LOGE(TAG, "register options: %s", esp_err_to_name(ret));

    return ret;
}
