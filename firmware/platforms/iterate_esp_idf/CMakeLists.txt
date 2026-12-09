idf_component_register(
  SRCS
    audio_url_stream.c
    configuration.c
    device_audio_ws.c
    esp_tls_stream.c
    reset_reason.c
    restart_note.c
    itx_transport.c
    system_update.c
  INCLUDE_DIRS include
  REQUIRES
    app_update
    audio
    core
    esp_app_format
    esp_event
    esp_http_client
    esp_https_ota
    esp_netif
    esp_partition
    esp-tls
    esp_timer
    esp_wifi
    lwip
    mbedtls
    nvs_flash
    webrtc_media)

target_compile_features(${COMPONENT_LIB} PUBLIC c_std_99)
target_compile_options(${COMPONENT_LIB} PRIVATE
  -Wall
  -Wextra
  -Werror
  -Wno-pedantic)
