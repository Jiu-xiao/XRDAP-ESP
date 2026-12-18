// SPDX-License-Identifier: Apache-2.0
#include "rmlink_led.hpp"

#include <algorithm>
#include <array>

namespace XrDap
{
namespace
{
constexpr uint8_t kRoleLocal = 0U;
constexpr uint8_t kRoleHost = 1U;
constexpr uint8_t kRoleRemote = 2U;

constexpr uint8_t kRoleSetRemote = 3U;

constexpr uint8_t kPairRunning = 1U;
constexpr uint8_t kPairDone = 2U;
constexpr uint8_t kPairFailed = 3U;

constexpr uint8_t kGesturePressed = 1U;
constexpr uint8_t kGestureReadyToPair = 2U;
constexpr uint8_t kGestureConsumed6s = 3U;

constexpr uint32_t kButtonChargeDelayMs = 250U;

// 256 级 Gamma 2.2 查找表：输入 0..255 线性通道值，输出感知线性的 PWM 占空比。
constexpr std::array<uint8_t, 256> BuildGamma22()
{
  std::array<uint8_t, 256> lut{};
  lut[0] = 0U;
  for (uint32_t i = 1U; i < 256U; ++i)
  {
    // 使用 x^2.2 近似 (i^2 * (4*i + 255)) / 5*255^2 并在非零端保底为 1。
    const uint32_t sq = (i * i * 255U + 32512U) / 65025U;
    const uint32_t cb = (sq * i + 127U) / 255U;
    const uint32_t v = (sq * 4U + cb + 2U) / 5U;
    lut[i] = static_cast<uint8_t>(v == 0U ? 1U : (v > 255U ? 255U : v));
  }
  return lut;
}

constexpr auto kGammaLut = BuildGamma22();

// 64 点半正弦呼吸表 (0..1000)，避免三角波拐点生硬。
// 0..31 上升 0 -> 1000，32..63 下降 1000 -> 0（三次 Hermite 平滑曲线 3t^2 - 2t^3）。
constexpr std::array<uint16_t, 64> BuildSmoothWave()
{
  std::array<uint16_t, 64> wave{};
  for (uint32_t i = 0U; i < 64U; ++i)
  {
    const uint32_t x = (i < 32U) ? i : (64U - i);  // 0..32
    // smoothstep(x / 32) = (3 * 32 * x^2 - 2 * x^3) * 1000 / 32^3
    const uint32_t num = (96U * x * x - 2U * x * x * x) * 1000U;
    wave[i] = static_cast<uint16_t>((num + 16384U) / 32768U);
  }
  return wave;
}

constexpr auto kSmoothWave = BuildSmoothWave();

uint32_t Breath(uint32_t phase_ms, uint32_t period_ms, uint32_t low_pm, uint32_t high_pm)
{
  if (period_ms == 0U)
  {
    return high_pm;
  }
  const uint32_t idx = ((phase_ms % period_ms) * 64U / period_ms) & 63U;
  return low_pm + (high_pm - low_pm) * kSmoothWave[idx] / 1000U;
}

Light::Rgb MixColor(Light::Rgb a, Light::Rgb b, uint32_t pm)
{
  const uint32_t p = (pm > 1000U) ? 1000U : pm;
  const auto ch = [p](uint8_t x, uint8_t y)
  { return static_cast<uint8_t>((x * (1000U - p) + y * p) / 1000U); };
  return {ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b)};
}

Light::Rgb ScaleLinear(Light::Rgb c, uint32_t level_pm, uint8_t peak)
{
  const uint32_t p = (level_pm > 1000U) ? 1000U : level_pm;
  const auto ch = [p, peak](uint8_t v)
  {
    const uint32_t lin = (static_cast<uint32_t>(v) * peak * p + 127500U) / 255000U;
    return static_cast<uint8_t>(lin > 255U ? 255U : lin);
  };
  return {ch(c.r), ch(c.g), ch(c.b)};
}

Light::Rgb AddRgb(Light::Rgb a, Light::Rgb b)
{
  return {
      static_cast<uint8_t>(std::min<uint32_t>(255U, a.r + b.r)),
      static_cast<uint8_t>(std::min<uint32_t>(255U, a.g + b.g)),
      static_cast<uint8_t>(std::min<uint32_t>(255U, a.b + b.b)),
  };
}

void FinalizePixels(const Light::Rgb linear_in[RmlinkLedEngine::kLedCount],
                    Light::Rgb out[RmlinkLedEngine::kLedCount])
{
  uint32_t sum = 0U;
  for (uint8_t i = 0U; i < RmlinkLedEngine::kLedCount; ++i)
  {
    out[i] = {kGammaLut[linear_in[i].r], kGammaLut[linear_in[i].g],
              kGammaLut[linear_in[i].b]};
    sum += out[i].r + out[i].g + out[i].b;
  }
  if (sum > RmlinkLedEngine::kMaxTotalRgbSum && sum > 0U)
  {
    for (uint8_t i = 0U; i < RmlinkLedEngine::kLedCount; ++i)
    {
      out[i].r = static_cast<uint8_t>(static_cast<uint32_t>(out[i].r) *
                                      RmlinkLedEngine::kMaxTotalRgbSum / sum);
      out[i].g = static_cast<uint8_t>(static_cast<uint32_t>(out[i].g) *
                                      RmlinkLedEngine::kMaxTotalRgbSum / sum);
      out[i].b = static_cast<uint8_t>(static_cast<uint32_t>(out[i].b) *
                                      RmlinkLedEngine::kMaxTotalRgbSum / sum);
    }
  }
}

// 现代低饱和双排 2x4 主题调色板
constexpr Light::Rgb kIceCyan{45, 220, 255};
constexpr Light::Rgb kIceWhite{230, 248, 255};
constexpr Light::Rgb kDeepAzure{45, 115, 255};
constexpr Light::Rgb kMintTeal{30, 225, 165};
constexpr Light::Rgb kEmerald{35, 235, 115};
constexpr Light::Rgb kWarmAmber{255, 165, 30};
constexpr Light::Rgb kSoftLavender{145, 115, 255};
constexpr Light::Rgb kCoralRed{255, 65, 55};

}  // namespace

