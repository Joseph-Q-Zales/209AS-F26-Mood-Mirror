idf_component_register(SRCS "walkup_main.cc" "walkup_controller.cc" "dashboard.cc" "dashboard_wifi.cc" "ha_relay.cc" "core.cc" "vision.cc" "neodriver.cc"
 INCLUDE_DIRS "."
 EMBED_TXTFILES "dashboard.html"
 REQUIRES app_update esp_http_server esp_driver_usb_serial_jtag esp32-camera esp-tflite-micro human_face_detect esp-dl button esp_driver_gpio esp_driver_i2c esp_timer esp_psram esp_wifi esp_event esp_netif esp_http_client nvs_flash mbedtls
 EMBED_FILES "../models/expression.tflite")
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

# Preserve the arithmetic used to validate camera preprocessing on the host.
set_source_files_properties(vision.cc PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
set_property(SOURCE vision.cc core.cc APPEND PROPERTY COMPILE_OPTIONS "-O3")
set(model "${CMAKE_CURRENT_LIST_DIR}/../models/expression.tflite")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${model}")
file(SHA256 "${model}" MOOD_MODEL_HASH)
if(NOT MOOD_MODEL_HASH STREQUAL "46fdf375a6ad24d6a8eede446e341cb3b5365515d769fb6729d25ca5c543152e")
    message(FATAL_ERROR "Expected the class-balanced Trial 52 model")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE MOOD_MODEL_SHA256="${MOOD_MODEL_HASH}")
