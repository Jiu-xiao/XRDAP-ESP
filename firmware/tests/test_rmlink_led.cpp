// SPDX-License-Identifier: Apache-2.0
#include <cstdint>

#include "rmlink_led.hpp"
#include "test.hpp"

namespace
{
using XrDap::RmlinkLedEngine;
using XrDap::RmlinkLedInput;
using XrDap::Light::Link;
using XrDap::Light::Rgb;

uint32_t PixelSum(Rgb p)
{
  return static_cast<uint32_t>(p.r) + static_cast<uint32_t>(p.g) +
         static_cast<uint32_t>(p.b);
}

uint32_t TotalRgbSum(const Rgb px[8])
{
  uint32_t s = 0U;
  for (uint8_t i = 0U; i < 8U; ++i)
  {
    s += PixelSum(px[i]);
  }
  return s;
}

bool SameColor(Rgb a, Rgb b) { return a.r == b.r && a.g == b.g && a.b == b.b; }
}  // namespace

TEST(rmlink_led_enforces_me6211_power_budget_across_all_modes)
{
  RmlinkLedEngine eng(0U);
  Rgb px[8]{};

  for (uint8_t mode = 0U; mode < 6U; ++mode)
  {
    RmlinkLedInput in{};
    in.radio_mode = (mode != 5U);
    in.usb_inited = true;
    in.active_slot = static_cast<uint8_t>(mode & 7U);
    in.valid_mask = 0xFFU;
    in.online_mask = 0xAAU;
    in.role = (mode == 1U) ? 1U : ((mode == 2U) ? 2U : 0U);
    in.role_setting = (mode == 2U) ? 3U : 0U;
    in.host_wireless_active = (mode == 1U);
    in.remote_active = (mode == 2U);
    in.pair_state = (mode == 3U) ? 1U : 0U;
    in.restart_pending = (mode == 4U);
    in.wifi_link = Link::WIRELESS;
    for (uint32_t ms = 0U; ms <= 3000U; ms += 20U)
    {
      in.dap.commands += 1U;
      in.dap.running = ((ms / 400U) % 2U) != 0U;
      eng.Update(in, ms, px);
      CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);
    }
  }
}

TEST(rmlink_led_1_to_n_slot_map_and_remote_distinction)
{
  RmlinkLedEngine eng(0U);
  Rgb px[8]{};

  RmlinkLedInput in{};
  in.radio_mode = true;
  in.active_slot = 2U;
  in.valid_mask = static_cast<uint8_t>((1U << 0) | (1U << 2) | (1U << 5));
  in.online_mask = static_cast<uint8_t>((1U << 2) | (1U << 5));

  // Skip boot animation cleanly.
  eng.Update(in, 900U, px);
  // Slot 1, 3, 4, 6, 7 are empty & inactive -> off; slot 0 & 5 occupied anchors -> lit;
  // slot 2 active -> brightest.
  CHECK(SameColor(px[1], Rgb{0, 0, 0}));
  CHECK(SameColor(px[3], Rgb{0, 0, 0}));
  CHECK(PixelSum(px[0]) > 0U);
  CHECK(PixelSum(px[5]) > PixelSum(px[0]));
  CHECK(PixelSum(px[2]) > PixelSum(px[5]));

  // Short press to empty slot 4 triggers selection pop + lights slot 4 while leaving
  // 1/3/6/7 dark.
  in.active_slot = 4U;
  in.slot_switch_seq = 1U;
  eng.Update(in, 920U, px);
  CHECK(SameColor(px[1], Rgb{0, 0, 0}));
  CHECK(PixelSum(px[4]) > 0U);

  // Remote role / pure-remote mode uses symmetric 2x4 wave: LED 0..3 mirrors LED 4..7,
  // independent of valid_mask.
  RmlinkLedInput rem{};
  rem.radio_mode = true;
  rem.role = 2U;
  rem.role_setting = 0U;
  rem.pure_remote_mode = true;
  rem.effective_valid = true;
  rem.remote_active = false;
  rem.valid_mask = (1U << 0);
  eng.Update(rem, 1500U, px);
  for (uint8_t col = 0U; col < 4U; ++col)
  {
    CHECK(SameColor(px[col], px[col + 4U]));
    CHECK(PixelSum(px[col]) > 0U);
  }
}

