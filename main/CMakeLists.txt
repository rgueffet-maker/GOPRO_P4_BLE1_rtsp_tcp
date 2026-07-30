idf_component_register(
    SRCS
        "eth_hello_main.c"
        "gopro_ble.c"
        "rtmp_ingest.c"
        "rtsp_bridge.cpp"

    INCLUDE_DIRS
        "."

    REQUIRES
        nvs_flash
        bt

    PRIV_REQUIRES
        app_update
        esp_http_server
        esp_http_client
        esp_eth
        esp_wifi
        esp_netif
        lwip
        espressif__esp_media_protocols
        espressif__media_lib_sal
)