RmlinkLedEngine::RmlinkLedEngine(uint32_t now_ms)
    : start_ms_(now_ms), pulse_ms_(now_ms - kPulseMs)
{
}

void RmlinkLedEngine::TrackTransitions(const RmlinkLedInput& in, uint32_t now_ms)
{
  if (!seq_init_)
  {
    seq_init_ = true;
    last_switch_seq_ = in.slot_switch_seq;
  }
  else if (in.slot_switch_seq != last_switch_seq_)
  {
    last_switch_seq_ = in.slot_switch_seq;
    switch_until_ms_ = now_ms + kSwitchAccentMs;
    switch_active_ = true;
  }
  if (switch_active_ && static_cast<int32_t>(switch_until_ms_ - now_ms) <= 0)
  {
    switch_active_ = false;
  }

  if (!clear_seq_init_)
  {
    clear_seq_init_ = true;
    last_clear_seq_ = in.clear_feedback_seq;
  }
  else if (in.clear_feedback_seq != last_clear_seq_)
  {
    last_clear_seq_ = in.clear_feedback_seq;
    clear_feedback_was_cleared_ = in.clear_feedback_cleared;
    clear_feedback_until_ms_ =
        now_ms + (in.clear_feedback_cleared ? kClearFlashMs : kCancelFadeMs);
    clear_feedback_active_ = true;
  }
  if (clear_feedback_active_ &&
      static_cast<int32_t>(clear_feedback_until_ms_ - now_ms) <= 0)
  {
    clear_feedback_active_ = false;
  }

  if (in.pair_state != prev_pair_state_)
  {
    if (in.pair_state == kPairDone)
    {
      pair_feedback_state_ = kPairDone;
      pair_feedback_until_ms_ = now_ms + kPairDoneMs;
    }
    else if (in.pair_state == kPairFailed)
    {
      pair_feedback_state_ = kPairFailed;
      pair_feedback_until_ms_ = now_ms + kPairFailedMs;
    }
    else if (in.pair_state == kPairRunning)
    {
      pair_feedback_state_ = 0U;
      pair_feedback_until_ms_ = 0U;
    }
    prev_pair_state_ = in.pair_state;
  }
  if (pair_feedback_state_ != 0U &&
      static_cast<int32_t>(pair_feedback_until_ms_ - now_ms) <= 0)
  {
    pair_feedback_state_ = 0U;
  }
}

