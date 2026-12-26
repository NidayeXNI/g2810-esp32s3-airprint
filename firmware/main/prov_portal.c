/* SPDX-License-Identifier: MIT */
/*
 * SoftAP 配网门户：
 *   - AP SSID: G2810-Print-Setup, IP: 192.168.4.1 (开放网络)
 *   - GET  /            配网页面
 *   - GET  /api/status  当前 Wi-Fi / USB 状态 (JSON)
 *   - GET  /api/scan    扫描附近 2.4G Wi-Fi (JSON)
 *   - POST /api/config  {ssid, password} -> 保存 NVS 并连接 STA
 *   - POST /api/forget  清除 NVS 凭据并断开 STA
 * 凭据保存在 NVS namespace "g2810wifi"，掉电不丢失。
 */
#include "prov_portal.h"
#include "usb_printer.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "prov";
#define NVS_NS      "g2810wifi"
#define NVS_KEY_SSID "ssid"
#define NVS_KEY_PASS "pass"
#define HTTP_PORT   80

/* ---------------- NVS ---------------- */
esp_err_t prov_load_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t s = ssid_len, p = pass_len;
    err = nvs_get_str(h, NVS_KEY_SSID, ssid, &s);
    if (err == ESP_OK) err = nvs_get_str(h, NVS_KEY_PASS, pass, &p);
    nvs_close(h);
    return err;
}

esp_err_t prov_save_wifi(const char *ssid, const char *pass)
{
    if (!ssid || !*ssid) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_PASS, pass ? pass : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t prov_clear_wifi(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_erase_key(h, NVS_KEY_SSID);
    nvs_erase_key(h, NVS_KEY_PASS);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

bool prov_has_saved_wifi(void)
{
    char ssid[33] = {0}, pass[65] = {0};
    return prov_load_wifi(ssid, sizeof(ssid), pass, sizeof(pass)) == ESP_OK && ssid[0] != 0;
}

void prov_get_connected_ssid(char *out, size_t len)
{
    if (!out || !len) return;
    out[0] = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        size_t n = strlen((const char *)ap.ssid);
        if (n >= len) n = len - 1;
        memcpy(out, ap.ssid, n);
        out[n] = 0;
    }
}

/* ---------------- HTTP 工具 ---------------- */
static void set_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

static esp_err_t h_options(httpd_req_t *req)
{
    set_cors(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    set_cors(req);
    if (!text) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json fail");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text);
    free(text);
    return err;
}

static esp_err_t read_body(httpd_req_t *req, char *buf, size_t cap)
{
    /* 注意：httpd_req_get_hdr_value_len 返回的是头「值的字符串长度」，
     * 不是 Content-Length 表示的字节数！必须取字符串再 strtoul 转换。 */
    char clen_str[16] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Length", clen_str, sizeof(clen_str)) != ESP_OK)
        return ESP_ERR_INVALID_SIZE;
    size_t total = (size_t)strtoul(clen_str, NULL, 10);
    ESP_LOGI(TAG, "read_body Content-Length=%u (hdr_str='%s')", (unsigned)total, clen_str);
    if (total == 0 || total >= cap) return ESP_ERR_INVALID_SIZE;
    size_t got = 0;
    while (got < total) {
        int n = httpd_req_recv(req, buf + got, (int)(total - got));
        if (n <= 0) return ESP_FAIL;
        got += (size_t)n;
    }
    buf[got] = 0;
    return ESP_OK;
}

/* 统一返回 JSON 错误，避免前端 r.json() 抛出解析异常 */
static esp_err_t send_err_json(httpd_req_t *req, bool server_err, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg);
    httpd_resp_set_status(req, server_err ? "500 Internal Server Error" : "400 Bad Request");
    return send_json(req, root);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < cap; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]), lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (src[i] == '+') dst[j++] = ' ';
        else dst[j++] = src[i];
    }
    dst[j] = 0;
}

