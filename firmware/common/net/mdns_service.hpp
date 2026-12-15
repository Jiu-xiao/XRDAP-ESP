// SPDX-License-Identifier: Apache-2.0
#pragma once

// 用 mDNS 在局域网广播探针：服务 _xrdap._tcp（端口即 TCP DAP 端口），主机名
// xrdap-xxxxxx.local，TXT 记录含序列号、芯片和固件版本。上位机靠它找到 Wi-Fi 上的探针，
// OpenOCD 也可以直接写 cmsis-dap tcp host xrdap-xxxxxx.local。
//
// Advertises the probe on the LAN via mDNS: service _xrdap._tcp (on the TCP DAP port),
// host name xrdap-xxxxxx.local, and TXT records with serial, chip and firmware version.
// Host tools use it to find Wi-Fi probes; OpenOCD can also use
// "cmsis-dap tcp host xrdap-xxxxxx.local" directly.

#include <cstdint>

namespace XrDap
{

/// @brief 启动 mDNS 广播 / Start mDNS advertising.
/// @param chip 写入 TXT 的芯片名，例如 "esp32c3"，需长期有效 / Chip name for the TXT
///        record, e.g. "esp32c3"; must stay valid.
/// @param port TCP DAP 端口 / TCP DAP port.
/// @param uart_port Wi-Fi Raw TCP 串口透传端口（0 表示不广播）/ Raw TCP UART port (0 to
///        omit uart_port TXT).
/// @note 在 Wi-Fi 协议栈启动后调用一次，拿到 IP 后才开始应答 / Call once after the Wi-Fi
///       stack is up; answers begin once an IP is obtained.
/// @return 失败时返回 false；探针仍可按 IP 使用 / False on failure; the probe can still
///         be reached by IP.
bool MdnsStart(const char* chip, uint16_t port, uint16_t uart_port = 0U);

}  // namespace XrDap