uint32_t RmlinkLedEngine::UpdatePulse(const RmlinkLedInput& in, uint32_t now_ms)
{
  if (!boot_done_ && (now_ms - start_ms_ >= kBootMs))
  {
    boot_done_ = true;
  }
  if (in.dap.commands != seen_commands_)
  {
    seen_commands_ = in.dap.commands;
    pulse_pending_ = boot_done_;
  }
  if (pulse_pending_ && (!pulse_active_ || now_ms - pulse_ms_ >= kPulseMs))
  {
    pulse_ms_ = now_ms;
    pulse_pending_ = false;
    pulse_active_ = true;
  }
  if (!pulse_active_)
  {
    return 0U;
  }
  const uint32_t age = now_ms - pulse_ms_;
  if (age >= kPulseMs)
  {
    pulse_active_ = false;
    return 0U;
  }
  return 1000U - age * 1000U / kPulseMs;
}

void RmlinkLedEngine::RenderBoot(uint32_t t_ms, Light::Rgb out[kLedCount]) const
{
  // 对称 2x4  rails (0..3 与 4..7) 同步从内向外青绿扫光渐变。
  const uint32_t prog = (t_ms * 1000U) / kBootMs;  // 0..1000
  for (uint8_t col = 0U; col < 4U; ++col)
  {
    const int32_t center =
        static_cast<int32_t>(prog * 3U) - static_cast<int32_t>(col * 750U);
    const uint32_t dist = static_cast<uint32_t>(center < 0 ? -center : center);
    const uint32_t lvl = (dist >= 1000U) ? 120U : (1000U - dist * 880U / 1000U);
    const Light::Rgb tint = MixColor(kDeepAzure, kMintTeal, col * 333U);
    const Light::Rgb px = ScaleLinear(tint, lvl, kPixelPeak);
    out[col] = px;
    out[col + 4U] = px;
  }
}

void RmlinkLedEngine::RenderRestart(Light::Rgb out[kLedCount]) const
{
  const Light::Rgb px = ScaleLinear(kSoftLavender, 750U, 96U);
  for (uint8_t i = 0U; i < kLedCount; ++i)
  {
    out[i] = px;
  }
}

void RmlinkLedEngine::RenderPairing(const RmlinkLedInput& in, uint32_t now_ms,
                                    Light::Rgb out[kLedCount]) const
{
  const uint8_t target = in.active_slot & 0x07U;
  const uint32_t t = now_ms - start_ms_;
  // 顺着 0..7 走 1.1 s 一圈的柔和琥珀彗星尾迹。
  const uint32_t comet_pos = ((t % 1100U) * 800U) / 1100U;  // 0..799 (100 per LED)
  for (uint8_t i = 0U; i < kLedCount; ++i)
  {
    if (i == target)
    {
      const uint32_t lvl = Breath(t, 650U, 350U, 1000U);
      out[i] = ScaleLinear(MixColor(kWarmAmber, kIceWhite, lvl / 4U), lvl, kPixelPeak);
      continue;
    }
    const uint32_t led_pos = static_cast<uint32_t>(i) * 100U;
    const uint32_t behind = (comet_pos + 800U - led_pos) % 800U;
    uint32_t tail = 0U;
    if (behind < 260U)
    {
      tail = 520U - (behind * 520U) / 260U;
    }
    else if ((in.valid_mask & (1U << i)) != 0U)
    {
      tail = 120U;
    }
    out[i] = ScaleLinear(kWarmAmber, tail, 96U);
  }
}

