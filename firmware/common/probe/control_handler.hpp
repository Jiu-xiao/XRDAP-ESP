// SPDX-License-Identifier: Apache-2.0
#pragma once

// 控制口统一分发器（纯逻辑，可宿主单测）：
//   - 0x40 (Control::kOpDiag)：      探针诊断快照（堆、射频、串口统计）
//   - 0x41 (Control::kOpUartConfig)：目标串口线缆参数查询与设置
//   - 其余操作码：                   委托给无线（RADIO）或 Wi-Fi（WIFI）子处理器
//
// Unified control port dispatcher (pure logic, host-testable):
//   - 0x40 (Control::kOpDiag):       probe diagnostics snapshot (heap, radio, UART)
//   - 0x41 (Control::kOpUartConfig): target UART line-coding query/set
//   - Other opcodes:                 delegated to radio (RADIO) or Wi-Fi (WIFI) handler

#include <cstdint>

#include "xrdap/control/control.hpp"

namespace XrDap
{

/// 控制口分发回调集合 / Callback bundle for ControlDispatcher.
struct ControlHooks
{
  /// 优先子处理器（例如 RadioLink::HandleControl），已处理返回 true / Primary delegate
  /// (e.g., RadioLink::HandleControl); returns true if handled.
  bool (*primary)(void* ctx, const uint8_t* req, uint16_t len, uint8_t* resp,
                  uint16_t cap, uint16_t& out) = nullptr;
  void* primary_ctx = nullptr;

  /// 兜底子处理器（例如 WifiCommand::Control）/ Fallback delegate (e.g. WifiCommand).
  Control::Handler fallback = nullptr;
  void* fallback_ctx = nullptr;

  /// 填充 kOpDiag (0x40) 快照；为空时返回不支持 / Fill kOpDiag (0x40) snapshot.
  void (*fill_diag)(void* ctx, Control::DiagInfo& info) = nullptr;
  void* diag_ctx = nullptr;

  /// 查询当前 UART 配置及状态标志；为空时 0x41 返回不支持 / Query UART config & flags.
  bool (*get_uart_config)(void* ctx, Control::UartConfig& cfg, uint8_t& flags) = nullptr;
  /// 设置 UART 配置，返回生效配置和状态标志；参数非法返回 false / Set UART config.
  bool (*set_uart_config)(void* ctx, const Control::UartConfig& req_cfg,
                          Control::UartConfig& applied_cfg, uint8_t& flags) = nullptr;
  void* uart_ctx = nullptr;
};

/// @brief 通用控制口处理器，签名匹配 Control::Handler / Generic control port handler
///        matching Control::Handler.
uint16_t DispatchControl(void* ctx, const uint8_t* req, uint16_t len, uint8_t* resp,
                         uint16_t cap);

}  // namespace XrDap
