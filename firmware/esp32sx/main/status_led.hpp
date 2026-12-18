// SPDX-License-Identifier: Apache-2.0
#pragma once

// 一颗 WS2812B 状态灯，按 XRDAP-Core 灯语给出的颜色和亮度显示（经 RMT）。
//
// One WS2812B status light that shows the colour and level given by XRDAP-Core's light
// rule (driven through RMT).

#include <cstdint>

#include "led_strip.h"
#include "xrdap/light/status_light.hpp"

namespace XrDap
{

/// WS2812 状态灯（支持串联多颗同色同步显示）/ WS2812 status light (supports chained
/// LEDs).
class StatusLed
{
 public:
  /// @brief 配置 RMT 通道并熄灭灯珠；失败时（RMT 通道用完）灯不亮，其余功能不受影响 /
  ///        Set up the RMT channel and clear pixels; on failure (no free RMT channel) the
  ///        light stays dark and nothing else is affected.
  /// @param gpio WS2812 数据脚 / WS2812 data pin.
  /// @param count 串联灯珠颗数（>= 1）/ Number of chained pixels (>= 1).
  /// @param peak 峰值亮度（0..255）/ Peak brightness level (0..255).
  explicit StatusLed(int gpio, uint32_t count = 1U, uint32_t peak = 96U);

  /// @brief 显示一帧（所有灯珠同色）/ Show one frame (shared across pixels).
  /// @note 非线程安全，只由刷新任务调用 / Not thread-safe; called by the refresh task
  ///       only.
  void Show(const Light::Frame& frame);

  /// @brief 逐像素显示已做伽马校正和功耗限幅的 RGB 数组 / Show per-pixel pre-scaled RGB
  ///        array across the strip (used by XRLINK-S3 8-LED engine).
  void ShowPixels(const Light::Rgb* pixels, uint32_t count);

 private:
  led_strip_handle_t strip_ = nullptr;
  uint32_t count_ = 1U;
  uint32_t peak_ = 96U;
};

}  // namespace XrDap
