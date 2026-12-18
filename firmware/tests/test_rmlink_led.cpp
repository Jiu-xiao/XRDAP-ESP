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

  // Remote role uses symmetric 2x4 wave: LED 0..3 mirrors LED 4..7, independent of
  // valid_mask.
  RmlinkLedInput rem{};
  rem.radio_mode = true;
  rem.role = 2U;
  rem.role_setting = 3U;
  rem.remote_active = false;
  rem.valid_mask = (1U << 0);
  eng.Update(rem, 1500U, px);
  for (uint8_t col = 0U; col < 4U; ++col)
  {
    CHECK(SameColor(px[col], px[col + 4U]));
    CHECK(PixelSum(px[col]) > 0U);
  }
}