bool RmlinkLedEngine::ComputeHoldOverlay(const RmlinkLedInput& in, uint32_t t_ms,
                                         Light::Rgb& color, uint32_t& lvl) const
{
  (void)t_ms;
  // 严格以 Core 锁存且带代次校验的 gesture_stage 为准，手势被切槽/拔插/外部操作取消或
  // 已触发 3 s 动作后，即使按住按键未松手也不再显示蓄力提示。
  if (!in.button_held)
  {
    return false;
  }
  if (in.gesture_stage == kGesturePressed && in.button_hold_ms >= kButtonChargeDelayMs &&
      in.pair_hold_ms > kButtonChargeDelayMs)
  {
    const uint32_t span = in.pair_hold_ms - kButtonChargeDelayMs;
    const uint32_t clamped = std::min<uint32_t>(in.button_hold_ms, in.pair_hold_ms);
    const uint32_t prog = clamped - kButtonChargeDelayMs;
    const uint32_t hold_pm = std::min<uint32_t>(1000U, (prog * 1000U) / span);
    color = in.gesture_slot_valid ? kCoralRed : kWarmAmber;
    lvl = 300U + (650U * hold_pm) / 1000U;
    return true;
  }
  return false;
}

void RmlinkLedEngine::RenderRemoteWave(const RmlinkLedInput& in, uint32_t now_ms,
                                       uint32_t pulse, Light::Rgb out[kLedCount]) const
{
  const uint32_t t = now_ms - start_ms_;
  const bool paired = in.effective_valid || (in.valid_mask != 0U);
  Light::Rgb base = in.remote_active ? kEmerald : (paired ? kSoftLavender : kWarmAmber);
  uint32_t period = in.remote_active ? 1300U : (paired ? 2600U : 2200U);
  uint32_t low = in.remote_active ? 380U : 180U;
  uint32_t high = in.remote_active ? 900U : 680U;

  Light::Rgb hold_color{};
  uint32_t hold_lvl = 0U;
  const bool has_hold = ComputeHoldOverlay(in, t, hold_color, hold_lvl);

  const int32_t clr_rem = clear_feedback_active_
                              ? static_cast<int32_t>(clear_feedback_until_ms_ - now_ms)
                              : 0;
  const bool show_clr = clear_feedback_active_ && clr_rem > 0;

  for (uint8_t col = 0U; col < 4U; ++col)
  {
    const uint32_t wave = Breath(t + col * (period / 5U), period, low, high);
    uint32_t lvl = std::min<uint32_t>(1000U, wave + pulse * 380U / 1000U);
    Light::Rgb tint = MixColor(base, kIceWhite, pulse / 3U);
    if (has_hold)
    {
      tint = hold_color;
      lvl = hold_lvl;
    }
    else if (show_clr)
    {
      const uint32_t rem = static_cast<uint32_t>(clr_rem);
      if (clear_feedback_was_cleared_)
      {
        const uint32_t elapsed = (rem < kClearFlashMs) ? (kClearFlashMs - rem) : 0U;
        const bool on_half = ((elapsed / 175U) % 2U) == 0U;
        tint = kCoralRed;
        lvl = on_half ? 900U : 80U;
      }
      else
      {
        tint = kSoftLavender;
        lvl = (rem * 320U) / kCancelFadeMs;
      }
    }
    const Light::Rgb px = ScaleLinear(tint, lvl, 108U);
    out[col] = px;
    out[col + 4U] = px;
  }
}

