include("${CMAKE_CURRENT_LIST_DIR}/../../common/common.cmake")
set(ESP32SX_SRCS "main.cpp" "hold_button.cpp" "jtag_service.cpp" "status_led.cpp"
                 "status_panel.cpp" "swd_fast.cpp" "uart_service.cpp")
if(IDF_TARGET STREQUAL "esp32s3")
    list(APPEND ESP32SX_SRCS "esp_raw_transceiver.cpp" "radio_store.cpp")
endif()
idf_component_register(SRCS ${ESP32SX_SRCS} ${XRDAP_COMMON_SRCS}
                       INCLUDE_DIRS "." ${XRDAP_COMMON_INCLUDES}
                       REQUIRES ${XRDAP_COMMON_REQUIRES}
                       LDFRAGMENTS "../../common/linker.lf")
