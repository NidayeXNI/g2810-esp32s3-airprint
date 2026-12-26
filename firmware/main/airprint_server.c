/* SPDX-License-Identifier: MIT */
/*
 * AirPrint（iOS / macOS 系统打印）服务端，独立监听 6631 端口。
 *
 * 与 631 端口的旧 IPP（供手机控制页提交 BJRaster3）分开：
 *   - iOS 只对 `_universal._sub._ipp._tcp` 子类型且带 URF= 的打印机显示 AirPrint；
 *   - 客户端自己把文档栅格化成 image/urf 发来，本服务流式解码成 BJRaster3；
 *   - 自行实现 HTTP 层，支持 Expect: 100-continue、Transfer-Encoding: chunked 与 keep-alive
 *     （ESP-IDF 自带 httpd 不支持 chunked 请求体与 100-continue）。
 *
 * 支持的操作：Print-Job / Validate-Job / Create-Job / Send-Document / Cancel-Job /
 * Get-Job-Attributes / Get-Jobs / Get-Printer-Attributes。
 */
#include "airprint_server.h"
#include "urf_print.h"
#include "usb_printer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>

static const char *TAG = "airprint";

#define CONN_MAX      8
#define CONN_STACK    10240
#define HEAD_CAP      4096
#define RESP_CAP      8192
#define JOB_SLOTS     6

/* IPP 操作码 */
#define OP_PRINT_JOB       0x0002
#define OP_VALIDATE_JOB    0x0004
#define OP_CREATE_JOB      0x0005
#define OP_SEND_DOCUMENT   0x0006
#define OP_CANCEL_JOB      0x0008
#define OP_GET_JOB_ATTRS   0x0009
#define OP_GET_JOBS        0x000A
#define OP_GET_PRINTER_ATTRS 0x000B

/* IPP 状态码（RFC 8011） */
#define ST_OK                 0x0000
#define ST_BAD_REQUEST        0x0400
#define ST_NOT_POSSIBLE       0x0404
#define ST_NOT_FOUND          0x0406
#define ST_FORMAT_UNSUPPORTED 0x040A
#define ST_INTERNAL_ERROR     0x0500
#define ST_OP_NOT_SUPPORTED   0x0501
#define ST_DEVICE_ERROR       0x0502
#define ST_BUSY               0x0503
#define ST_NOT_ACCEPTING      0x0506

/* IPP 值类型标签 */
#define T_UNSUPPORTED  0x10
#define T_NOVALUE      0x13
#define T_INTEGER      0x21
#define T_BOOLEAN      0x22
#define T_ENUM         0x23
#define T_OCTET        0x30
#define T_RESOLUTION   0x32
#define T_RANGE        0x33
#define T_BEGCOL       0x34
#define T_ENDCOL       0x37
#define T_TEXT         0x41
#define T_NAME         0x42
#define T_KEYWORD      0x44
#define T_URI          0x45
#define T_CHARSET      0x47
#define T_LANG         0x48
#define T_MIME         0x49
#define T_MEMBERNAME   0x4A

#define GROUPTAG_OP    0x01
#define GROUPTAG_JOB   0x02
#define GROUPTAG_END   0x03
#define GROUPTAG_PRINTER 0x04

/* ---------------- 作业表 ---------------- */
typedef struct {
    bool used;
    int id;
    int state;            /* 3 pending, 5 processing, 7 canceled, 8 aborted, 9 completed */
    int pages;
    char name[64];
    char user[32];
    uint32_t created, processing, completed;
} ap_job_t;

static ap_job_t s_jobs[JOB_SLOTS];
static int s_next_job_id = 1;
static SemaphoreHandle_t s_state_mutex;
static volatile bool s_cancel;
static volatile int s_cur_job_id;
static volatile bool s_busy;
static volatile int s_conn_count;
static int s_listen_fd = -1;
static char s_uuid_urn[48] = "urn:uuid:67628100-0000-1000-8000-000000000000";
static char s_uuid_txt[40] = "67628100-0000-1000-8000-000000000000";

static uint32_t uptime_sec(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

static void get_ip_str(char *out, size_t cap)
{
    snprintf(out, cap, "192.168.4.1");   /* 未连路由器时的回退值（配网 AP 地址） */
    esp_netif_ip_info_t info;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && esp_netif_get_ip_info(sta, &info) == ESP_OK && info.ip.addr) {
        snprintf(out, cap, IPSTR, IP2STR(&info.ip));
    }
}

static void init_uuid(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_uuid_urn, sizeof s_uuid_urn, "urn:uuid:67628100-0000-1000-8000-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_uuid_txt, sizeof s_uuid_txt, "67628100-0000-1000-8000-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool airprint_is_busy(void) { return s_busy; }

/* ---------------- 作业表操作 ---------------- */
static void job_reset_all(void)
{
    memset(s_jobs, 0, sizeof(s_jobs));
}

static int job_create(const char *name, const char *user, int state)
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    int slot = -1;
    uint32_t oldest_t = 0xFFFFFFFFu;
    int oldest = 0;
    for (int i = 0; i < JOB_SLOTS; i++) {
        if (!s_jobs[i].used) { slot = i; break; }
        if (s_jobs[i].completed && s_jobs[i].completed < oldest_t) {
            oldest_t = s_jobs[i].completed;
            oldest = i;
        }
    }
    if (slot < 0) slot = oldest;
    ap_job_t *j = &s_jobs[slot];
    memset(j, 0, sizeof(*j));
    j->used = true;
    j->id = s_next_job_id++;
    if (s_next_job_id > 999999) s_next_job_id = 1;
    snprintf(j->name, sizeof j->name, "%s", (name && name[0]) ? name : "AirPrint Job");
    snprintf(j->user, sizeof j->user, "%s", (user && user[0]) ? user : "mobile");
    j->state = state;
    j->created = uptime_sec();
    int id = j->id;
    xSemaphoreGive(s_state_mutex);
    return id;
}

static bool job_snapshot(int id, ap_job_t *out)
{
    bool found = false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    for (int i = 0; i < JOB_SLOTS; i++) {
        if (s_jobs[i].used && s_jobs[i].id == id) { *out = s_jobs[i]; found = true; break; }
    }
    xSemaphoreGive(s_state_mutex);
    return found;
}

static void job_set_state(int id, int state)
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    for (int i = 0; i < JOB_SLOTS; i++) {
        if (s_jobs[i].used && s_jobs[i].id == id) {
            s_jobs[i].state = state;
            if (state == 5) s_jobs[i].processing = uptime_sec();
            if (state == 7 || state == 8 || state == 9) {
                s_jobs[i].completed = uptime_sec();
                if (state == 9 && s_jobs[i].pages == 0) s_jobs[i].pages = 1;
            }
            break;
        }
    }
    xSemaphoreGive(s_state_mutex);
}

