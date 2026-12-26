idf_component_register(
    SRCS
        "app_main.c"
        "usb_printer.c"
        "ivec.c"
        "bjr520.c"
        "ipp_server.c"
        "urf_print.c"
        "airprint_server.c"
        "mdns_adv.c"
        "prov_portal.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "console.html"
    REQUIRES
        nvs_flash esp_wifi esp_netif esp_event
        esp_http_server mdns esp_timer json
        esp_psram esp_system log freertos
        usb
)
