set (COMPONENT_SRCS "OpenMic.c" "ble.c" "fft.c" "settings.c")
set (COMPONENT_REQUIRES "ESP32-RevK" "ESP32-SIP" "ESP32-IR" "fatfs" "driver" "esp_driver_sdmmc" "esp_adc" "tinyusb" "sdmmc" "bt")


if("$ENV{SUFFIX}" MATCHES ".*-MT.*")

list(APPEND COMPONENT_REQUIRES "esp_matter")
list(APPEND COMPONENT_SRCS "matter_main.cpp")

set(PRIV_REQUIRES_LIST esp_matter esp_matter_console)

idf_component_register(
	SRCS ${COMPONENT_SRCS}
	REQUIRES ${COMPONENT_REQUIRES}
	SRC_DIRS          "."
	PRIV_INCLUDE_DIRS  "."
	PRIV_REQUIRES      ${PRIV_REQUIRES_LIST})

set_property(TARGET ${COMPONENT_LIB} PROPERTY CXX_STANDARD 14)
target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")

else()

register_component ()

endif()


# ESP-SR bb552f1a559396a17681299cb3e199a0f1a4520a, standalone ESP32-S3 WebRTC VAD.
target_link_libraries(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/vad/libesp_audio_processor.a")