/* 兼容 application/x-www-form-urlencoded: ssid=...&password=... */
static bool parse_form_body(const char *body, char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    const char *p = body;
    bool found = false;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        char pair[256];
        if (len >= sizeof(pair)) len = sizeof(pair) - 1;
        memcpy(pair, p, len);
        pair[len] = 0;
        const char *eq = strchr(pair, '=');
        if (eq) {
            char key[32];
            size_t klen = (size_t)(eq - pair);
            if (klen >= sizeof(key)) klen = sizeof(key) - 1;
            memcpy(key, pair, klen);
            key[klen] = 0;
            if (strcmp(key, "ssid") == 0) {
                url_decode(eq + 1, ssid, ssid_cap);
                found = true;
            } else if (strcmp(key, "password") == 0) {
                url_decode(eq + 1, pass, pass_cap);
            }
        }
        p = amp ? amp + 1 : NULL;
    }
    return found;
}

/* ----------------  handlers ---------------- */
static esp_err_t h_status(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ap_ssid", PROV_AP_SSID);
    cJSON_AddStringToObject(root, "ap_ip", PROV_AP_IP);

    char ssid[33] = {0};
    prov_get_connected_ssid(ssid, sizeof(ssid));
    cJSON_AddBoolToObject(root, "connected", ssid[0] != 0);
    cJSON_AddStringToObject(root, "sta_ssid", ssid);

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    char ip[16] = "";
    if (sta && esp_netif_get_ip_info(sta, &info) == ESP_OK && info.ip.addr != 0) {
        esp_ip4addr_ntoa(&info.ip, ip, sizeof(ip));
    }
    cJSON_AddStringToObject(root, "sta_ip", ip);
    cJSON_AddBoolToObject(root, "usb_ready", usb_printer_ready());
    cJSON_AddStringToObject(root, "ipp_url", "ipp://g2810print.local:631/ipp/print");
    return send_json(req, root);
}

static esp_err_t h_scan(httpd_req_t *req)
{
    wifi_scan_config_t cfg = {
        .ssid = NULL, .bssid = NULL, .channel = 0,
        .show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", esp_err_to_name(err));
        return send_json(req, root);
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 40) n = 40;
    wifi_ap_record_t *list = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
    if (!list) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    esp_wifi_scan_get_ap_records(&n, list);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < n; i++) {
        if (list[i].ssid[0] == 0) continue;
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", (const char *)list[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", list[i].rssi);
        cJSON_AddNumberToObject(item, "channel", list[i].primary);
        cJSON_AddNumberToObject(item, "auth", list[i].authmode);
        cJSON_AddItemToArray(arr, item);
    }
    free(list);
    return send_json(req, root);
}

