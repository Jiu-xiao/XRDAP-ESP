// SPDX-License-Identifier: Apache-2.0
#pragma once

// JTAG 工厂入口（实现位于 Flash 常驻翻译单元 jtag_service.cpp，不占用 S3 IRAM）/
// JTAG factory entry (implemented in Flash-resident jtag_service.cpp to save S3 IRAM).

#include "debug/jtag.hpp"
#include "dedic_gpio_pin.hpp"

namespace XrDap
{

/// @brief 在 SWD 核上构建共享 SWCLK/SWDIO 专用 GPIO 的 JTAG 实例 / Construct a JTAG
///        instance sharing SWCLK/SWDIO dedicated GPIOs on the SWD core.
LibXR::Debug::Jtag* CreateSharedJtag(DedicGpioPin& swclk, DedicGpioPin& swdio);

}  // namespace XrDap
