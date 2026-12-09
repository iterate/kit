# Audio is a separate link unit so targets without audio never acquire its
# implementations, platform frameworks, or transitive dependencies. The
# portable module contains only the two interfaces and the fail-closed passthrough
# processor; concrete codec drivers remain in platform modules.
set(ITERATE_KIT_AUDIO_SOURCES
  src/aec_capture_bridge.c
  src/aec_reference_scaler.c
  src/audio_codec.c
  src/audio_processor.c
  src/ogg_vorbis_stream.c
  src/pcm_format.c
  src/pcm_high_pass.c
  src/starvation_ledger.c
  src/stb_vorbis_wrap.c)

if(COMMAND idf_component_register)
  idf_component_register(
    SRCS ${ITERATE_KIT_AUDIO_SOURCES}
    INCLUDE_DIRS include
    REQUIRES core)
  set(ITERATE_KIT_AUDIO_TARGET ${COMPONENT_LIB})
else()
  add_library(iterate-kit-audio STATIC ${ITERATE_KIT_AUDIO_SOURCES})
  target_include_directories(iterate-kit-audio PUBLIC include)
  target_link_libraries(iterate-kit-audio PUBLIC iterate-kit-core m)
  set(ITERATE_KIT_AUDIO_TARGET iterate-kit-audio)
endif()

target_compile_features(${ITERATE_KIT_AUDIO_TARGET} PUBLIC c_std_11)
target_compile_options(${ITERATE_KIT_AUDIO_TARGET} PRIVATE
  -Wall
  -Wextra
  -Werror)
# Public-domain third_party/stb_vorbis.c compiles in its own unit with relaxed warnings.
set_source_files_properties(src/stb_vorbis_wrap.c PROPERTIES
  COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare;-Wno-type-limits;-Wno-shadow;-Wno-implicit-fallthrough")
