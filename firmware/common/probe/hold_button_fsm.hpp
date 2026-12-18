// SPDX-License-Identifier: Apache-2.0
#pragma once

// 机械按键多阶段状态机（40 ms 防抖 + 单调时钟 + 松手消抖冻结计时）：
// 纯逻辑、零平台依赖，直接在主机单元测试中验证临界边界。
//
// Multi-stage mechanical button FSM (40 ms debounce + monotonic timing + hold-timer
// freeze while debouncing release); pure C++ testable on host.

#include <cstdint>

namespace XrDap
{

/// 按键事件类型 / Multi-stage button event kind.
enum class HoldButtonEvent : uint8_t
{
  kPress = 0,
  kHold3s = 1,
  kHold6s = 2,
  kRelease = 3,
};

/// 单调时钟多阶段按键消抖状态机 / Monotonic debounced multi-stage button FSM.
class HoldButtonFsm
{
 public:
  using EmitFn = void (*)(void* ctx, HoldButtonEvent ev, uint32_t held_ms,
                          uint32_t press_epoch);

  HoldButtonFsm(uint32_t hold3_ms, uint32_t hold6_ms, uint32_t debounce_ms = 40U)
      : hold3_ms_(hold3_ms), hold6_ms_(hold6_ms), debounce_ms_(debounce_ms)
  {
  }

  void Step(bool raw_pressed, uint32_t now_ms, EmitFn emit, void* ctx,
            uint32_t current_epoch = 0U)
  {
    if (!initialized_)
    {
      initialized_ = true;
      candidate_pressed_ = raw_pressed;
      candidate_since_ms_ = now_ms;
      if (raw_pressed)
      {
        press_epoch_ = current_epoch;
        epoch_suppressed_ = ((current_epoch & 1U) != 0U);
        idle_confirmed_ = false;
      }
      else
      {
        idle_confirmed_ = true;
        epoch_suppressed_ = false;
      }
    }
    if (raw_pressed != candidate_pressed_)
    {
      candidate_pressed_ = raw_pressed;
      candidate_since_ms_ = now_ms;
      if (!stable_pressed_ && candidate_pressed_)
      {
        if (idle_confirmed_)
        {
          // 仅从已确认空闲状态发起的首个按下沿锁存代次与抑制标志；短暂弹开后立刻
          // 反跳恢复按下时沿用同一抑制状态，防止借反跳绕过跨代封堵。
          press_epoch_ = current_epoch;
          epoch_suppressed_ = ((current_epoch & 1U) != 0U);
          idle_confirmed_ = false;
        }
        else if (((current_epoch & 1U) != 0U) || (current_epoch != press_epoch_))
        {
          epoch_suppressed_ = true;
        }
      }
    }
    else if (!stable_pressed_ && !candidate_pressed_ && !idle_confirmed_ &&
             static_cast<uint32_t>(now_ms - candidate_since_ms_) >= debounce_ms_)
    {
      idle_confirmed_ = true;
      epoch_suppressed_ = false;
    }

    if (candidate_pressed_ != stable_pressed_ &&
        static_cast<uint32_t>(now_ms - candidate_since_ms_) >= debounce_ms_)
    {
      stable_pressed_ = candidate_pressed_;
      if (stable_pressed_)
      {
        press_start_ms_ = candidate_since_ms_;
        hold3_fired_ = false;
        hold6_fired_ = false;
        press_suppressed_ = epoch_suppressed_ || ((press_epoch_ & 1U) != 0U) ||
                            (current_epoch != press_epoch_);
        if (press_suppressed_)
        {
          held_ = false;
          held_ms_ = 0U;
          return;
        }
        held_ = true;
        held_ms_ = static_cast<uint32_t>(now_ms - press_start_ms_);
        if (emit != nullptr)
        {
          emit(ctx, HoldButtonEvent::kPress, 0U, press_epoch_);
        }
      }
      else
      {
        held_ = false;
        held_ms_ = 0U;
        idle_confirmed_ = true;
        epoch_suppressed_ = false;
        if (press_suppressed_)
        {
          press_suppressed_ = false;
          return;
        }
        // 松手时长以首次检测到松手的 candidate_since_ms_ 为准，避免 40 ms 消抖窗口吞掉
        // 临界松手而误跨过 3 s / 6 s 阈值。
        const uint32_t dur = static_cast<uint32_t>(candidate_since_ms_ - press_start_ms_);
        if (emit != nullptr)
        {
          emit(ctx, HoldButtonEvent::kRelease, dur, press_epoch_);
        }
        return;
      }
    }

    if (stable_pressed_)
    {
      if (press_suppressed_)
      {
        return;
      }
      // 候选松手防抖期间冻结计时并不触发 3 s / 6 s 事件；若只是触点抖动恢复按下，则继续
      // 正常推进。
      const uint32_t effective_now = candidate_pressed_ ? now_ms : candidate_since_ms_;
      const uint32_t elapsed = static_cast<uint32_t>(effective_now - press_start_ms_);
      held_ms_ = elapsed;
      if (!candidate_pressed_)
      {
        return;
      }
      if (!hold3_fired_ && hold3_ms_ > 0U && elapsed >= hold3_ms_)
      {
        hold3_fired_ = true;
        if (emit != nullptr)
        {
          emit(ctx, HoldButtonEvent::kHold3s, elapsed, press_epoch_);
        }
      }
      if (!hold6_fired_ && hold6_ms_ > 0U && elapsed >= hold6_ms_)
      {
        hold6_fired_ = true;
        if (emit != nullptr)
        {
          emit(ctx, HoldButtonEvent::kHold6s, elapsed, press_epoch_);
        }
      }
    }
  }

  bool Held() const { return held_; }
  uint32_t HeldMs() const { return held_ms_; }

 private:
  uint32_t hold3_ms_ = 0U;
  uint32_t hold6_ms_ = 0U;
  uint32_t debounce_ms_ = 40U;
  bool initialized_ = false;
  bool idle_confirmed_ = true;
  bool epoch_suppressed_ = false;
  bool stable_pressed_ = false;
  bool candidate_pressed_ = false;
  uint32_t candidate_since_ms_ = 0U;
  uint32_t press_start_ms_ = 0U;
  uint32_t press_epoch_ = 0U;
  bool press_suppressed_ = false;
  bool hold3_fired_ = false;
  bool hold6_fired_ = false;
  bool held_ = false;
  uint32_t held_ms_ = 0U;
};

}  // namespace XrDap
