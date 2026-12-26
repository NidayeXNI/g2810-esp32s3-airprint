/* SPDX-License-Identifier: MIT */
#include "mdns_adv.h"
#include "airprint_server.h"
#include "mdns.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "mdns_adv";

/*
 * AirPrint 发现要求：
 *   1) 发布 _ipp._tcp（端口 6631，指向支持 image/urf 的 AirPrint 服务）；
 *   2) 额外应答子类型 _universal（iOS/macOS 只浏览带该子类型的 IPP 打印机，
 *      否则 iOS 完全不显示、macOS 会要求驱动）；Mopria 用 _print 子类型；
 *   3) TXT 必须含非空 URF= 与 pdl 中的 image/urf，且与 IPP 的 urf-supported 一致；
 *   4) 不声明 TLS（明文 631 类方案实测可用），所以不写 TLS= 也不广播 _ipps。
 */
esp_err_t mdns_adv_start(void)
{
    esp_err_t ret = mdns_init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "mdns_init: %s", esp_err_to_name(ret)); return ret; }
    ESP_ERROR_CHECK(mdns_hostname_set(CONFIG_PRINT_HOSTNAME));
    ESP_ERROR_CHECK(mdns_instance_name_set(AIRPRINT_INSTANCE));
    /* 注意：mdns_instance_name_set 是异步生效的（排队到 mdns 任务），
     * 若下面 mdns_service_add 传 NULL，服务会先以默认主机名注册，导致
     * 紧接着按 AIRPRINT_INSTANCE 查找服务的 subtype_add 报 NOT_FOUND。
     * 因此这里必须显式传实例名。 */

    char uuid_urn[48], uuid_bare[40];
    airprint_get_uuid(uuid_urn, sizeof(uuid_urn), uuid_bare, sizeof(uuid_bare));

    mdns_txt_item_t txt[] = {
        { "txtvers",   "1" },
        { "qtotal",    "1" },
        { "rp",        "ipp/print" },
        { "ty",        "Canon G2810" },
        { "product",   "(Canon G2810)" },
        { "pdl",       "application/octet-stream,image/urf" },
        { "URF",       AIRPRINT_URF_TXT },
        { "Color",     "T" },
        { "Duplex",    "F" },
        { "Copies",    "F" },
        { "Collate",   "F" },
        { "Bind",      "F" },
        { "Punch",     "0" },
        { "Sort",      "F" },
        { "Staple",    "F" },
        { "Scan",      "F" },
        { "Fax",       "F" },
        { "Transparent", "T" },
        { "Binary",    "T" },
        { "TBCP",      "F" },
        { "kind",      "document,photo" },
        { "PaperMax",  "legal-A4" },
        { "UUID",      uuid_bare },
        { "adminurl",  "http://g2810print.local/" },
        { "note",      "Canon G2810 AirPrint" },
        { "priority",  "0" },
        { "usb_MFG",   "Canon" },
        { "usb_MDL",   "G2810" },
        { "print_wfds", "T" },
        { "mopria-certified", "1.3" },
        { "air",       "none" },
    };
    ret = mdns_service_add(AIRPRINT_INSTANCE, "_ipp", "_tcp", AIRPRINT_PORT, txt, sizeof(txt) / sizeof(txt[0]));
    if (ret != ESP_OK) { ESP_LOGE(TAG, "service_add: %s", esp_err_to_name(ret)); return ret; }

    ret = mdns_service_subtype_add_for_host(AIRPRINT_INSTANCE, "_ipp", "_tcp", NULL, "_universal");
    if (ret != ESP_OK) ESP_LOGW(TAG, "subtype _universal: %s", esp_err_to_name(ret));
    ret = mdns_service_subtype_add_for_host(AIRPRINT_INSTANCE, "_ipp", "_tcp", NULL, "_print");
    if (ret != ESP_OK) ESP_LOGW(TAG, "subtype _print: %s", esp_err_to_name(ret));

    ESP_LOGI(TAG, "advertising AirPrint ipp://%s.local:%d/ipp/print (_universal)",
             CONFIG_PRINT_HOSTNAME, AIRPRINT_PORT);
    return ESP_OK;
}
