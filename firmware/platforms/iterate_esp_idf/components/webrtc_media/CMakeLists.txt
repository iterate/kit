idf_component_register(
  SRCS
    webrtc_media.c
  INCLUDE_DIRS include
  REQUIRES
    esp_peer
    esp_audio_codec
    freertos
    log)

target_compile_features(${COMPONENT_LIB} PUBLIC c_std_99)
target_compile_options(${COMPONENT_LIB} PRIVATE
  -Wall
  -Wextra
  -Werror
  -Wno-pedantic)
