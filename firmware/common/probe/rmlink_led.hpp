// SPDX-License-Identifier: Apache-2.0
#pragma once

// XRLINK-S3 8 颗 WS2812C（对称 2×4 / 4+4 排列，GPIO48）专用状态灯动画引擎。
// - 内置 256 点 Gamma 2.2 查找表与 64 点平滑正弦呼吸表（全整数运算，零浮点）；
// - 对每个像素严格限流：8 颗灯珠 R+G+B 总和硬上限 kMaxTotalRgbSum（960，低于原峰值
//   8*3*48=1152），在单灯高亮清晰与 ME6211 3.3 V LDO 温升裕量之间取得更佳平衡；
// - 1 对多映射：8 颗灯对应 8 个配对槽位（支持离线锚点、在线青绿锚点、活动槽呼吸与切槽
//   瞬间高亮脉冲、配对彗星扫掠、长按蓄力、以及远端模式整条对称呼吸波区分）。
//
// 8-LED (symmetric 2x4 / 4+4 WS2812C on GPIO48) animation engine for XRLINK-S3.
// Pure integer logic; testable directly on host without ESP-IDF.

#include <cstdint>

#include "xrdap/activity/dap_activity.hpp"
#include "xrdap/light/status_light.hpp"

namespace XrDap
{

/// RMLINK-S3 状态灯引擎的输入快照 / Input snapshot for RmlinkLedEngine.
struct RmlinkLedInput
{
  bool radio_mode = true;
  bool usb_inited = false;
  bool restart_pending = false;

  bool button_held = false;
  uint16_t button_hold_ms = 0U;
  uint16_t pair_hold_ms = 3000U;
  uint16_t clear_hold_ms = 6000U;

  /// Radio::Role: 0=LOCAL, 1=HOST, 2=REMOTE
  uint8_t role = 0U;
  /// Radio::RoleSetting: 0=AUTO, 1=LOCAL, 2=HOST, 3=REMOTE
  uint8_t role_setting = 0U;
  /// Radio::PairState: 0=IDLE, 1=RUNNING, 2=DONE, 3=FAILED
  uint8_t pair_state = 0U;

  bool remote_active = false;
  bool host_wireless_active = false;
  bool pure_remote_mode = false;
  bool effective_valid = false;
  uint8_t active_slot = 0U;
  uint8_t valid_mask = 0U;
  uint8_t online_mask = 0U;
  uint32_t slot_switch_seq = 0U;
  uint8_t gesture_stage = 0U;
  bool gesture_slot_valid = false;
  uint32_t clear_feedback_seq = 0U;
  bool clear_feedback_cleared = false;

  /// Wi-Fi 模式下的链路状态（!radio_mode 时使用）/ Link classification in Wi-Fi mode.
  Light::Link wifi_link = Light::Link::NONE;
  DapActivity::State dap{};
};

/// 8 颗 WS2812C 灯珠动画与 1 对多状态渲染器 / 8-LED animator & 1-to-N state renderer.
class RmlinkLedEngine
{
 public:
  static constexpr uint8_t kLedCount = 8U;
  /// 8 颗灯所有通道之和的硬上限（ME6211 3.3 V 热功耗预算）/ Hard power budget across
  /// all 8 pixels (sum of R+G+B <= kMaxTotalRgbSum).
  static constexpr uint32_t kMaxTotalRgbSum = 960U;
  /// 单个像素线性亮度峰值（未压缩前最大通道幅度）/ Nominal per-pixel peak.
  static constexpr uint8_t kPixelPeak = 132U;

  explicit RmlinkLedEngine(uint32_t now_ms = 0U);

  /// 计算当前时刻 8 颗灯珠各自经 Gamma 校正和功耗限幅后的 RGB 值 / Compute
  /// gamma-corrected, power-capped per-pixel RGB values for `now_ms`.
  void Update(const RmlinkLedInput& in, uint32_t now_ms, Light::Rgb out[kLedCount]);

 private:
  static constexpr uint32_t kBootMs = 760U;
  static constexpr uint32_t kPulseMs = 80U;
  static constexpr uint32_t kSwitchAccentMs = 550U;
  static constexpr uint32_t kPairDoneMs = 1200U;
  static constexpr uint32_t kPairFailedMs = 900U;
  static constexpr uint32_t kClearFlashMs = 700U;
  static constexpr uint32_t kCancelFadeMs = 400U;

  void TrackTransitions(const RmlinkLedInput& in, uint32_t now_ms);
  uint32_t UpdatePulse(const RmlinkLedInput& in, uint32_t now_ms);
  bool ComputeHoldOverlay(const RmlinkLedInput& in, uint32_t t_ms, Light::Rgb& color,
                          uint32_t& lvl) const;

  void RenderBoot(uint32_t t_ms, Light::Rgb out[kLedCount]) const;
  void RenderRestart(Light::Rgb out[kLedCount]) const;
  void RenderPairing(const RmlinkLedInput& in, uint32_t now_ms,
                     Light::Rgb out[kLedCount]) const;
  void RenderRemoteWave(const RmlinkLedInput& in, uint32_t now_ms, uint32_t pulse,
                        Light::Rgb out[kLedCount]) const;
  void RenderHostSlots(const RmlinkLedInput& in, uint32_t now_ms, uint32_t pulse,
                       Light::Rgb out[kLedCount]) const;
  void RenderWifiWave(const RmlinkLedInput& in, uint32_t now_ms, uint32_t pulse,
                      Light::Rgb out[kLedCount]) const;

  uint32_t start_ms_ = 0U;
  uint32_t pulse_ms_ = 0U;
  uint32_t seen_commands_ = 0U;
  bool boot_done_ = false;
  bool pulse_pending_ = false;
  bool pulse_active_ = false;

  bool seq_init_ = false;
  bool switch_active_ = false;
  uint32_t last_switch_seq_ = 0U;
  uint32_t switch_until_ms_ = 0U;

  bool clear_seq_init_ = false;
  bool clear_feedback_active_ = false;
  uint32_t last_clear_seq_ = 0U;
  uint32_t clear_feedback_until_ms_ = 0U;
  bool clear_feedback_was_cleared_ = false;

  uint8_t prev_pair_state_ = 0U;
  uint32_t pair_feedback_until_ms_ = 0U;
  uint8_t pair_feedback_state_ = 0U;
};

}  // namespace XrDap
