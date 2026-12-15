// SPDX-License-Identifier: Apache-2.0
#include "test.hpp"
#include "timer_deadline.hpp"

TEST(TimerOnTimeAndSubperiodDelayKeepPhase)
{
  const auto a = XrDap::AdvanceTimerDeadline(1000U, 1000U, 1000U);
  CHECK(a.elapsed_ticks == 1U && a.next_alarm == 2000U);
  const auto b = XrDap::AdvanceTimerDeadline(2000U, 2999U, 1000U);
  CHECK(b.elapsed_ticks == 1U && b.next_alarm == 3000U);
}

TEST(TimerCoalescesWholePeriodsWithoutDrift)
{
  const auto a = XrDap::AdvanceTimerDeadline(1000U, 4250U, 1000U);
  CHECK(a.elapsed_ticks == 4U && a.next_alarm == 5000U);
  const auto b = XrDap::AdvanceTimerDeadline(a.next_alarm, 6000U, 1000U);
  CHECK(b.elapsed_ticks == 2U && b.next_alarm == 7000U);
}

TEST(TimerCounterPasses32BitMicroseconds)
{
  const uint64_t alarm = (1ULL << 32) + 1000U;
  const auto a = XrDap::AdvanceTimerDeadline(alarm, alarm + 10123U, 1000U);
  CHECK(a.elapsed_ticks == 11U);
  CHECK(a.next_alarm == alarm + 11000U);
}

TEST(TimerEdgeBoundaryAndUnsignedWraparoundMatchBaseline)
{
  auto ref = [](uint64_t alarm, uint64_t now, uint32_t period) -> XrDap::TimerDeadline
  {
    const uint64_t delay = now - alarm;
    const uint64_t elapsed = 1U + delay / period;
    return {static_cast<uint32_t>(elapsed), alarm + elapsed * period};
  };
  const struct
  {
    uint64_t alarm;
    uint64_t now;
    uint32_t period;
  } cases[] = {
      {1000ULL, 1034ULL, 35U},
      {1000ULL, 1035ULL, 35U},
      {1000ULL, 1000ULL + (1ULL << 32) * 35ULL - 1ULL, 35U},
      {1000ULL, 1000ULL + (1ULL << 32) * 35ULL, 35U},
      {UINT64_MAX - 10ULL, 5ULL, 35U},
      {UINT64_MAX - 10ULL, UINT64_MAX - 11ULL, 35U},
  };
  for (const auto& c : cases)
  {
    const auto got = XrDap::AdvanceTimerDeadline(c.alarm, c.now, c.period);
    const auto exp = ref(c.alarm, c.now, c.period);
    CHECK(got.elapsed_ticks == exp.elapsed_ticks);
    CHECK(got.next_alarm == exp.next_alarm);
  }
}
