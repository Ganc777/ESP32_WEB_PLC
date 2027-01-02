# The dashboard page is built by tools\build-web.ps1 into web_app.html.gz and
# embedded into flash: the page then costs no heap and needs no filesystem.
set(TCALL_EMBED)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/web_app.html.gz")
    set(TCALL_EMBED "web_app.html.gz" "pinout.jpg" "donate-qr.png")
    message(STATUS "dashboard page embedded: web_app.html.gz + pinout.jpg + donate-qr.png")
else()
    message(STATUS "web_app.html.gz is not built yet: run tools\\build-web.ps1")
endif()

# The NimBLE port API (nimble_port_init, nimble_port_run, ...) lives in the bt
# host's porting include tree; its depth differs between IDF releases, so keep
# only the directories that exist on this installation.
set(TCALL_NIMBLE_INCLUDES)
foreach(_p
    "${IDF_PATH}/components/bt/host/nimble/porting/nimble/include"
    "${IDF_PATH}/components/bt/host/nimble/nimble/porting/nimble/include"
    "${IDF_PATH}/components/bt/host/nimble/nimble/porting/npl/freertos/include"
    "${IDF_PATH}/components/bt/host/nimble/nimble/nimble/porting/nimble/include"
)
    if(IS_DIRECTORY "${_p}")
        list(APPEND TCALL_NIMBLE_INCLUDES "${_p}")
    endif()
endforeach()

idf_component_register(
    SRCS
        "main.c"
        "backup.c"
        "bt_dash.c"
        "diag.c"
        "eventlog.c"
        "gpio_test.c"
        "logic_engine.c"
        "logbuf.c"
        "modem_sim800.c"
        "notify.c"
        "net_health.c"
        "ota.c"
        "power_ip5306.c"
        "settings.c"
        "sysinfo.c"
        "telemetry_json.c"
        "time_sync.c"
        "thermo1820.c"
        "cmux.c"
        "em_remote.c"
        "tg_remote.c"
        "tg_proxy.c"
        "web_server.c"
        "wifi_net.c"
    INCLUDE_DIRS "."
    EMBED_FILES ${TCALL_EMBED}
    PRIV_INCLUDE_DIRS
        ${TCALL_NIMBLE_INCLUDES}
    REQUIRES
        shared
        esp_psram
        esp_wifi
        esp_event
        esp_netif
        esp_http_server
        esp_http_client
        esp-tls
        mbedtls
        nvs_flash
        bt
        json
        esp_driver_uart
        esp_driver_gpio
        esp_driver_i2c
        esp_adc
        esp_driver_dac
        esp_coex
        spi_flash
        esp_timer
        esp_app_format
        esp_partition
        app_update
        lwip
        freertos
)