void RmlinkLedEngine::RenderHostSlots(const RmlinkLedInput& in, uint32_t now_ms,
                                      uint32_t pulse, Light::Rgb out[kLedCount]) const
{
  const uint32_t t = now_ms - start_ms_;
  const uint8_t active = in.active_slot & 0x07U;
  const bool active_valid = (in.valid_mask & (1U << active)) != 0U;

  // 若刚刚完成或失败配对，给 1 秒左右的清晰波纹/脉冲反馈。
  const int32_t fb_rem = static_cast<int32_t>(pair_feedback_until_ms_ - now_ms);
  const bool show_pair_fb = pair_feedback_state_ != 0U && fb_rem > 0;

  Light::Rgb hold_color{};
  uint32_t hold_lvl = 0U;
  const bool has_hold = ComputeHoldOverlay(in, t, hold_color, hold_lvl);

  for (uint8_t i = 0U; i < kLedCount; ++i)
  {
    const bool is_active = (i == active);
    const bool is_valid = (in.valid_mask & (1U << i)) != 0U;
    const bool is_online = is_valid && ((in.online_mask & (1U << i)) != 0U);

    if (!is_active)
    {
      if (!is_valid)
      {
        out[i] = {0U, 0U, 0U};
      }
      else if (is_online)
      {
        out[i] = ScaleLinear(kEmerald, 280U, kPixelPeak);
      }
      else
      {
        out[i] = ScaleLinear(kDeepAzure, 180U, kPixelPeak);
      }

      // 同排相邻灯珠在主机无线活跃时给轻微辉光（增强 2x4 视觉聚焦感）。
      if (in.host_wireless_active && ((i / 4U) == (active / 4U)))
      {
        const uint8_t d = (i > active) ? (i - active) : (active - i);
        if (d == 1U)
        {
          out[i] =
              AddRgb(out[i], ScaleLinear(kIceCyan, 160U + pulse * 140U / 1000U, 96U));
        }
      }
      continue;
    }

    // 活动槽主色与亮度计算（收紧为 4 组高区分度色系）
    Light::Rgb base = kDeepAzure;
    uint32_t lvl = 0U;
    const bool wired_session =
        in.dap.wired || (in.role == kRoleLocal && in.usb_inited && in.dap.connected);

    if (in.host_wireless_active || in.role == kRoleHost)
    {
      base = kIceCyan;
      if (in.dap.running)
      {
        base = MixColor(kIceCyan, kSoftLavender, Breath(t, 1200U, 0U, 450U));
      }
      lvl = 680U + (320U * pulse) / 1000U;
      base = MixColor(base, kIceWhite, (pulse * 420U) / 1000U);
    }
    else if (wired_session)
    {
      base = kEmerald;
      lvl = 620U + (380U * pulse) / 1000U;
      base = MixColor(base, kIceWhite, (pulse * 350U) / 1000U);
    }
    else if (active_valid)
    {
      base = is_online ? kEmerald : MixColor(kDeepAzure, kIceWhite, 450U);
      lvl = Breath(t, 2200U, 360U, 920U);
    }
    else
    {
      // 空槽停靠位：柔和琥珀呼吸，提示“此处为空，长按 3~6 s 可写入本槽”。
      base = kWarmAmber;
      lvl = Breath(t, 2000U, 260U, 820U);
    }

    if (has_hold)
    {
      base = hold_color;
      lvl = std::max<uint32_t>(lvl, hold_lvl);
    }

    const int32_t sw_rem =
        switch_active_ ? static_cast<int32_t>(switch_until_ms_ - now_ms) : 0;
    if (switch_active_ && sw_rem > 0)
    {
      const uint32_t pop_pm = static_cast<uint32_t>(sw_rem) * 1000U / kSwitchAccentMs;
      base = MixColor(base, kIceWhite, pop_pm * 650U / 1000U);
      lvl = std::max<uint32_t>(lvl, 700U + 300U * pop_pm / 1000U);
    }

    const int32_t clr_rem = clear_feedback_active_
                                ? static_cast<int32_t>(clear_feedback_until_ms_ - now_ms)
                                : 0;
    if (clear_feedback_active_ && clr_rem > 0)
    {
      const uint32_t rem = static_cast<uint32_t>(clr_rem);
      if (clear_feedback_was_cleared_)
      {
        const uint32_t elapsed = (rem < kClearFlashMs) ? (kClearFlashMs - rem) : 0U;
        const bool on_half = ((elapsed / 175U) % 2U) == 0U;
        base = kCoralRed;
        lvl = on_half ? 950U : 80U;
      }
      else
      {
        lvl = (rem * 450U) / kCancelFadeMs;
      }
    }

    out[i] = ScaleLinear(base, lvl, kPixelPeak);
  }

  if (show_pair_fb)
  {
    const uint32_t rem = static_cast<uint32_t>(fb_rem);
    if (pair_feedback_state_ == kPairDone)
    {
      const uint32_t fade = (rem * 1000U) / kPairDoneMs;
      for (uint8_t i = 0U; i < kLedCount; ++i)
      {
        const uint8_t d = (i > active) ? (i - active) : (active - i);
        const uint32_t ring = (d == 0U) ? 1000U : (d <= 2U ? 420U : 180U);
        out[i] = AddRgb(out[i], ScaleLinear(kEmerald, ring * fade / 1000U, 110U));
      }
    }
    else if (pair_feedback_state_ == kPairFailed)
    {
      const bool on_half = ((rem / 220U) % 2U) == 0U;
      if (on_half)
      {
        out[active] = ScaleLinear(kCoralRed, 950U, kPixelPeak);
      }
    }
  }
}