static esp_err_t h_config(httpd_req_t *req)
{
    char body[2048];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        ESP_LOGW(TAG, "config read_body failed");
        return send_err_json(req, false, "bad body");
    }
    ESP_LOGI(TAG, "config POST body=[%s]", body);

    /* 跳过 UTF-8 BOM 与首尾空白 */
    char *p = body;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;

    char ssid_buf[64] = {0}, pass_buf[128] = {0};
    const char *ssid = NULL;
    const char *pass = "";
    cJSON *j = cJSON_Parse(p);
    if (j) {
        cJSON *js = cJSON_GetObjectItemCaseSensitive(j, "ssid");
        cJSON *jp = cJSON_GetObjectItemCaseSensitive(j, "password");
        if (cJSON_IsString(js)) {
            snprintf(ssid_buf, sizeof(ssid_buf), "%s", js->valuestring);
            ssid = ssid_buf;
        }
        if (cJSON_IsString(jp)) {
            snprintf(pass_buf, sizeof(pass_buf), "%s", jp->valuestring);
            pass = pass_buf;
        }
        cJSON_Delete(j);
    } else {
        const char *ep = cJSON_GetErrorPtr();
        ESP_LOGW(TAG, "bad json at offset %d: [%.80s]",
                 ep ? (int)(ep - p) : -1, ep ? ep : "");
        if (parse_form_body(p, ssid_buf, sizeof(ssid_buf), pass_buf, sizeof(pass_buf))) {
            ssid = ssid_buf;
            pass = pass_buf;
            ESP_LOGI(TAG, "parsed as form-urlencoded");
        } else {
            return send_err_json(req, false, "bad json");
        }
    }

    if (!ssid || !*ssid || strlen(ssid) > 32 || strlen(pass) > 63) {
        return send_err_json(req, false, "invalid ssid/pass");
    }

    esp_err_t err = prov_save_wifi(ssid, pass);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs save failed: %s", esp_err_to_name(err));
        return send_err_json(req, true, "nvs fail");
    }
    wifi_config_t sta = {0};
    size_t slen = strlen(ssid);
    if (slen > sizeof(sta.sta.ssid) - 1) slen = sizeof(sta.sta.ssid) - 1;
    memcpy(sta.sta.ssid, ssid, slen);
    size_t plen = strlen(pass);
    if (plen > sizeof(sta.sta.password) - 1) plen = sizeof(sta.sta.password) - 1;
    memcpy(sta.sta.password, pass, plen);
    sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    esp_wifi_disconnect();
    esp_wifi_connect();
    ESP_LOGI(TAG, "saved wifi: %s, connecting...", ssid);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "ssid", ssid);
    cJSON_AddStringToObject(root, "message", "已保存，正在连接路由器");
    return send_json(req, root);
}

static esp_err_t h_forget(httpd_req_t *req)
{
    prov_clear_wifi();
    esp_wifi_disconnect();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "message", "已清除 Wi-Fi 配置，可重新配网");
    return send_json(req, root);
}

static const char *PORTAL_HTML =
    "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>G2810 无线打印 · Wi-Fi 配网</title>"
    "<style>body{font-family:system-ui,sans-serif;margin:0;padding:20px;background:#f4f6f9;color:#1b2330}"
    ".c{max-width:460px;margin:auto;background:#fff;border-radius:14px;padding:22px;box-shadow:0 4px 20px #0001}"
    "h1{font-size:20px;margin:0 0 6px}p{font-size:13px;color:#667;line-height:1.5}"
    "label{display:block;font-size:13px;margin:14px 0 6px;font-weight:600}"
    "select,input{width:100%;box-sizing:border-box;padding:11px;border:1px solid #d5dce6;border-radius:9px;font-size:15px}"
    "button{width:100%;margin-top:14px;padding:12px;border:0;border-radius:9px;background:#0b6efd;color:#fff;font-size:15px;font-weight:600}"
    "button.sec{background:#eef2f8;color:#334}.msg{margin-top:12px;font-size:13px;min-height:20px;color:#0a7}"
    ".bad{color:#d33}</style></head><body><div class='c'>"
    "<h1>Canon G2810 无线打印桥</h1>"
    "<p>选择家里 2.4GHz Wi-Fi，输入密码后保存，开发板会自动连接路由器。</p>"
    "<label>附近 Wi-Fi</label><select id='ssid'><option value=''>点击「扫描」获取列表</option></select>"
    "<button type='button' class='sec' id='btnScan'>扫描 Wi-Fi</button>"
    "<label>Wi-Fi 密码</label><input id='pass' type='password' placeholder='输入密码（开放网络可留空）'>"
    "<button type='button' id='btnSave'>保存并连接</button>"
    "<div class='msg' id='msg'></div>"
    "<p style='margin-top:14px'><a href='/console' style='display:block;text-align:center;padding:12px;border-radius:9px;background:#0f9d68;color:#fff;text-decoration:none;font-weight:600'>打开打印控制台</a></p>"
    "<p style='margin-top:14px;font-size:12px;color:#889'>本页仅用于 Wi-Fi 配网；打印控制台在 <b>http://设备IP/console</b>（ESP32 连上路由器后，用它的局域网 IP 访问；也可点上方按钮）。<br>如需重新配网，在控制台点「重新配网」。</p>"
    "</div><script>"
    "const $=id=>document.getElementById(id);const msg=t=>{$('msg').textContent=t;$('msg').className='msg'+(t.indexOf('失败')>=0?' bad':'')};"
    "async function scan(){msg('正在扫描…');try{const r=await fetch('/api/scan');const d=await r.json();"
    "if(!d.ok){msg('扫描失败：'+d.error);return;}"
    "const s=$('ssid');s.innerHTML='';(d.networks||[]).forEach(n=>{const o=document.createElement('option');o.value=n.ssid;"
    "o.textContent=n.ssid+'  ('+n.rssi+' dBm'+(n.auth===0?' · 开放':'')+')';s.appendChild(o)});"
    "if(!s.options.length)msg('未发现网络，请确认路由器开启 2.4GHz');else msg('发现 '+s.options.length+' 个网络');"
    "}catch(e){msg('扫描失败：'+e.message)}}"
    "async function save(){const ssid=$('ssid').value,password=$('pass').value;"
    "if(!ssid){msg('请先选择 Wi-Fi');return;}msg('保存中…');"
    "try{const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},"
    "body:JSON.stringify({ssid,password})});const t=await r.text();let d={};"
    "try{d=JSON.parse(t)}catch(e){msg('保存失败：服务端返回 '+t);return;}"
    "msg(r.ok&&d.ok?'已保存，正在连接 '+ssid+'…请稍后查看状态':'保存失败：'+(d.error||t));"
    "}catch(e){msg('保存失败：'+e.message)}}"
    "$('btnScan').onclick=scan;$('btnSave').onclick=save;scan();"
    "</script></body></html>";

