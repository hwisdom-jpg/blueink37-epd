idf_component_register(
    SRCS
        "main.c"
        "epd_jd7601.c"
        "net_server.c"
        "frame_buffer.c"
        "ota_server.c"
        "ota_progress.c"
        "ssh_server.c"
        "ssh_commands.c"
    INCLUDE_DIRS "."
    EMBED_FILES "index.html"
    REQUIRES
        driver
        esp_timer
        nvs_flash
        esp_netif
        lwip
        esp_wifi
        esp_http_server
        app_update
        esp_app_format
        mdns
        esp_hw_support
        wolfssl
        wolfssh
)
