# Only opt-in targets add this component. The board owns the public header;
# esp-sr never becomes a dependency of boards that only use the shared codec.
set(WW_SRCS "../board/wake_word.c")
set(WW_PRIV_REQUIRES board espressif__esp-sr esp_partition esp_timer capabilities)
set(WW_PRIV_INCLUDES "")

if(CONFIG_ITERATE_KIT_WAKE_WORD_ENGINE_CUSTOM_TCN)
  list(APPEND WW_SRCS
    "custom_tcn/wake_word_dsp.c"
    "custom_tcn/wake_word_tcn.c"
    "custom_tcn/wake_word_bundle.c")
  list(APPEND WW_PRIV_INCLUDES "custom_tcn")
  list(APPEND WW_PRIV_REQUIRES esp_http_client mbedtls esp_psram)
elseif(CONFIG_ITERATE_KIT_WW_COEXIST_ITERATE)
  list(APPEND WW_SRCS
    "custom_tcn/wake_word_dsp.c"
    "custom_tcn/wake_word_tcn.c")
  list(APPEND WW_PRIV_INCLUDES "custom_tcn")
endif()

idf_component_register(
  SRCS ${WW_SRCS}
  PRIV_INCLUDE_DIRS ${WW_PRIV_INCLUDES}
  PRIV_REQUIRES ${WW_PRIV_REQUIRES})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