static const char *job_state_reason(int state)
{
    switch (state) {
    case 3: return "none";
    case 5: return "job-printing";
    case 7: return "job-canceled-by-user";
    case 9: return "job-completed-successfully";
    default: return "aborted-by-system";
    }
}

/* ---------------- 字节构建器 ---------------- */
typedef struct {
    uint8_t *b;
    size_t cap, len;
    bool err;
} bb_t;

static void bb_init(bb_t *b, uint8_t *buf, size_t cap)
{
    b->b = buf; b->cap = cap; b->len = 0; b->err = false;
}

static void bb_bytes(bb_t *b, const void *d, size_t n)
{
    if (b->err || b->len + n > b->cap) { b->err = true; return; }
    memcpy(b->b + b->len, d, n);
    b->len += n;
}

static void bb_u8(bb_t *b, uint8_t v) { bb_bytes(b, &v, 1); }
static void bb_u16(bb_t *b, uint16_t v)
{
    uint8_t x[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    bb_bytes(b, x, 2);
}
static void bb_u32(bb_t *b, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    bb_bytes(b, x, 4);
}

static void bb_attr(bb_t *b, uint8_t tag, const char *name, const void *val, size_t vlen)
{
    size_t nl = name ? strlen(name) : 0;
    if (b->err || b->len + 1 + 2 + nl + 2 + vlen > b->cap) { b->err = true; return; }
    uint8_t *p = b->b + b->len;
    *p++ = tag;
    p[0] = (uint8_t)(nl >> 8); p[1] = (uint8_t)nl; p += 2;
    if (nl) { memcpy(p, name, nl); p += nl; }
    p[0] = (uint8_t)(vlen >> 8); p[1] = (uint8_t)vlen; p += 2;
    if (vlen && val) memcpy(p, val, vlen);
    b->len = (size_t)(p - b->b) + vlen;
}

static void bb_str(bb_t *b, uint8_t tag, const char *name, const char *val)
{
    bb_attr(b, tag, name, val, val ? strlen(val) : 0);
}

static void bb_int_named(bb_t *b, const char *name, int32_t v)
{
    uint8_t x[4] = { (uint8_t)((uint32_t)v >> 24), (uint8_t)((uint32_t)v >> 16),
                     (uint8_t)((uint32_t)v >> 8), (uint8_t)v };
    bb_attr(b, T_INTEGER, name, x, 4);
}
static void bb_int(bb_t *b, const char *name, int32_t v) { bb_int_named(b, name, v); }

static void bb_enum(bb_t *b, const char *name, int32_t v)
{
    uint8_t x[4] = { (uint8_t)((uint32_t)v >> 24), (uint8_t)((uint32_t)v >> 16),
                     (uint8_t)((uint32_t)v >> 8), (uint8_t)v };
    bb_attr(b, T_ENUM, name, x, 4);
}

static void bb_bool(bb_t *b, const char *name, bool v)
{
    uint8_t x = v ? 1 : 0;
    bb_attr(b, T_BOOLEAN, name, &x, 1);
}

static void bb_range(bb_t *b, const char *name, int32_t lo, int32_t hi)
{
    uint8_t x[8] = { (uint8_t)((uint32_t)lo >> 24), (uint8_t)((uint32_t)lo >> 16),
                     (uint8_t)((uint32_t)lo >> 8), (uint8_t)lo,
                     (uint8_t)((uint32_t)hi >> 24), (uint8_t)((uint32_t)hi >> 16),
                     (uint8_t)((uint32_t)hi >> 8), (uint8_t)hi };
    bb_attr(b, T_RANGE, name, x, 8);
}

static void bb_res_named(bb_t *b, uint8_t tag, const char *name, int32_t x, int32_t y)
{
    uint8_t v[9] = { (uint8_t)((uint32_t)x >> 24), (uint8_t)((uint32_t)x >> 16),
                     (uint8_t)((uint32_t)x >> 8), (uint8_t)x,
                     (uint8_t)((uint32_t)y >> 24), (uint8_t)((uint32_t)y >> 16),
                     (uint8_t)((uint32_t)y >> 8), (uint8_t)y, 3 /* dpi */ };
    bb_attr(b, tag, name, v, 9);
}
static void bb_res(bb_t *b, const char *name, int32_t x, int32_t y) { bb_res_named(b, T_RESOLUTION, name, x, y); }

static void bb_novalue(bb_t *b, const char *name) { bb_attr(b, T_NOVALUE, name, NULL, 0); }

/* 1setOf：第一个带名字，后续名字为空 */
static void bb_set_str(bb_t *b, uint8_t tag, const char *name, const char *const *vals, int n)
{
    for (int i = 0; i < n; i++) bb_str(b, tag, i == 0 ? name : "", vals[i]);
}
static void bb_set_int(bb_t *b, uint8_t tag, const char *name, const int32_t *vals, int n)
{
    for (int i = 0; i < n; i++) {
        uint8_t x[4] = { (uint8_t)((uint32_t)vals[i] >> 24), (uint8_t)((uint32_t)vals[i] >> 16),
                         (uint8_t)((uint32_t)vals[i] >> 8), (uint8_t)vals[i] };
        bb_attr(b, tag, i == 0 ? name : "", x, 4);
    }
}

/* 集合（media-col-* / media-size-supported） */
static void col_begin(bb_t *b, const char *name) { bb_attr(b, T_BEGCOL, name, NULL, 0); }
static void col_member(bb_t *b, const char *m) { bb_str(b, T_MEMBERNAME, "", m); }
static void col_end(bb_t *b) { bb_attr(b, T_ENDCOL, "", NULL, 0); }

static void media_col_add(bb_t *b, const char *name)
{
    col_begin(b, name);
    col_member(b, "media-size");
    col_begin(b, "");
    col_member(b, "x-dimension"); bb_int_named(b, "", 21000);
    col_member(b, "y-dimension"); bb_int_named(b, "", 29700);
    col_end(b);
    col_member(b, "media-size-name"); bb_str(b, T_KEYWORD, "", "iso_a4_210x297mm");
    col_member(b, "media-top-margin"); bb_int_named(b, "", 300);
    col_member(b, "media-bottom-margin"); bb_int_named(b, "", 300);
    col_member(b, "media-left-margin"); bb_int_named(b, "", 300);
    col_member(b, "media-right-margin"); bb_int_named(b, "", 300);
    col_member(b, "media-source"); bb_str(b, T_KEYWORD, "", "main");
    col_member(b, "media-type"); bb_str(b, T_KEYWORD, "", "stationery");
    col_end(b);
}

/* ---------------- IPP 请求解析 ---------------- */
typedef struct {
    uint8_t vmaj, vmin;
    uint16_t op;
    uint32_t req_id;
    char format[64];
    char job_name[64];
    char user[32];
    char color_mode[24];
    char media[64];
    char sides[24];
    bool has_job_id;
    int job_id;
    bool last_doc;
    int copies;
    int quality;
    int orientation;
    char printer_uri[96];   /* 请求里的 printer-uri，用于回显 printer-uri-supported */
    /* requested-attributes 各值在 cc->head 中的偏移，零拷贝保存 */
    uint8_t n_req;
    uint16_t req_off[32];
    uint8_t req_len[32];
} ipp_req_t;

static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void copy_str(char *dst, size_t cap, const uint8_t *v, uint16_t vl)
{
    size_t n = vl < (cap - 1) ? vl : (cap - 1);
    memcpy(dst, v, n);
    dst[n] = 0;
}

/* 返回头长度（含 end-of-attributes-tag）；0 = 数据还不完整；-1 = 结构非法 */
static int ipp_scan_header(const uint8_t *b, size_t len)
{
    if (len < 8) return 0;
    size_t p = 8;
    while (p < len) {
        uint8_t tag = b[p++];
        if (tag == GROUPTAG_END) return (int)p;
        if (tag >= 0x01 && tag <= 0x05) continue;
        if (p + 2 > len) return 0;
        uint16_t nl = get16(b + p); p += 2;
        if (p + nl > len) return 0;
        p += nl;
        if (p + 2 > len) return 0;
        uint16_t vl = get16(b + p); p += 2;
        if (p + vl > len) return 0;
        p += vl;
    }
    return 0;
}

static bool ipp_parse_attrs(const uint8_t *b, size_t hlen, ipp_req_t *r)
{
    memset(r, 0, sizeof(*r));
    if (hlen < 8) return false;
    r->vmaj = b[0]; r->vmin = b[1];
    r->op = get16(b + 2);
    r->req_id = get32(b + 4);
    size_t p = 8;
    uint8_t grp = 0;
    while (p < hlen) {
        uint8_t tag = b[p++];
        if (tag == GROUPTAG_END) break;
        if (tag >= 0x01 && tag <= 0x05) { grp = tag; continue; }
        if (p + 2 > hlen) return false;
        uint16_t nl = get16(b + p); p += 2;
        char name[96] = {0};
        size_t nlen = nl < sizeof(name) - 1 ? nl : sizeof(name) - 1;
        if (p + nl > hlen) return false;
        memcpy(name, b + p, nlen);
        p += nl;
        if (p + 2 > hlen) return false;
        uint16_t vl = get16(b + p); p += 2;
        if (p + vl > hlen) return false;
        const uint8_t *v = b + p;
        p += vl;
        if (grp != GROUPTAG_OP && grp != GROUPTAG_JOB) continue;
        if (strcmp(name, "document-format") == 0) {
            copy_str(r->format, sizeof r->format, v, vl);
        } else if (strcmp(name, "job-name") == 0) {
            copy_str(r->job_name, sizeof r->job_name, v, vl);
        } else if (strcmp(name, "requesting-user-name") == 0) {
            copy_str(r->user, sizeof r->user, v, vl);
        } else if (strcmp(name, "print-color-mode") == 0) {
            copy_str(r->color_mode, sizeof r->color_mode, v, vl);
        } else if (strcmp(name, "media") == 0) {
            copy_str(r->media, sizeof r->media, v, vl);
        } else if (strcmp(name, "sides") == 0) {
            copy_str(r->sides, sizeof r->sides, v, vl);
        } else if (strcmp(name, "print-quality") == 0 && vl == 4) {
            r->quality = (int)get32(v);
        } else if (strcmp(name, "copies") == 0 && vl == 4) {
            r->copies = (int)get32(v);
        } else if (strcmp(name, "orientation-requested") == 0 && vl == 4) {
            r->orientation = (int)get32(v);
        } else if (strcmp(name, "job-id") == 0 && vl == 4) {
            r->has_job_id = true;
            r->job_id = (int)get32(v);
        } else if (strcmp(name, "last-document") == 0 && vl == 1) {
            r->last_doc = v[0] != 0;
        } else if (strcmp(name, "printer-uri") == 0) {
            copy_str(r->printer_uri, sizeof r->printer_uri, v, vl);
        } else if (strcmp(name, "requested-attributes") == 0 && vl > 0 && vl < 256) {
            if (r->n_req < sizeof(r->req_off) / sizeof(r->req_off[0])) {
                r->req_off[r->n_req] = (uint16_t)(v - b);
                r->req_len[r->n_req] = (uint8_t)vl;
                r->n_req++;
            }
        }
    }
    return true;
}

/* 把请求 operation 组属性（含 requested-attributes）压成一行日志，便于定位手机端问题 */
static void log_req_attrs(const uint8_t *b, size_t hlen)
{
    char line[420];
    size_t o = 0;
    line[0] = 0;
    size_t p = 8;
    uint8_t grp = 0;
    char last[48] = "";
    while (p < hlen) {
        uint8_t tag = b[p++];
        if (tag == GROUPTAG_END) break;
        if (tag >= 0x01 && tag <= 0x05) { grp = tag; continue; }
        if (p + 2 > hlen) break;
        uint16_t nl = get16(b + p); p += 2;
        if (p + nl > hlen) break;
        if (nl) {
            size_t n = nl < sizeof(last) - 1 ? nl : sizeof(last) - 1;
            memcpy(last, b + p, n);
            last[n] = 0;
        }
        p += nl;
        if (p + 2 > hlen) break;
        uint16_t vl = get16(b + p); p += 2;
        if (p + vl > hlen) break;
        /* requested-attributes 单独逐条完整打印（压缩行里 28 字符截断会丢掉 iOS 真正的请求清单） */
        if (grp == GROUPTAG_OP && strcmp(last, "requested-attributes") == 0 && vl > 0 && vl < 96) {
            char rv[96];
            memcpy(rv, b + p, vl);
            rv[vl] = 0;
            ESP_LOGI(TAG, "  requested-attributes: %s", rv);
        }
        if (grp == GROUPTAG_OP && o + 8 < sizeof(line) && strcmp(last, "requested-attributes") != 0) {
            if (tag >= 0x41 && tag <= 0x4A) {  /* 文本/名字/关键字/URI/charset/lang/mime */
                char val[33];
                size_t vn = vl < sizeof(val) - 1 ? vl : sizeof(val) - 1;
                bool printable = true;
                for (size_t i = 0; i < vn; i++) {
                    uint8_t ch = b[p + i];
                    if (ch < 0x20 || ch > 0x7e) { printable = false; break; }
                }
                if (printable) {
                    memcpy(val, b + p, vn);
                    val[vn] = 0;
                    int w = snprintf(line + o, sizeof(line) - o, "%s%s=%.28s", o ? " " : "", last, val);
                    if (w > 0 && o + (size_t)w < sizeof(line)) o += (size_t)w;
                }
            } else if ((tag == T_INTEGER || tag == T_ENUM || tag == T_BOOLEAN) && vl >= 1 && vl <= 4) {
                uint32_t v = 0;
                for (uint16_t i = 0; i < vl; i++) v = (v << 8) | b[p + i];
                int w = snprintf(line + o, sizeof(line) - o, "%s%s=%u", o ? " " : "", last, (unsigned)v);
                if (w > 0 && o + (size_t)w < sizeof(line)) o += (size_t)w;
            }
        }
        p += vl;
    }
    ESP_LOGI(TAG, "  attrs: %s", line);
}

static bool format_ok(const char *fmt)
{
    if (!fmt || !fmt[0]) return true;   /* 未指定时由 URF 魔数嗅探判定 */
    return strcmp(fmt, "image/urf") == 0 ||
           strcmp(fmt, "application/octet-stream") == 0;
}

/* ---------------- 打印机 / 作业属性 ---------------- */
static bool req_has_kw(const ipp_req_t *r, const uint8_t *base, const char *kw)
{
    size_t kl = strlen(kw);
    for (int i = 0; i < r->n_req; i++) {
        if (r->req_len[i] == kl && memcmp(base + r->req_off[i], kw, kl) == 0) return true;
    }
    return false;
}

/* 按 requested-attributes 过滤完整属性集（RFC 8011 / IPP Everywhere 要求）：
 * - 未给或含 all：返回全部普通属性，但数据库类属性（media-col-database 等）仅在被点名时返回；
 * - 给了列表：只返回被点名的属性（含其 1setOf 后续值与 collection 成员）。 */
static void copy_filtered_attrs(bb_t *out, const bb_t *full, const ipp_req_t *r, const uint8_t *base)
{
    bool all = (r->n_req == 0) || req_has_kw(r, base, "all");
    const uint8_t *f = full->b;
    size_t n = full->len, p = 0;
    while (p < n) {
        size_t start = p;
        uint8_t tag = f[p++];
        if (tag <= 0x0F) { bb_bytes(out, f + start, 1); continue; }
        if (p + 2 > n) break;
        uint16_t nl = get16(f + p); p += 2;
        if (p + nl + 2 > n) break;
        const uint8_t *nm = f + p; p += nl;
        uint16_t vl = get16(f + p); p += 2;
        if (p + vl > n) break;
        p += vl;
        /* 同一属性的后续值（空名字 1setOf 值 / collection 成员与嵌套集合）全部归入该属性 */
        while (p + 5 <= n) {
            uint8_t t2 = f[p];
            if (t2 <= 0x0F) break;
            uint16_t n2 = get16(f + p + 1);
            if (n2 != 0) break;
            uint16_t v2 = get16(f + p + 3);
            if (p + 5 + v2 > n) break;
            p += 5 + v2;
        }
        bool want = false;
        if (nl > 0 && nl < 64) {
            char name[64];
            memcpy(name, nm, nl);
            name[nl] = 0;
            bool is_db = (strcmp(name, "media-col-database") == 0 ||
                          strcmp(name, "finishings-col-database") == 0);
            if (all) want = is_db ? req_has_kw(r, base, name) : true;
            else want = req_has_kw(r, base, name);
        } else if (nl == 0) {
            want = all;
        }
        if (want) bb_bytes(out, f + start, p - start);
    }
}

static void build_printer_attrs(bb_t *b, const char *uri_echo)
{
    char ip[20], uri[96], more[48];
    get_ip_str(ip, sizeof ip);
    /* iOS 用 SRV 主机名（xxx.local.）来问，回显同一 URI 最稳妥；没有请求值再退回 IP */
    if (uri_echo && uri_echo[0]) snprintf(uri, sizeof uri, "%s", uri_echo);
    else snprintf(uri, sizeof uri, "ipp://%s:%d/ipp/print", ip, AIRPRINT_PORT);
    snprintf(more, sizeof more, "http://%s/", ip);
    /* usb_printer_ready() 是无锁在线标志：打印进行中（mutex 被长传输占用）也不会误报离线 */
    bool usb = usb_printer_ready();
    bool busy = print_job_busy() || s_busy;
    int state = !usb ? 5 : (busy ? 4 : 3);
    const char *reason = usb ? "none" : "offline-report";

    bb_str(b, T_URI, "printer-uri-supported", uri);
    bb_str(b, T_KEYWORD, "uri-security-supported", "none");
    bb_str(b, T_KEYWORD, "uri-authentication-supported", "none");
    bb_str(b, T_NAME, "printer-name", "Canon G2810");
    bb_str(b, T_TEXT, "printer-info", "Canon G2810 (ESP32 AirPrint bridge)");
    bb_str(b, T_TEXT, "printer-make-and-model", "Canon G2810");
    bb_str(b, T_TEXT, "printer-location", "");
    bb_str(b, T_URI, "printer-more-info", more);
    bb_str(b, T_URI, "printer-supply-info-uri", more);
    bb_str(b, T_URI, "printer-uuid", s_uuid_urn);
    bb_str(b, T_TEXT, "printer-device-id", "MFG:Canon;MDL:G2810;CMD:BJRaster3;CLS:PRINTER;");
    bb_enum(b, "printer-state", state);
    bb_str(b, T_KEYWORD, "printer-state-reasons", reason);
    bb_str(b, T_TEXT, "printer-state-message", "");
    bb_bool(b, "printer-is-accepting-jobs", usb);
    bb_int(b, "printer-up-time", (int32_t)uptime_sec() + 1);
    bb_int(b, "queued-job-count", busy ? 1 : 0);
    {
        const char *v[] = { "1.1", "2.0" };
        bb_set_str(b, T_KEYWORD, "ipp-versions-supported", v, 2);
    }
    {
        int32_t v[] = { OP_PRINT_JOB, OP_VALIDATE_JOB, OP_CREATE_JOB, OP_SEND_DOCUMENT,
                        OP_CANCEL_JOB, OP_GET_JOB_ATTRS, OP_GET_JOBS, OP_GET_PRINTER_ATTRS };
        bb_set_int(b, T_ENUM, "operations-supported", v, 8);
    }
    bb_str(b, T_CHARSET, "charset-configured", "utf-8");
    bb_str(b, T_CHARSET, "charset-supported", "utf-8");
    bb_str(b, T_LANG, "natural-language-configured", "en-us");
    bb_str(b, T_LANG, "generated-natural-language-supported", "en-us");
    bb_str(b, T_MIME, "document-format-default", "image/urf");
    {
        const char *v[] = { "application/octet-stream", "image/urf" };
        bb_set_str(b, T_MIME, "document-format-supported", v, 2);
    }
    bb_str(b, T_KEYWORD, "pdl-override-supported", "attempted");
    bb_str(b, T_KEYWORD, "compression-supported", "none");
    bb_str(b, T_MIME, "document-format-preferred", "image/urf");
    bb_int(b, "document-password-supported", 0);   /* 0 = 不支持文档口令 */
    bb_str(b, T_KEYWORD, "job-sheets-default", "none");
    bb_str(b, T_KEYWORD, "job-sheets-supported", "none");
    bb_bool(b, "page-ranges-supported", false);
    bb_int(b, "job-priority-default", 50);
    bb_range(b, "job-priority-supported", 1, 100);
    bb_bool(b, "color-supported", true);
    bb_int(b, "copies-default", 1);
    bb_range(b, "copies-supported", 1, 1);
    {
        const char *v[] = { "copies", "finishings", "media", "media-col", "orientation-requested",
                            "print-color-mode", "print-quality", "printer-resolution", "sides" };
        bb_set_str(b, T_KEYWORD, "job-creation-attributes-supported", v, 9);
    }
    bb_str(b, T_KEYWORD, "media-default", "iso_a4_210x297mm");
    {
        const char *v[] = { "iso_a4_210x297mm" };
        bb_set_str(b, T_KEYWORD, "media-supported", v, 1);
        bb_set_str(b, T_KEYWORD, "media-ready", v, 1);
    }
    media_col_add(b, "media-col-default");
    media_col_add(b, "media-col-ready");
    media_col_add(b, "media-col-database");
    {
        const char *v[] = { "media-size", "media-size-name", "media-top-margin", "media-bottom-margin",
                            "media-left-margin", "media-right-margin", "media-source", "media-type" };
        bb_set_str(b, T_KEYWORD, "media-col-supported", v, 8);
    }
    /* media-size-supported：单个 A4 集合 */
    col_begin(b, "media-size-supported");
    col_member(b, "x-dimension"); bb_int_named(b, "", 21000);
    col_member(b, "y-dimension"); bb_int_named(b, "", 29700);
    col_end(b);
    bb_int(b, "media-top-margin-supported", 300);
    bb_int(b, "media-bottom-margin-supported", 300);
    bb_int(b, "media-left-margin-supported", 300);
    bb_int(b, "media-right-margin-supported", 300);
    bb_str(b, T_KEYWORD, "media-source-supported", "main");
    bb_str(b, T_KEYWORD, "media-type-supported", "stationery");
    /* iOS 状态轮询每次都会点名要 printer-input-tray（与 media-source-supported 等长、一一对应）；
     * 缺它会让 PrintKit 认为纸盒信息不完整而反复重查 */
    bb_str(b, T_OCTET, "printer-input-tray",
           "type=sheetFeedAutoRemovableTray;mediafeed=21000;mediaxfeed=29700;maxcapacity=100;level=100;"
           "status=8;name=main;index=1;dimunit=tenThousandthsOfMM;unit=sheets;"
           "medianame=iso_a4_210x297mm;mediatype=stationery;mediacolor=white;");
    bb_enum(b, "finishings-default", 3);           /* 3 = none */
    {
        int32_t v[] = { 3 };
        bb_set_int(b, T_ENUM, "finishings-supported", v, 1);
    }
    bb_enum(b, "orientation-requested-default", 3);
    {
        int32_t v[] = { 3, 4, 5, 6 };
        bb_set_int(b, T_ENUM, "orientation-requested-supported", v, 4);
    }
    bb_str(b, T_KEYWORD, "output-bin-default", "face-up");
    bb_str(b, T_KEYWORD, "output-bin-supported", "face-up");
    bb_str(b, T_OCTET, "printer-output-tray",
           "type=unRemovableBin;maxcapacity=50;remaining=-2;status=0;name=face-up;index=1;unit=sheets;"
           "stackingorder=lastToFirst;pagedelivery=faceUp;offsetstacking=notPresent;");
    bb_str(b, T_KEYWORD, "print-color-mode-default", "color");
    {
        const char *v[] = { "auto", "color", "monochrome" };
        bb_set_str(b, T_KEYWORD, "print-color-mode-supported", v, 3);
    }
    bb_enum(b, "print-quality-default", 4);
    {
        int32_t v[] = { 3, 4, 5 };
        bb_set_int(b, T_ENUM, "print-quality-supported", v, 3);
    }
    bb_res(b, "printer-resolution-default", 600, 600);
    bb_res(b, "printer-resolution-supported", 600, 600);
    {
        const char *v[] = { "V1.4", "CP1", "PQ3-5", "RS600", "SRGB24", "W8", "IS1", "MT1" };
        bb_set_str(b, T_KEYWORD, "urf-supported", v, 8);
    }
    bb_str(b, T_KEYWORD, "sides-default", "one-sided");
    {
        const char *v[] = { "one-sided" };
        bb_set_str(b, T_KEYWORD, "sides-supported", v, 1);
    }
    bb_str(b, T_KEYWORD, "multiple-document-handling-supported", "separate-documents-uncollated-copies");
    bb_bool(b, "multiple-document-jobs-supported", false);
    {
        const char *v[] = { "completed", "not-completed" };
        bb_set_str(b, T_KEYWORD, "which-jobs-supported", v, 2);
    }
    {
        const char *v[] = { "document", "photo" };
        bb_set_str(b, T_KEYWORD, "printer-kind", v, 2);
    }
}

static void build_job_attrs(bb_t *b, const ap_job_t *j, bool full)
{
    char ip[20], uri[64], puri[80];
    get_ip_str(ip, sizeof ip);
    snprintf(uri, sizeof uri, "ipp://%s:%d/jobs/%d", ip, AIRPRINT_PORT, j->id);
    snprintf(puri, sizeof puri, "ipp://%s:%d/ipp/print", ip, AIRPRINT_PORT);
    bb_int(b, "job-id", j->id);
    bb_str(b, T_URI, "job-uri", uri);
    bb_enum(b, "job-state", j->state);
    bb_str(b, T_KEYWORD, "job-state-reasons", job_state_reason(j->state));
    if (!full) return;
    bb_str(b, T_URI, "job-printer-uri", puri);
    bb_str(b, T_NAME, "job-name", j->name);
    bb_str(b, T_NAME, "job-originating-user-name", j->user);
    bb_int(b, "job-impressions-completed", j->pages);
    bb_int(b, "job-media-sheets-completed", j->pages);
    bb_int(b, "time-at-creation", (int32_t)j->created);
    if (j->processing) bb_int(b, "time-at-processing", (int32_t)j->processing);
    else bb_novalue(b, "time-at-processing");
    if (j->completed) bb_int(b, "time-at-completed", (int32_t)j->completed);
    else bb_novalue(b, "time-at-completed");
    bb_int(b, "job-printer-up-time", (int32_t)uptime_sec() + 1);
}

/* ---------------- HTTP 连接 ---------------- */
typedef struct {
    int fd;
    uint8_t rbuf[2048];
    int rpos, rlen;
    bool chunked;
    uint64_t remaining;
    bool body_done;
} conn_t;

typedef struct {
    conn_t c;
    uint8_t head[HEAD_CAP];
    uint8_t resp[RESP_CAP];
    uint8_t pfull[6144];   /* 完整 printer 属性组临时区，供 requested-attributes 过滤 */
} conn_ctx_t;

static int conn_getc(conn_t *c)
{
    if (c->rpos >= c->rlen) {
        int n = recv(c->fd, (char *)c->rbuf, sizeof(c->rbuf), 0);
        if (n <= 0) return -1;
        c->rpos = 0;
        c->rlen = n;
    }
    return c->rbuf[c->rpos++];
}

static int conn_read_line(conn_t *c, char *out, int cap)
{
    int len = 0;
    for (;;) {
        int ch = conn_getc(c);
        if (ch < 0) return -1;
        if (ch == '\n') break;
        if (ch != '\r') {
            if (len < cap - 1) out[len++] = (char)ch;
        }
    }
    out[len] = 0;
    return len;
}

static bool send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len) {
        int n = send(fd, p, len, 0);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* 读取已去 chunk 的请求体：>0 字节数，0 结束，-1 出错 */
static int conn_body_read(conn_t *c, uint8_t *out, size_t cap)
{
    if (c->body_done) return 0;
    if (c->chunked && c->remaining == 0) {
        char line[64];
        if (conn_read_line(c, line, sizeof line) < 0) return -1;
        if (line[0] == 0) {
            if (conn_read_line(c, line, sizeof line) < 0) return -1;
        }
        long sz = strtol(line, NULL, 16);
        if (sz <= 0) {
            char t[64];
            while (conn_read_line(c, t, sizeof t) == 0 && t[0]) {}
            c->body_done = true;
            return 0;
        }
        c->remaining = (uint64_t)sz;
    }
    if (!c->chunked && c->remaining == 0) { c->body_done = true; return 0; }
    if (cap == 0) return 0;
    if (cap > c->remaining) cap = (size_t)c->remaining;
    if (c->rpos >= c->rlen) {
        int n = recv(c->fd, (char *)c->rbuf, sizeof(c->rbuf), 0);
        if (n <= 0) return -1;
        c->rpos = 0;
        c->rlen = n;
    }
    int avail = c->rlen - c->rpos;
    int take = avail < (int)cap ? avail : (int)cap;
    memcpy(out, c->rbuf + c->rpos, (size_t)take);
    c->rpos += take;
    c->remaining -= (uint64_t)take;
    return take;
}

static bool conn_drain_body(conn_t *c, size_t max_bytes)
{
    uint8_t tmp[256];
    size_t total = 0;
    while (!c->body_done) {
        int n = conn_body_read(c, tmp, sizeof(tmp));
        if (n < 0) return false;
        if (n == 0) break;
        total += (size_t)n;
        if (total > max_bytes) return false;
    }
    return true;
}

/* 文档源：先吐出 IPP 头缓冲区里残余的文档字节，再继续读 HTTP 体 */
typedef struct {
    conn_t *c;
    const uint8_t *pre;
    size_t pre_len, pre_pos;
} doc_src_t;

static int doc_read_cb(void *ctx, uint8_t *buf, size_t cap)
{
    doc_src_t *d = (doc_src_t *)ctx;
    if (d->pre_pos < d->pre_len) {
        size_t n = d->pre_len - d->pre_pos;
        if (n > cap) n = cap;
        memcpy(buf, d->pre + d->pre_pos, n);
        d->pre_pos += n;
        return (int)n;
    }
    return conn_body_read(d->c, buf, cap);
}

static int sink_usb(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    return usb_printer_write(data, len) == ESP_OK ? 0 : -1;
}

static uint16_t do_document(doc_src_t *ds, const ipp_req_t *r, int jid)
{
    if (print_job_lock(120000) != ESP_OK) {
        job_set_state(jid, 8);
        return ST_BUSY;
    }
    s_cancel = false;
    s_cur_job_id = jid;
    s_busy = true;
    bool force_mono = (strcmp(r->color_mode, "monochrome") == 0);
    ESP_LOGI(TAG, "job %d start: format=%s color-mode=%s", jid,
             r->format[0] ? r->format : "(sniff)", r->color_mode[0] ? r->color_mode : "default");
    urf_result_t res = urf_print_stream(doc_read_cb, ds, sink_usb, NULL, force_mono, &s_cancel);
    s_busy = false;
    s_cur_job_id = 0;
    print_job_unlock();
    ESP_LOGI(TAG, "job %d finished: %s", jid, urf_result_str(res));
    switch (res) {
    case URF_OK:
        job_set_state(jid, 9);
        return ST_OK;
    case URF_ERR_CANCELED:
        job_set_state(jid, 7);
        return ST_OK;
    case URF_ERR_NOT_URF:
        job_set_state(jid, 8);
        return ST_FORMAT_UNSUPPORTED;
    case URF_ERR_NOMEM:
        job_set_state(jid, 8);
        return ST_INTERNAL_ERROR;
    case URF_ERR_USB:
        usb_printer_recover();
        job_set_state(jid, 8);
        return ST_DEVICE_ERROR;
    default:
        job_set_state(jid, 8);
        return ST_DEVICE_ERROR;
    }
}

/* 组响应：返回 IPP 状态码；正文写入 b（含 8B 头 + op 组 + 业务组 + end） */
static uint16_t ipp_dispatch(conn_ctx_t *cc, ipp_req_t *r, doc_src_t *ds, bb_t *b)
{
    conn_t *c = &cc->c;
    switch (r->op) {
    case OP_GET_PRINTER_ATTRS: {
        bb_t full;
        bb_init(&full, cc->pfull, sizeof cc->pfull);
        bb_u8(b, GROUPTAG_PRINTER);
        build_printer_attrs(&full, r->printer_uri);
        if (full.err) return ST_INTERNAL_ERROR;
        copy_filtered_attrs(b, &full, r, cc->head);
        if (b->err) return ST_INTERNAL_ERROR;
        return ST_OK;
    }

    case OP_VALIDATE_JOB:
        if (!format_ok(r->format)) return ST_FORMAT_UNSUPPORTED;
        if (!usb_printer_ready()) return ST_NOT_ACCEPTING;
        return ST_OK;

    case OP_PRINT_JOB: {
        if (!format_ok(r->format)) return ST_FORMAT_UNSUPPORTED;
        if (!usb_printer_ready()) return ST_NOT_ACCEPTING;
        int jid = job_create(r->job_name, r->user, 3);
        uint16_t st = do_document(ds, r, jid);
        ap_job_t snap;
        if (job_snapshot(jid, &snap)) {
            bb_u8(b, GROUPTAG_JOB);
            build_job_attrs(b, &snap, false);
        }
        return st;
    }

    case OP_CREATE_JOB: {
        if (!format_ok(r->format)) return ST_FORMAT_UNSUPPORTED;
        if (!usb_printer_ready()) return ST_NOT_ACCEPTING;
        int jid = job_create(r->job_name, r->user, 3);
        ap_job_t snap;
        if (job_snapshot(jid, &snap)) {
            bb_u8(b, GROUPTAG_JOB);
            build_job_attrs(b, &snap, false);
        }
        return ST_OK;
    }

    case OP_SEND_DOCUMENT: {
        ap_job_t snap;
        if (!r->has_job_id || !job_snapshot(r->job_id, &snap)) return ST_NOT_FOUND;
        if (snap.state != 3) return ST_NOT_POSSIBLE;
        if (!format_ok(r->format)) return ST_FORMAT_UNSUPPORTED;
        if (!usb_printer_ready()) return ST_NOT_ACCEPTING;
        job_set_state(r->job_id, 5);
        uint16_t st = do_document(ds, r, r->job_id);
        if (job_snapshot(r->job_id, &snap)) {
            bb_u8(b, GROUPTAG_JOB);
            build_job_attrs(b, &snap, false);
        }
        return st;
    }

    case OP_CANCEL_JOB: {
        ap_job_t snap;
        if (!r->has_job_id || !job_snapshot(r->job_id, &snap)) return ST_NOT_FOUND;
        if (s_cur_job_id == r->job_id) s_cancel = true;
        if (snap.state == 3) job_set_state(r->job_id, 7);
        return ST_OK;
    }

    case OP_GET_JOB_ATTRS: {
        ap_job_t snap;
        if (!r->has_job_id || !job_snapshot(r->job_id, &snap)) return ST_NOT_FOUND;
        bb_u8(b, GROUPTAG_JOB);
        build_job_attrs(b, &snap, true);
        return ST_OK;
    }

    case OP_GET_JOBS: {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        for (int i = 0; i < JOB_SLOTS; i++) {
            if (s_jobs[i].used) {
                ap_job_t snap = s_jobs[i];
                bb_u8(b, GROUPTAG_JOB);
                build_job_attrs(b, &snap, true);
            }
        }
        xSemaphoreGive(s_state_mutex);
        return ST_OK;
    }

    default:
        (void)c;
        return ST_OP_NOT_SUPPORTED;
    }
}

static void ipp_begin(bb_t *b, const ipp_req_t *r)
{
    bb_u8(b, r->vmaj ? r->vmaj : 2);
    bb_u8(b, r->vmin ? r->vmin : 0);
    bb_u16(b, 0);  /* 状态码占位，dispatch 后回填 */
    bb_u32(b, r->req_id);
    bb_u8(b, GROUPTAG_OP);
    bb_str(b, T_CHARSET, "attributes-charset", "utf-8");
    bb_str(b, T_LANG, "attributes-natural-language", "en-us");
}

static void handle_ipp(conn_ctx_t *cc, bool *keepalive)
{
    conn_t *c = &cc->c;
    int hlen = 0, hdr_len = 0;
    for (;;) {
        hdr_len = ipp_scan_header(cc->head, (size_t)hlen);
        if (hdr_len > 0) break;
        if (hlen >= HEAD_CAP) { hdr_len = -1; break; }
        int n = conn_body_read(c, cc->head + hlen, (size_t)(HEAD_CAP - hlen));
        if (n <= 0) { hdr_len = -1; break; }
        hlen += n;
    }
    if (hdr_len <= 0) {
        static const char bad[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(c->fd, bad, sizeof(bad) - 1);
        *keepalive = false;
        return;
    }

    ipp_req_t r;
    bool ok = ipp_parse_attrs(cc->head, (size_t)hdr_len, &r);
    if (!ok) {
        static const char bad[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(c->fd, bad, sizeof(bad) - 1);
        *keepalive = false;
        return;
    }
    ESP_LOGI(TAG, "IPP op=0x%04x id=%u fmt=%s cm=%s job=%d", r.op, (unsigned)r.req_id,
             r.format[0] ? r.format : "(none)", r.color_mode[0] ? r.color_mode : "(none)", r.job_id);
    log_req_attrs(cc->head, (size_t)hdr_len);

    doc_src_t ds = { .c = c, .pre = cc->head + hdr_len,
                     .pre_len = (size_t)(hlen - hdr_len), .pre_pos = 0 };
    bb_t b;
    bb_init(&b, cc->resp, RESP_CAP);
    ipp_begin(&b, &r);
    uint16_t status = ipp_dispatch(cc, &r, &ds, &b);

    /* 确认 HTTP 体已消费完；没读完就关连接，避免下一请求错位 */
    bool drained = conn_drain_body(c, 4u * 1024 * 1024);
    if (!drained) *keepalive = false;

    if (b.err) {
        ESP_LOGE(TAG, "IPP response overflow (%u bytes)", (unsigned)b.len);
        status = ST_INTERNAL_ERROR;
        bb_init(&b, cc->resp, RESP_CAP);
        ipp_begin(&b, &r);
    }
    cc->resp[2] = (uint8_t)(status >> 8);
    cc->resp[3] = (uint8_t)status;
    bb_u8(&b, GROUPTAG_END);

    char hdr[192];
    int hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 200 OK\r\nContent-Type: application/ipp\r\nContent-Length: %u\r\n"
                      "Connection: %s\r\n\r\n",
                      (unsigned)b.len, *keepalive ? "keep-alive" : "close");
    bool sent = send_all(c->fd, hdr, (size_t)hl) && send_all(c->fd, b.b, b.len);
    if (!sent) *keepalive = false;
    ESP_LOGI(TAG, "  resp op=0x%04x status=0x%04x body=%u ka=%d sent=%d", r.op, status,
             (unsigned)b.len, *keepalive ? 1 : 0, sent ? 1 : 0);
}

/* 大小写不敏感的子串匹配（newlib 的 strcasestr 非标准，自己写） */
static bool has_ci(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nl) == 0) return true;
    }
    return false;
}