static esp_err_t h_index(httpd_req_t *req)
{
    set_cors(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, PORTAL_HTML);
}

/* 内嵌的单文件打印控制台（main/console.html，构建时由 EMBED_TXTFILES 打包） */
extern const char console_html_start[] asm("_binary_console_html_start");
extern const char console_html_end[]   asm("_binary_console_html_end");

static esp_err_t h_console(httpd_req_t *req)
{
    size_t len = (size_t)(console_html_end - console_html_start);
    if (len > 0 && console_html_start[len - 1] == '\0') len--;   /* 去掉 EMBED 追加的结尾 NUL */
    set_cors(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, console_html_start, (ssize_t)len);
}

esp_err_t prov_portal_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = HTTP_PORT;
    cfg.ctrl_port   = 32768;   /* 与 IPP 服务共用芯片时必须错开 httpd 内部控制端口 */
    cfg.stack_size = 12288;
    cfg.max_uri_handlers = 12;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    httpd_handle_t server = NULL;
    esp_err_t ret = httpd_start(&server, &cfg);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(ret)); return ret; }

    const httpd_uri_t uris[] = {
        { "/",           HTTP_GET,  h_index,  NULL },
        { "/console",    HTTP_GET,  h_console, NULL },
        { "/console.html", HTTP_GET, h_console, NULL },
        { "/api/status", HTTP_GET,  h_status, NULL },
        { "/api/scan",   HTTP_GET,  h_scan,   NULL },
        { "/api/config", HTTP_POST, h_config, NULL },
        { "/api/forget", HTTP_POST, h_forget, NULL },
        { "/api/config", HTTP_OPTIONS, h_options, NULL },
        { "/api/forget", HTTP_OPTIONS, h_options, NULL },
        { "/api/scan",   HTTP_OPTIONS, h_options, NULL },
        { "/api/status", HTTP_OPTIONS, h_options, NULL },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ret = httpd_register_uri_handler(server, &uris[i]);
        if (ret != ESP_OK) { ESP_LOGE(TAG, "register %s: %s", uris[i].uri, esp_err_to_name(ret)); return ret; }
    }
    ESP_LOGI(TAG, "portal ready: http://%s (SSID %s)", PROV_AP_IP, PROV_AP_SSID);
    return ESP_OK;
}