TEST(rmlink_led_symmetric_hold_warning_and_clear_feedback)
{
  RmlinkLedEngine eng(0U);
  Rgb px[8]{};

  RmlinkLedInput in{};
  in.radio_mode = true;
  in.usb_inited = true;
  in.active_slot = 0U;
  in.valid_mask = 1U;
  in.online_mask = 0U;
  eng.Update(in, 900U, px);

  // Offline valid anchor is blue-dominant vs online green-dominant.
  RmlinkLedInput two = in;
  two.valid_mask = 3U;
  two.online_mask = 2U;
  two.active_slot = 2U;
  eng.Update(two, 940U, px);
  CHECK(px[0].b > px[0].g);
  CHECK(px[1].g > px[1].b);

  // Occupied slot hold < 3 s shows coral-red clear charge; empty slot shows amber pair
  // charge.
  in.button_held = true;
  in.gesture_stage = 1U;
  in.gesture_slot_valid = true;
  in.button_hold_ms = 2000U;
  eng.Update(in, 1100U, px);
  CHECK(px[0].r > px[0].b && px[0].r > px[0].g);
  CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);

  in.gesture_slot_valid = false;
  eng.Update(in, 1120U, px);
  CHECK(px[0].r >= px[0].g && px[0].g > px[0].b);
  CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);

  // 3.0 s clear event flashes red cleanly and respects total power cap.
  in.button_held = false;
  in.gesture_stage = 3U;
  in.valid_mask = 0U;
  in.clear_feedback_seq = 1U;
  in.clear_feedback_cleared = true;
  eng.Update(in, 1140U, px);
  CHECK(px[0].r > px[0].g && px[0].r > px[0].b);
  CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);

  // Pure-remote unpaired uses amber wave; active remote uses green-dominant wave.
  const auto max_col = [&](const Rgb pixels[8]) -> Rgb
  {
    Rgb best = pixels[0];
    for (uint8_t c = 1U; c < 4U; ++c)
    {
      if (PixelSum(pixels[c]) > PixelSum(best))
      {
        best = pixels[c];
      }
    }
    return best;
  };
  RmlinkLedEngine rem_eng(0U);
  RmlinkLedInput rem{};
  rem.radio_mode = true;
  rem.pure_remote_mode = true;
  rem.effective_valid = false;
  rem_eng.Update(rem, 1500U, px);
  const Rgb amb = max_col(px);
  CHECK(PixelSum(amb) > 0U && amb.r >= amb.g && amb.r > amb.b);
  rem.effective_valid = true;
  rem.remote_active = true;
  rem_eng.Update(rem, 1600U, px);
  const Rgb grn = max_col(px);
  CHECK(PixelSum(grn) > 0U && grn.g > grn.r && grn.g > grn.b);

  // Handshake/slot-table cancellation: button_held=true & hold_ms=2500 but
  // gesture_stage=0 must NOT show coral-red/amber hold overlay.
  RmlinkLedInput cancelled = in;
  cancelled.valid_mask = 1U;
  cancelled.online_mask = 0U;
  cancelled.active_slot = 0U;
  cancelled.button_held = true;
  cancelled.button_hold_ms = 2500U;
  cancelled.gesture_stage = 0U;
  cancelled.gesture_slot_valid = true;
  eng.Update(cancelled, 2000U, px);
  CHECK(px[0].b >= px[0].r);

  // Wraparound safety: > 24.86 days (0x80000100 ms) after feedback expiry must not
  // resurrect stale switch/clear/pair overlays.
  RmlinkLedInput trig = in;
  trig.slot_switch_seq = 9U;
  trig.clear_feedback_seq = 9U;
  trig.clear_feedback_cleared = true;
  trig.pair_state = 2U;
  eng.Update(trig, 3000U, px);

  RmlinkLedInput clean{};
  clean.radio_mode = true;
  clean.usb_inited = true;
  clean.active_slot = 2U;
  clean.valid_mask = 1U;
  clean.slot_switch_seq = 9U;
  clean.clear_feedback_seq = 9U;
  clean.pair_state = 0U;
  eng.Update(clean, 5000U, px);  // all feedbacks expired
  const uint32_t late_ms = 5000U + 0x80000100U;
  eng.Update(clean, late_ms, px);
  // Slot 0 should stay dim offline blue, and active empty slot 2 amber without red flash.
  CHECK(px[0].b > px[0].r);
  CHECK(px[2].r >= px[2].g && px[2].r > px[2].b);

  // Full 49.71-day uint32_t wraparound back to start_ms + 100 ms must NOT replay boot
  // sweep (in host slot view, inactive empty slots 3..7 stay off instead of lighting
  // mirrored cols).
  eng.Update(clean, 100U, px);
  CHECK(PixelSum(px[7]) == 0U);
}

TEST(rmlink_led_wifi_wired_vs_wireless_color_contrast)
{
  RmlinkLedEngine eng(0U);
  Rgb px[8]{};

  RmlinkLedInput w{};
  w.radio_mode = false;
  w.wifi_link = Link::WIRED;
  eng.Update(w, 1200U, px);
  for (uint8_t i = 0U; i < 8U; ++i)
  {
    CHECK(px[i].r > px[i].g && px[i].r > px[i].b);
  }
  CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);

  w.wifi_link = Link::WIRELESS;
  eng.Update(w, 1220U, px);
  for (uint8_t i = 0U; i < 8U; ++i)
  {
    CHECK(px[i].b > px[i].r && px[i].g > px[i].r);
  }
  CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);

  w.wifi_link = Link::JOINING;
  eng.Update(w, 1240U, px);
  CHECK(TotalRgbSum(px) <= RmlinkLedEngine::kMaxTotalRgbSum);
}
