// SPDX-License-Identifier: Apache-2.0
#include "jtag_service.hpp"

#include "config.hpp"

#if CONFIG_XRDAP_BOARD_XRLINK_S3 || CONFIG_XRDAP_BOARD_S2
#include "jtag_adapter.hpp"
#endif

namespace XrDap
{

LibXR::Debug::Jtag* CreateSharedJtag(DedicGpioPin& swclk, DedicGpioPin& swdio)
{
#if CONFIG_XRDAP_BOARD_XRLINK_S3 || CONFIG_XRDAP_BOARD_S2
  static SharedJtag jtag(swclk, swdio, Config::kTdiGpio, Config::kTdoGpio,
                         Config::kPadDriveStrength,
                         CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000000U);
  return &jtag;
#else
  (void)swclk;
  (void)swdio;
  return nullptr;
#endif
}

}  // namespace XrDap