static void conn_task(void *arg)
{
    int fd = (int)(intptr_t)arg;
    conn_ctx_t *cc = heap_caps_malloc(sizeof(conn_ctx_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!cc) cc = malloc(sizeof(conn_ctx_t));
    if (!cc) { close(fd); goto exit_task; }
    memset(cc, 0, sizeof(*cc));
    conn_t *c = &cc->c;
    c->fd = fd;

    for (;;) {
        c->chunked = false;
        c->remaining = 0;
        c->body_done = false;

        char line[256];
        int n = conn_read_line(c, line, sizeof line);
        if (n < 0) break;
        if (n == 0) continue;
        bool http10 = has_ci(line, "HTTP/1.0");
        char method[16] = {0};
        sscanf(line, "%15s", method);
        if (!method[0]) break;

        bool expect_continue = false;
        bool keepalive = !http10;
        char hb[300];
        for (;;) {
            if (conn_read_line(c, hb, sizeof hb) < 0) { keepalive = false; goto done; }
            if (hb[0] == 0) break;
            if (strncasecmp(hb, "Content-Length:", 15) == 0) {
                c->remaining = (uint64_t)strtoull(hb + 15, NULL, 10);
            } else if (strncasecmp(hb, "Transfer-Encoding:", 18) == 0) {
                if (has_ci(hb, "chunked")) c->chunked = true;
            } else if (strncasecmp(hb, "Expect:", 7) == 0) {
                if (has_ci(hb, "100-continue")) expect_continue = true;
            } else if (strncasecmp(hb, "Connection:", 11) == 0) {
                if (has_ci(hb, "close")) keepalive = false;
                else if (has_ci(hb, "keep-alive")) keepalive = true;
            }
        }

        ESP_LOGI(TAG, "HTTP \"%.110s\" cl=%llu chunked=%d expect=%d ka=%d", line,
                 (unsigned long long)c->remaining, c->chunked, expect_continue, keepalive);

        if (strcasecmp(method, "POST") == 0) {
            if (expect_continue) {
                static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                if (!send_all(fd, cont, sizeof(cont) - 1)) { keepalive = false; goto done; }
            }
            handle_ipp(cc, &keepalive);
        } else if (strcasecmp(method, "GET") == 0) {
            char ip[20], body[160];
            get_ip_str(ip, sizeof ip);
            int bl = snprintf(body, sizeof body,
                              "Canon G2810 AirPrint bridge (%s:%d)\n"
                              "Legacy IPP/BJRaster3: http://%s:631/ipp/print\n",
                              ip, AIRPRINT_PORT, ip);
            char hdr[220];
            int hl = snprintf(hdr, sizeof hdr,
                              "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n"
                              "Connection: %s\r\n\r\n", bl, keepalive ? "keep-alive" : "close");
            if (!send_all(fd, hdr, (size_t)hl) || !send_all(fd, body, (size_t)bl)) keepalive = false;
            conn_drain_body(c, 65536);
        } else {
            static const char resp[] = "HTTP/1.1 200 OK\r\nAllow: GET, POST, OPTIONS\r\n"
                                       "Content-Length: 0\r\nConnection: keep-alive\r\n\r\n";
            if (!send_all(fd, resp, sizeof(resp) - 1)) keepalive = false;
            conn_drain_body(c, 65536);
        }
        if (!keepalive) break;
    }

done:
    ESP_LOGI(TAG, "conn close (active=%d)", (int)s_conn_count - 1);
    close(fd);
    free(cc);
exit_task:
    __atomic_sub_fetch(&s_conn_count, 1, __ATOMIC_SEQ_CST);
    vTaskDelete(NULL);
}

static void accept_task(void *arg)
{
    (void)arg;
    for (;;) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof(ca);
        int cfd = accept(s_listen_fd, (struct sockaddr *)&ca, &cl);
        if (cfd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ipstr[16] = "?";
        inet_ntoa_r(ca.sin_addr, ipstr, sizeof ipstr);
        unsigned port = (unsigned)ntohs(ca.sin_port);
        int active = __atomic_add_fetch(&s_conn_count, 1, __ATOMIC_SEQ_CST);
        if (active > CONN_MAX) {
            __atomic_sub_fetch(&s_conn_count, 1, __ATOMIC_SEQ_CST);
            ESP_LOGW(TAG, "conn reject (active=%d > %d) %s:%u", active, CONN_MAX, ipstr, port);
            close(cfd);
            continue;
        }
        ESP_LOGI(TAG, "conn accept %s:%u (active=%d)", ipstr, port, active);
        int opt = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
        struct timeval rtv = { .tv_sec = 120, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        struct timeval stv = { .tv_sec = 30, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
        if (xTaskCreate(conn_task, "ap_conn", CONN_STACK, (void *)(intptr_t)cfd, 5, NULL) != pdPASS) {
            ESP_LOGE(TAG, "create conn task failed");
            __atomic_sub_fetch(&s_conn_count, 1, __ATOMIC_SEQ_CST);
            close(cfd);
        }
    }
}

esp_err_t airprint_server_start(void)
{
    if (!s_state_mutex) s_state_mutex = xSemaphoreCreateMutex();
    if (!s_state_mutex) return ESP_ERR_NO_MEM;
    job_reset_all();
    init_uuid();

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { ESP_LOGE(TAG, "socket: %d", errno); return ESP_FAIL; }
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(AIRPRINT_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind %d: %d", AIRPRINT_PORT, errno);
        close(fd);
        return ESP_FAIL;
    }
    if (listen(fd, 4) != 0) {
        ESP_LOGE(TAG, "listen: %d", errno);
        close(fd);
        return ESP_FAIL;
    }
    s_listen_fd = fd;
    if (xTaskCreate(accept_task, "airprint_acc", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "create accept task failed");
        close(fd);
        s_listen_fd = -1;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "AirPrint IPP server listening on :%d/ipp/print (plain HTTP, no TLS)", AIRPRINT_PORT);
    return ESP_OK;
}

void airprint_get_uuid(char *urn, size_t urn_cap, char *bare, size_t bare_cap)
{
    if (urn && urn_cap) snprintf(urn, urn_cap, "%s", s_uuid_urn);
    if (bare && bare_cap) snprintf(bare, bare_cap, "%s", s_uuid_txt);
}
