// SPDX-License-Identifier: Apache-2.0
#include "status_panel.hpp"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xrdap/light/status_light.hpp"

namespace XrDap
{
namespace
{
/// 刷新周期 / Refresh period.
constexpr uint32_t kTickMs = 20;

uint32_t NowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
}  // namespace

bool StatusPanel::Start(int core)
{
  return xTaskCreatePinnedToCore(&StatusPanel::TaskEntry, "panel", 3072, this, 2, nullptr,
                                 core) == pdPASS;
}

void StatusPanel::TaskEntry(void* arg) { static_cast<StatusPanel*>(arg)->Run(); }

void StatusPanel::Run()
{
#if CONFIG_XRDAP_BOARD_XRLINK_S3
  if (rmlink_inputs_ != nullptr)
  {
    RmlinkLedEngine engine(NowMs());
    for (;;)
    {
      vTaskDelay(pdMS_TO_TICKS(kTickMs));
      const uint32_t now = NowMs();
      RmlinkLedInput in = rmlink_inputs_(ctx_);
      in.dap = dap_.Read(now);
      Light::Rgb pixels[RmlinkLedEngine::kLedCount]{};
      engine.Update(in, now, pixels);
      led_.ShowPixels(pixels, RmlinkLedEngine::kLedCount);
    }
  }
#endif
  Light::StatusLight rule(NowMs());
  for (;;)
  {
    vTaskDelay(pdMS_TO_TICKS(kTickMs));
    const uint32_t now = NowMs();
    const LinkInputs in = inputs_(ctx_);
    const DapActivity::State dap = dap_.Read(now);
    led_.Show(rule.Update(ClassifyLink(in, dap.wired), ClassifySetting(in), dap, now));
  }
}

}  // namespace XrDap
