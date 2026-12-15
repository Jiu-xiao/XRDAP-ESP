// SPDX-License-Identifier: Apache-2.0
#pragma once

// XRDAP Control::UartConfig（遵循 USB CDC ACM 编码）与 LibXR::UART::Configuration
// 的转换。 注意：CDC ACM 的校验位是 0=None, 1=Odd, 2=Even，停止位是 0=1位, 1=1.5位,
// 2=2位； 而 LibXR::UART::Parity 是 NO_PARITY=0, EVEN=1, ODD=2，停止位是 1 或 2。
//
// Conversion between XRDAP Control::UartConfig (USB CDC ACM encoding) and
// LibXR::UART::Configuration. Note that CDC ACM encodes parity as 0=None, 1=Odd, 2=Even
// and stop bits as 0=1, 1=1.5, 2=2, whereas LibXR::UART::Parity uses NO_PARITY=0,
// EVEN=1, ODD=2 and stop_bits as 1 or 2.

#include <cstdint>

#include "uart.hpp"
#include "xrdap/control/control.hpp"

namespace XrDap
{

/// @brief 把 Control::UartConfig 转为 ESP32/LibXR UART 配置 / Convert Control::UartConfig
///        to LibXR::UART::Configuration.
/// @return 支持该参数时为 true；不支持 Mark/Space 校验或 1.5 停止位 / true when
///         supported; rejects Mark/Space parity and 1.5 stop bits.
inline bool ToLibxrUartConfig(const Control::UartConfig& in,
                              LibXR::UART::Configuration& out)
{
  if (!Control::IsValidUartConfig(in))
  {
    return false;
  }
  LibXR::UART::Parity parity = LibXR::UART::Parity::NO_PARITY;
  switch (in.parity)
  {
    case Control::kUartParityNone:
      parity = LibXR::UART::Parity::NO_PARITY;
      break;
    case Control::kUartParityOdd:
      parity = LibXR::UART::Parity::ODD;
      break;
    case Control::kUartParityEven:
      parity = LibXR::UART::Parity::EVEN;
      break;
    default:
      return false;
  }
  uint8_t stop_bits = 1U;
  if (in.stop_bits == Control::kUartStopBits1)
  {
    stop_bits = 1U;
  }
  else if (in.stop_bits == Control::kUartStopBits2)
  {
    stop_bits = 2U;
  }
  else
  {
    return false;
  }
  out.baudrate = in.baud;
  out.parity = parity;
  out.data_bits = in.data_bits;
  out.stop_bits = stop_bits;
  return true;
}

/// @brief 把 LibXR::UART::Configuration 转为 Control::UartConfig / Convert
///        LibXR::UART::Configuration to Control::UartConfig.
inline Control::UartConfig FromLibxrUartConfig(const LibXR::UART::Configuration& in,
                                               uint8_t line_state = 0U)
{
  Control::UartConfig out{};
  out.baud = in.baudrate;
  out.data_bits = in.data_bits;
  switch (in.parity)
  {
    case LibXR::UART::Parity::ODD:
      out.parity = Control::kUartParityOdd;
      break;
    case LibXR::UART::Parity::EVEN:
      out.parity = Control::kUartParityEven;
      break;
    case LibXR::UART::Parity::NO_PARITY:
    default:
      out.parity = Control::kUartParityNone;
      break;
  }
  out.stop_bits =
      (in.stop_bits == 2U) ? Control::kUartStopBits2 : Control::kUartStopBits1;
  out.line_state = line_state;
  return out;
}

}  // namespace XrDap
