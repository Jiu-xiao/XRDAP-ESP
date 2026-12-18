// SPDX-License-Identifier: Apache-2.0
#pragma once

// 板上按键（按下接地，用内部上拉），长按时调用一次回调。用于 Lite 板和 S2 板的
// GPIO21：默认 开发板的 BOOT 键（GPIO0）接着 USB 转串口芯片的自动下载电路，串口线的
// DTR/RTS 会把它 拉低，不能当运行时按键。
//
// On-board button (shorts to ground, internal pull-up) that calls a callback once on a
// long press. Used for GPIO21 on the Lite and S2 boards: the default dev board's BOOT key
// (GPIO0) sits on the USB-UART auto-download circuit, where the serial DTR/RTS lines can
// pull it low, so it cannot serve as a runtime button.

#include <atomic>
#include <cstdint>

#include "hold_button_fsm.hpp"
#include "link_state.hpp"

namespace XrDap
{

/// 长按按键 / Long-press button.
class HoldButton
{
 public:
  /// 按满时调用，在按键任务里执行 / Called when the hold time is reached, in the button
  /// task.
  using HoldFn = void (*)(void* ctx);
  /// 多阶段事件回调（单调时钟 + 机械防抖 + 候选按压锁存配对代次）/ Multi-stage
  /// monotonic debounced event callback with latched pairing epoch.
  using EventFn = void (*)(void* ctx, HoldButtonEvent ev, uint32_t held_ms,
                           uint32_t press_epoch);
  /// 读取当前配对代次（在候选按压起点即锁存）/ Read current pairing epoch at press onset.
  using EpochFn = uint32_t (*)(void* ctx);

  /// @param gpio 按键脚 / Button pin.
  /// @param hold_ms 需要按住的时间 / Time the button must be held.
  /// @param on_hold 按满时调用 / Called when the hold time is reached.
  /// @param ctx 传给 on_hold/on_short 的参数 / Argument passed to callbacks.
  /// @param short_hold_ms 可选：短按阈值，在 [short_hold_ms, hold_ms) 内松开时调用
  /// on_short。
  /// @param on_short 可选：短按松开回调。
  HoldButton(int gpio, uint32_t hold_ms, HoldFn on_hold, void* ctx,
             uint32_t short_hold_ms = 0U, HoldFn on_short = nullptr);

  /// @brief 多阶段事件模式构造（3 s / 6 s + 机械防抖 + 单调时钟）/ Multi-stage event
  ///        constructor with mechanical debounce and monotonic clock timing.
  HoldButton(int gpio, uint32_t hold_ms, uint32_t long_hold_ms, EventFn on_event,
             void* ctx, uint32_t debounce_ms = 40U, EpochFn read_epoch = nullptr);

  /// @brief 在指定的核上启动每 20 ms 读一次按键的低优先级任务 / Start the low-priority
  ///        task that reads the button every 20 ms on a core.
  /// @return 任务创建失败（内存不足）时返回 false / False when the task could not be
  ///         created (out of memory).
  bool Start(int core);

  /// 按键是否正被按住，可在任意任务调用 / Whether the button is being held; callable from
  /// any task.
  bool Held() const { return held_.load(std::memory_order_relaxed); }
  /// 当前连续按住的毫秒数，可在任意任务调用 / Continuous hold duration (ms).
  uint32_t HeldMs() const { return held_ms_.load(std::memory_order_relaxed); }

 private:
  static void TaskEntry(void* arg);
  void Run();

  int gpio_;
  HoldDetector detector_;
  HoldFn on_hold_ = nullptr;
  void* ctx_ = nullptr;
  uint32_t short_hold_ms_ = 0U;
  HoldFn on_short_ = nullptr;
  uint32_t long_hold_ms_ = 0U;
  EventFn on_event_ = nullptr;
  uint32_t debounce_ms_ = 40U;
  EpochFn read_epoch_ = nullptr;
  std::atomic<bool> held_{false};
  std::atomic<uint32_t> held_ms_{0U};
};

}  // namespace XrDap
