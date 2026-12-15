// SPDX-License-Identifier: Apache-2.0
#include "tick_timer.hpp"

#include "driver/gptimer.h"
#include "esp_attr.h"
#include "timer_deadline.hpp"

namespace XrDap
{

void GptimerTick::Create()
{
  gptimer_config_t cfg = {};
  cfg.clk_src = GPTIMER_CLK_SRC_DEFAULT;
  cfg.direction = GPTIMER_COUNT_UP;
  cfg.resolution_hz = 1000000U;
  // C 语言中断能用的最高级别，核 1 上别的 1、2 级中断推迟不了节拍 / The highest level
  // C interrupt handlers can use, so other level 1 and 2 interrupts on the core cannot
  // delay the tick.
  cfg.intr_priority = 3;
  gptimer_event_callbacks_t cbs = {};
  cbs.on_alarm = &GptimerTick::OnAlarm;
  gptimer_handle_t t = nullptr;
  if (gptimer_new_timer(&cfg, &t) == ESP_OK &&
      gptimer_register_event_callbacks(t, &cbs, this) == ESP_OK &&
      gptimer_enable(t) == ESP_OK)
  {
    timer_ = t;
  }
}

void GptimerTick::Start(uint32_t period_us)
{
  if (timer_ == nullptr)
  {
    return;
  }
  if (timer_started_)
  {
    (void)gptimer_stop(timer_);
    timer_started_ = false;
  }
#if CONFIG_IDF_TARGET_ESP32S3
  if (period_us > 0U && period_us <= kSpinMaxPeriodUs)
  {
    period_us_ = period_us;
    period_cyc_ = period_us * CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    next_deadline_cyc_ = esp_cpu_get_cycle_count() + period_cyc_;
    spin_mode_ = true;
    return;
  }
#endif
  spin_mode_ = false;
  gptimer_alarm_config_t alarm = {};
  period_us_ = period_us;
  alarm.alarm_count = period_us;
  alarm.reload_count = 0U;
  gptimer_set_raw_count(timer_, 0U);
  gptimer_set_alarm_action(timer_, &alarm);
  if (gptimer_start(timer_) == ESP_OK)
  {
    timer_started_ = true;
  }
}

void GptimerTick::Stop()
{
  spin_mode_ = false;
  if (timer_ != nullptr && timer_started_)
  {
    (void)gptimer_stop(timer_);
    timer_started_ = false;
  }
}

bool IRAM_ATTR GptimerTick::OnAlarm(gptimer_handle_t timer,
                                    const gptimer_alarm_event_data_t* event, void* ctx)
{
  auto& self = *static_cast<GptimerTick*>(ctx);
  const auto deadline =
      AdvanceTimerDeadline(event->alarm_value, event->count_value, self.period_us_);
  gptimer_alarm_config_t alarm = {};
  alarm.alarm_count = deadline.next_alarm;
  // 先重新定闹钟再唤醒：唤醒可能从这个中断切换任务。设置期间就已到期的闹钟，GPTimer 会
  // 再次触发。
  //
  // Rearm before waking: the wake may yield from this ISR. GPTimer retriggers an alarm
  // that becomes overdue while it is being programmed.
  gptimer_set_alarm_action(timer, &alarm);
  self.vendor_.OnTickIsr(deadline.elapsed_ticks);
  return false;  // 唤醒时已在中断里切换任务 / the wake already yields from the ISR
}

}  // namespace XrDap
