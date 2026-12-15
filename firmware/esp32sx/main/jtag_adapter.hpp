// SPDX-License-Identifier: Apache-2.0
#pragma once

// JTAG 适配层：TCK 与 TMS 复用 SwdSet 中已建立的 DedicGpioPin（绝不重写 GPIO 矩阵，
// 保证与 SwdEngine / Xfer24MHzIram 零冲突），TDI/TDO 走 ESP32GPIO；通过薄包装保证
// DAP_Connect(SWD) / DAP_Connect(JTAG) / DAP_Disconnect 切换后引脚输出使能始终正确。
//
// JTAG adapter: TCK and TMS reuse SwdSet's existing DedicGpioPin without touching the
// GPIO matrix (zero conflict with SwdEngine / Xfer24MHzIram), while TDI/TDO use
// ESP32GPIO. A thin wrapper keeps output-enable state clean across SWD/JTAG/Disconnect.

#include <cstdint>

#include "debug/jtag.hpp"
#include "debug/jtag_general_gpio.hpp"
#include "dedic_gpio_pin.hpp"
#include "driver/gpio.h"
#include "esp_cpu.h"
#include "esp_gpio.hpp"
#include "timebase.hpp"

namespace XrDap
{

/// @brief 复用 DedicGpioPin 的非拥有 JTAG 引脚包装（仅开关 GPIO_ENABLE，不动 GPIO 矩阵）/
///        Non-owning JTAG pin wrapper over DedicGpioPin (toggles GPIO_ENABLE only;
///        preserves dedicated GPIO matrix routing).
class DedicJtagPin
{
 public:
  using Direction = LibXR::GPIO::Direction;
  using Pull = LibXR::GPIO::Pull;
  using Configuration = LibXR::GPIO::Configuration;

  explicit DedicJtagPin(DedicGpioPin& pin) : pin_(pin) {}

  LibXR::ErrorCode SetConfig(Configuration cfg) { return pin_.SetConfig(cfg); }
  void Write(bool value) { pin_.Write(value); }
  bool Read() { return pin_.Read(); }

 private:
  DedicGpioPin& pin_;
};

/// @brief 标定 Timebase::BusyLoop 每微秒迭代数，供 JtagGeneralGPIO 计算 TCK 延时 /
///        Calibrate Timebase::BusyLoop iterations per microsecond for JtagGeneralGPIO.
inline uint32_t CalibrateJtagLoopsPerUs(uint32_t cpu_hz)
{
  constexpr uint32_t kSamples = 4096U;
  const uint32_t t0 = esp_cpu_get_cycle_count();
  LibXR::Timebase::BusyLoop(kSamples);
  const uint32_t cycles = esp_cpu_get_cycle_count() - t0;
  const uint32_t cpu_mhz = cpu_hz / 1'000'000U;
  if (cycles == 0U || cpu_mhz == 0U)
  {
    return 48U;
  }
  const uint64_t loops =
      (static_cast<uint64_t>(kSamples) * static_cast<uint64_t>(cpu_mhz)) /
      static_cast<uint64_t>(cycles);
  if (loops < 8U)
  {
    return 8U;
  }
  if (loops > 240U)
  {
    return 240U;
  }
  return static_cast<uint32_t>(loops);
}

/// @brief 共享 SWCLK/SWDIO 专用 GPIO 的 JTAG 驱动（构造于 SWD 核）/ JTAG driver sharing
///        SWCLK/SWDIO dedicated GPIOs (constructed on the SWD core).
class SharedJtag final : public LibXR::Debug::Jtag
{
 public:
  SharedJtag(DedicGpioPin& swclk, DedicGpioPin& swdio, int tdi_gpio, int tdo_gpio,
             int drive_strength, uint32_t cpu_hz)
      : swclk_(swclk),
        swdio_(swdio),
        tck_pin_(swclk),
        tms_pin_(swdio),
        tdi_pin_(static_cast<gpio_num_t>(tdi_gpio)),
        tdo_pin_(static_cast<gpio_num_t>(tdo_gpio)),
        impl_(tck_pin_, tms_pin_, tdi_pin_, tdo_pin_, CalibrateJtagLoopsPerUs(cpu_hz))
  {
    (void)gpio_set_drive_capability(static_cast<gpio_num_t>(tdi_gpio),
                                    static_cast<gpio_drive_cap_t>(drive_strength));
  }

  LibXR::ErrorCode SetClockHz(uint32_t hz) override { return impl_.SetClockHz(hz); }

  void Close() override
  {
    impl_.Close();
    // 断开时释放 SWDIO/TMS 输出驱动，避免覆盖 SwdEngine::Close() 的高阻状态 /
    // Release SWDIO/TMS driver on close so SwdEngine::Close()'s hi-Z state is preserved.
    swdio_.SetOutputEnable(false);
  }

  LibXR::ErrorCode ResetTap() override
  {
    EnsureDrive();
    return impl_.ResetTap();
  }

  LibXR::ErrorCode GotoState(LibXR::Debug::TapState target) override
  {
    EnsureDrive();
    return impl_.GotoState(target);
  }

  LibXR::ErrorCode ShiftIR(uint32_t bits, const uint8_t* in_lsb_first,
                           uint8_t* out_lsb_first) override
  {
    EnsureDrive();
    return impl_.ShiftIR(bits, in_lsb_first, out_lsb_first);
  }

  LibXR::ErrorCode ShiftDR(uint32_t bits, const uint8_t* in_lsb_first,
                           uint8_t* out_lsb_first) override
  {
    EnsureDrive();
    return impl_.ShiftDR(bits, in_lsb_first, out_lsb_first);
  }

  LibXR::ErrorCode Sequence(uint32_t cycles, bool tms, const uint8_t* tdi_lsb_first,
                            uint8_t* tdo_lsb_first) override
  {
    EnsureDrive();
    return impl_.Sequence(cycles, tms, tdi_lsb_first, tdo_lsb_first);
  }

  void IdleClocks(uint32_t cycles) override
  {
    EnsureDrive();
    impl_.IdleClocks(cycles);
  }

 private:
  void EnsureDrive()
  {
    swclk_.SetOutputEnable(true);
    swdio_.SetOutputEnable(true);
  }

  DedicGpioPin& swclk_;
  DedicGpioPin& swdio_;
  DedicJtagPin tck_pin_;
  DedicJtagPin tms_pin_;
  LibXR::ESP32GPIO tdi_pin_;
  LibXR::ESP32GPIO tdo_pin_;
  LibXR::Debug::JtagGeneralGPIO<DedicJtagPin, DedicJtagPin, LibXR::ESP32GPIO,
                                LibXR::ESP32GPIO>
      impl_;
};

}  // namespace XrDap