void RmlinkLedEngine::RenderWifiWave(const RmlinkLedInput& in, uint32_t now_ms,
                                     uint32_t pulse, Light::Rgb out[kLedCount]) const
{
  const uint32_t t = now_ms - start_ms_;
  Light::Rgb base = kSoftLavender;
  uint32_t period = 2400U;
  uint32_t low = 180U;
  uint32_t high = 700U;

  if (in.button_held)
  {
    base = kWarmAmber;
    period = 500U;
    low = 250U;
    high = 1000U;
  }
  else if (in.wifi_link == Light::Link::WIRED)
  {
    base = kCoralRed;
    period = 1800U;
    low = 420U;
    high = 820U;
  }
  else if (in.wifi_link == Light::Link::WIRELESS)
  {
    base = kIceCyan;
    period = 1800U;
    low = 420U;
    high = 850U;
  }
  else if (in.wifi_link == Light::Link::JOINING)
  {
    base = kSoftLavender;
    period = 1000U;
    low = 180U;
    high = 800U;
  }

  for (uint8_t col = 0U; col < 4U; ++col)
  {
    const uint32_t w = Breath(t + col * (period / 5U), period, low, high);
    const uint32_t lvl = std::min<uint32_t>(1000U, w + pulse * 400U / 1000U);
    const Light::Rgb px = ScaleLinear(MixColor(base, kIceWhite, pulse / 3U), lvl, 108U);
    out[col] = px;
    out[col + 4U] = px;
  }
}

void RmlinkLedEngine::Update(const RmlinkLedInput& in, uint32_t now_ms,
                             Light::Rgb out[kLedCount])
{
  TrackTransitions(in, now_ms);
  const uint32_t pulse = UpdatePulse(in, now_ms);
  const uint32_t t = now_ms - start_ms_;

  Light::Rgb linear[kLedCount]{};
  if (!boot_done_ && t < kBootMs)
  {
    RenderBoot(t, linear);
  }
  else if (in.restart_pending)
  {
    RenderRestart(linear);
  }
  else if (!in.radio_mode)
  {
    RenderWifiWave(in, now_ms, pulse, linear);
  }
  else if (in.pair_state == kPairRunning)
  {
    RenderPairing(in, now_ms, linear);
  }
  else if (in.role_setting == kRoleSetRemote || in.pure_remote_mode || in.remote_active)
  {
    RenderRemoteWave(in, now_ms, pulse, linear);
  }
  else
  {
    RenderHostSlots(in, now_ms, pulse, linear);
  }

  FinalizePixels(linear, out);
}

}  // namespace XrDap
