# 电脑上运行的单元测试：只编译不依赖 ESP-IDF 的纯逻辑（命令行、0x86、TCP 帧、状态灯
# 输入、串口复用）。
#   cmake -S firmware/tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests
#
# Unit tests that run on a PC: only the pure logic without ESP-IDF is compiled (console,
# 0x86, TCP framing, status light inputs, serial multiplexing).
cmake_minimum_required(VERSION 3.16)
project(xrdap_esp_tests CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMMON ${CMAKE_CURRENT_LIST_DIR}/../common)
set(CORE ${CMAKE_CURRENT_LIST_DIR}/../../third_party/xrdap-core)
set(LIBXR_DIR ${CMAKE_CURRENT_LIST_DIR}/../../third_party/libxr)

# Core 的命令号取自 libxr 的 CMSIS-DAP 定义，所以测试也要 libxr 的头文件 / Core takes its
# command ids from libxr's CMSIS-DAP definitions, so the tests need libxr's headers too.
set(LIBXR_SYSTEM linux)
set(LIBXR_DRIVER linux)
add_subdirectory("${LIBXR_DIR}" libxr EXCLUDE_FROM_ALL)
file(GLOB_RECURSE LIBXR_DAP_HEADERS "${LIBXR_DIR}/src/driver/usb/device/dap/*.hpp")
foreach(header ${LIBXR_DAP_HEADERS})
  get_filename_component(dir "${header}" DIRECTORY)
  list(APPEND LIBXR_DAP_DIRS "${dir}")
endforeach()
list(REMOVE_DUPLICATES LIBXR_DAP_DIRS)

add_executable(xrdap_esp_tests
    main.cpp
    test_console.cpp
    test_wifi_command.cpp
    test_wifi_posted.cpp
    test_dap_tcp.cpp
    test_link_state.cpp
    test_hold_button_fsm.cpp
    test_rmlink_led.cpp
    test_timer_deadline.cpp
    test_serial_mux.cpp
    test_uart_router.cpp
    ${COMMON}/console/console_core.cpp
    ${COMMON}/net/wifi_command.cpp
    ${COMMON}/probe/control_handler.cpp
    ${COMMON}/probe/rmlink_led.cpp)
target_include_directories(xrdap_esp_tests PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${COMMON}/console
    ${COMMON}/net
    ${COMMON}/probe
    ${COMMON}/serial
    ${CMAKE_CURRENT_LIST_DIR}/freertos
    ${CORE}
    ${LIBXR_DAP_DIRS})
target_link_libraries(xrdap_esp_tests PRIVATE xr)
if(MSVC)
  target_compile_options(xrdap_esp_tests PRIVATE /utf-8 /W4 /WX)
else()
  target_compile_options(xrdap_esp_tests PRIVATE -Wall -Wextra -Werror)
endif()

enable_testing()
add_test(NAME xrdap_esp_tests COMMAND xrdap_esp_tests)

if(UNIX)
  add_executable(xrdap_socket_tests test_socket_io.cpp)
  target_include_directories(xrdap_socket_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/posix" "${COMMON}/net")
  target_compile_options(xrdap_socket_tests PRIVATE -Wall -Wextra -Werror)
  add_test(NAME xrdap_socket_tests COMMAND xrdap_socket_tests)
  set_tests_properties(xrdap_socket_tests PROPERTIES TIMEOUT 15)

  add_executable(xrdap_uart_tcp_tests test_uart_tcp.cpp)
  target_include_directories(xrdap_uart_tcp_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/posix"
      "${COMMON}/net"
      "${COMMON}/serial"
      "${CORE}")
  target_link_libraries(xrdap_uart_tcp_tests PRIVATE xr pthread)
  target_compile_options(xrdap_uart_tcp_tests PRIVATE -Wall -Wextra -Werror)
  add_test(NAME xrdap_uart_tcp_tests COMMAND xrdap_uart_tcp_tests)
  set_tests_properties(xrdap_uart_tcp_tests PROPERTIES TIMEOUT 15)
endif()
