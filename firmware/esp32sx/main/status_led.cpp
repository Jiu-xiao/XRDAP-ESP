// SPDX-License-Identifier: Apache-2.0
#include "status_led.hpp"

#include <cstdint>

namespace XrDap
{
namespace
{
// WS2812B-2020 规格书 p.4：T0H 220–380 ns，T1H、T0L、T1L 580 ns–1 µs，每位 ≥ 1.25 µs，
// 复位 ≥ 280 µs。led_strip 自带的 WS2812 时序 0 码只有 1.2 µs，所以自己给。
// WS2812B-2020 datasheet p.4: T0H 220-380 ns, T1H/T0L/T1L 580 ns-1 us, each bit
// >= 1.25 us, reset >= 280 us. led_strip's built-in WS2812 0-bit is only 1.2 us.
constexpr led_strip_timings_t kTimings = {300, 750, 1000, 600, 300};
}  // namespace

StatusLed::StatusLed(int gpio, uint32_t count, uint32_t peak)
    : count_(count > 0U ? count : 1U), peak_(peak <= 255U ? peak : 255U)
{
  led_strip_config_t strip = {};
  strip.strip_gpio_num = gpio;
  strip.max_leds = count_;
  strip.led_model = LED_MODEL_CUSTOM;
  strip.timings = kTimings;
  strip.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
  led_strip_rmt_config_t rmt = {};
  rmt.clk_src = RMT_CLK_SRC_DEFAULT;
  rmt.resolution_hz = 10 * 1000 * 1000;
  if (led_strip_new_rmt_device(&strip, &rmt, &strip_) != ESP_OK)
  {
    strip_ = nullptr;
    return;
  }
  for (uint32_t i = 0; i < count_; ++i)
  {
    led_strip_set_pixel(strip_, i, 0, 0, 0);
  }
  led_strip_refresh(strip_);
}

void StatusLed::Show(const Light::Frame& f)
{
  if (strip_ == nullptr)
  {
    return;
  }
  const uint32_t level = peak_ * f.level / 1000U;
  const uint32_t r = f.color.r * level / 255U;
  const uint32_t g = f.color.g * level / 255U;
  const uint32_t b = f.color.b * level / 255U;
  for (uint32_t i = 0; i < count_; ++i)
  {
    led_strip_set_pixel(strip_, i, r, g, b);
  }
  led_strip_refresh(strip_);
}

void StatusLed::ShowPixels(const Light::Rgb* pixels, uint32_t count)
{
  if (strip_ == nullptr || pixels == nullptr)
  {
    return;
  }
  const uint32_t n = (count < count_) ? count : count_;
  for (uint32_t i = 0; i < n; ++i)
  {
    led_strip_set_pixel(strip_, i, pixels[i].r, pixels[i].g, pixels[i].b);
  }
  for (uint32_t i = n; i < count_; ++i)
  {
    led_strip_set_pixel(strip_, i, 0, 0, 0);
  }
  led_strip_refresh(strip_);
}

}  // namespace XrDap
