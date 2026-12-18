// SPDX-License-Identifier: Apache-2.0
#include <vector>

#include "hold_button_fsm.hpp"
#include "test.hpp"

using XrDap::HoldButtonEvent;
using XrDap::HoldButtonFsm;

namespace
{

struct RecordedEvent
{
  HoldButtonEvent ev;
  uint32_t held_ms;
  uint32_t press_epoch;
};

void CollectEvent(void* ctx, HoldButtonEvent ev, uint32_t held_ms, uint32_t press_epoch)
{
  static_cast<std::vector<RecordedEvent>*>(ctx)->push_back({ev, held_ms, press_epoch});
}

}  // namespace

// 5.98 s 临界松手：松手防抖期间冻结计时，不误触发 kHold6s，最终发送 kRelease(5980)。
// 同理 2.98 s 松手不误触发 kHold3s；接触弹跳恢复按下则继续推进并触发阈值；
// 另外配对奇数代次起点按下的手势即便防抖完成时已切回偶数代次，也整轮抑制不误触发。
TEST(hold_button_fsm_release_freeze_and_wraparound)
{
  {
    HoldButtonFsm fsm(3000U, 6000U, 40U);
    std::vector<RecordedEvent> events;

    fsm.Step(false, 0U, CollectEvent, &events);
    fsm.Step(true, 1000U, CollectEvent, &events);
    fsm.Step(true, 1040U, CollectEvent, &events);
    CHECK(events.size() == 1U);
    CHECK(events[0].ev == HoldButtonEvent::kPress);

    // 到 3990 ms（held = 2990 ms）触发释放，4010 ms 恰好越过 3000 ms 但仍在防抖内。
    fsm.Step(false, 3990U, CollectEvent, &events);
    fsm.Step(false, 4010U, CollectEvent, &events);
    CHECK(fsm.Held());
    CHECK(fsm.HeldMs() == 2990U);
    CHECK(events.size() == 1U);

    // 4030 ms 确认松手：未误触 kHold3s，时长冻结在 2990 ms。
    fsm.Step(false, 4030U, CollectEvent, &events);
    CHECK(!fsm.Held());
    CHECK(fsm.HeldMs() == 0U);
    CHECK(events.size() == 2U);
    CHECK(events[1].ev == HoldButtonEvent::kRelease);
    CHECK(events[1].held_ms == 2990U);
  }

  {
    // P1-03 反例：5980 ms 松手，40 ms 防抖跨过 6000 ms 时不得误清槽。
    HoldButtonFsm fsm(3000U, 6000U, 40U);
    std::vector<RecordedEvent> events;

    fsm.Step(true, 100U, CollectEvent, &events);
    fsm.Step(true, 140U, CollectEvent, &events);  // press_start = 100
    fsm.Step(true, 3100U, CollectEvent, &events);
    CHECK(events.size() == 2U);
    CHECK(events[1].ev == HoldButtonEvent::kHold3s);

    fsm.Step(false, 6080U, CollectEvent, &events);  // held = 5980 ms
    fsm.Step(false, 6100U, CollectEvent, &events);  // 本应到 6000 ms，已冻结在 5980
    CHECK(fsm.HeldMs() == 5980U);
    CHECK(events.size() == 2U);

    fsm.Step(false, 6120U, CollectEvent, &events);
    CHECK(events.size() == 3U);
    CHECK(events[2].ev == HoldButtonEvent::kRelease);
    CHECK(events[2].held_ms == 5980U);
  }

  {
    // 接触抖动：5980 ms 抖开 20 ms 后恢复按下，应继续计时并在 6000 ms 正常触发 kHold6s。
    HoldButtonFsm fsm(3000U, 6000U, 40U);
    std::vector<RecordedEvent> events;

    fsm.Step(true, 100U, CollectEvent, &events);
    fsm.Step(true, 140U, CollectEvent, &events);  // press_start = 100
    fsm.Step(true, 3100U, CollectEvent, &events);
    fsm.Step(false, 6080U, CollectEvent, &events);  // 冻结在 5980
    fsm.Step(true, 6100U, CollectEvent, &events);   // 恢复按下，elapsed = 6000
    CHECK(events.size() == 3U);
    CHECK(events[2].ev == HoldButtonEvent::kHold6s);
    CHECK(events[2].held_ms == 6000U);

    fsm.Step(false, 6200U, CollectEvent, &events);
    fsm.Step(false, 6240U, CollectEvent, &events);
    CHECK(events.size() == 4U);
    CHECK(events[3].ev == HoldButtonEvent::kRelease);
    CHECK(events[3].held_ms == 6100U);
  }

  {
    // R3-P1-02：T-20 ms 仍在配对 (epoch=1) 时按下，T 结束配对 (epoch=2)，
    // T+20 ms 完成按下防抖——整轮按压必须全部抑制，且松手后新按下 (epoch=2) 恢复正常。
    HoldButtonFsm fsm(3000U, 6000U, 40U);
    std::vector<RecordedEvent> events;

    fsm.Step(false, 0U, CollectEvent, &events, 1U);
    fsm.Step(true, 980U, CollectEvent, &events, 1U);   // T-20ms 奇数代次候选按下
    fsm.Step(true, 1020U, CollectEvent, &events, 2U);  // T+20ms 完成防抖时已切到 epoch=2
    fsm.Step(true, 4500U, CollectEvent, &events, 2U);  // 过 3 s 不应发
    fsm.Step(true, 7500U, CollectEvent, &events, 2U);  // 过 6 s 不应发
    fsm.Step(false, 7600U, CollectEvent, &events, 2U);
    fsm.Step(false, 7640U, CollectEvent, &events, 2U);  // 松手消抖结束
    CHECK(events.empty());

    // 松手之后在 epoch=2 重新按下：正常锁存 epoch=2 并触发完整事件。
    fsm.Step(true, 8000U, CollectEvent, &events, 2U);
    fsm.Step(true, 8040U, CollectEvent, &events, 2U);
    CHECK(events.size() == 1U);
    CHECK(events[0].ev == HoldButtonEvent::kPress);
    CHECK(events[0].press_epoch == 2U);
  }

  {
    // R4-P1-02 反例：980 ms ep=1 按下 -> 1000 ms 短暂弹开 ep=2 -> 1020 ms 恢复按下 ep=2
    // -> 1060..7020 ms 持续按下
    // ep=2。未经过确认松手空闲态，整轮必须全部抑制，不得触发清槽！
    HoldButtonFsm fsm(3000U, 6000U, 40U);
    std::vector<RecordedEvent> events;

    fsm.Step(false, 960U, CollectEvent, &events, 1U);
    fsm.Step(true, 980U, CollectEvent, &events, 1U);    // 初始候选按下：ep=1 锁存
    fsm.Step(false, 1000U, CollectEvent, &events, 2U);  // 20 ms 短暂弹开，尚未确认空闲
    fsm.Step(true, 1020U, CollectEvent, &events, 2U);   // 恢复按下：必须沿用抑制状态
    fsm.Step(true, 1060U, CollectEvent, &events, 2U);   // 确认按下
    fsm.Step(true, 4100U, CollectEvent, &events, 2U);   // 过 3 s
    fsm.Step(true, 7020U, CollectEvent, &events, 2U);   // 过 6 s
    fsm.Step(false, 7060U, CollectEvent, &events, 2U);
    fsm.Step(false, 7100U, CollectEvent, &events, 2U);  // 确认松手回到空闲
    CHECK(events.empty());

    // 确认空闲后重新在 ep=2 按下：应正常触发 kPress。
    fsm.Step(true, 7200U, CollectEvent, &events, 2U);
    fsm.Step(true, 7240U, CollectEvent, &events, 2U);
    CHECK(events.size() == 1U);
    CHECK(events[0].ev == HoldButtonEvent::kPress);
    CHECK(events[0].press_epoch == 2U);
  }

  {
    // uint32_t 单调时钟回绕安全验证。
    HoldButtonFsm fsm(3000U, 6000U, 40U);
    std::vector<RecordedEvent> events;

    const uint32_t t0 = 0xFFFFFCE0U;  // -800 ms before 2^32 wrap
    fsm.Step(true, t0, CollectEvent, &events);
    fsm.Step(true, t0 + 40U, CollectEvent, &events);
    fsm.Step(true, t0 + 3000U, CollectEvent, &events);
    fsm.Step(true, t0 + 6000U, CollectEvent, &events);
    CHECK(events.size() == 3U);
    CHECK(events[1].ev == HoldButtonEvent::kHold3s);
    CHECK(events[2].ev == HoldButtonEvent::kHold6s);
  }
}
