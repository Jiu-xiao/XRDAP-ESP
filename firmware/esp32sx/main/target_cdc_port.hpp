// SPDX-License-Identifier: Apache-2.0
#pragma once

// USB CDC ACM 目标透传串口与非阻塞 LibXR::UART 端口适配器：
//   - TargetCdcPort 继承 LibXR::USB::CDCUart，挂接 SET_CONTROL_LINE_STATE（DTR/RTS）与
//     SET_LINE_CODING（UART::Configuration），并在 UnbindEndpoints 时自动清零 DTR/RTS。
//   - LibxrUartBytePort 将任意 LibXR::UART（CDCUart 或 ESP32UART）以严格非阻塞方式接入
//     UartRouterCore（核 0）。
//
// USB CDC ACM target passthrough port and non-blocking LibXR::UART byte-port adapter:
//   - TargetCdcPort derives from LibXR::USB::CDCUart, hooks SET_CONTROL_LINE_STATE
//     (DTR/RTS) and SET_LINE_CODING (UART::Configuration), and clears DTR/RTS on unbind.
//   - LibxrUartBytePort exposes any LibXR::UART (CDCUart or ESP32UART) to UartRouterCore
//     on core 0 without blocking.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "cdc_uart.hpp"
#include "libxr_cb.hpp"
#include "libxr_rw.hpp"
#include "uart.hpp"
#include "uart_config_conv.hpp"
#include "uart_router.hpp"

namespace XrDap
{

/// @brief 继承 LibXR::USB::CDCUart 的目标透传 CDC 端口 / Target passthrough CDC port
///        inheriting LibXR::USB::CDCUart.
class TargetCdcPort final : public LibXR::USB::CDCUart
{
 public:
  using ControlLineFun = void (*)(void* ctx, bool in_isr, bool dtr, bool rts);
  using LineCodingFun = void (*)(void* ctx, bool in_isr,
                                 const LibXR::UART::Configuration& cfg);

  TargetCdcPort(LibXR::USB::Endpoint::EPNumber data_in_ep_num,
                LibXR::USB::Endpoint::EPNumber data_out_ep_num,
                LibXR::USB::Endpoint::EPNumber comm_ep_num, size_t rx_buffer_size = 1024U,
                size_t tx_buffer_size = 1024U, size_t tx_queue_size = 16U)
      : LibXR::USB::CDCUart(data_in_ep_num, data_out_ep_num, comm_ep_num, rx_buffer_size,
                            tx_buffer_size, tx_queue_size)
  {
  }

  /// @brief 注册 DTR/RTS 与线路编码回调（必须在 usb.Start 前调用）/ Register DTR/RTS
  ///        and line-coding callbacks (call before usb.Start).
  void SetHooks(ControlLineFun line_state_fn, LineCodingFun line_coding_fn, void* ctx)
  {
    line_state_fn_ = line_state_fn;
    line_coding_fn_ = line_coding_fn;
    hook_ctx_ = ctx;

    SetOnSetControlLineStateCallback(LibXR::Callback<bool, bool>::Create(
        [](bool in_isr, TargetCdcPort* self, bool dtr, bool rts)
        {
          if (self->line_state_fn_ != nullptr)
          {
            self->line_state_fn_(self->hook_ctx_, in_isr, dtr, rts);
          }
        },
        this));

    SetOnSetLineCodingCallback(LibXR::Callback<LibXR::UART::Configuration>::Create(
        [](bool in_isr, TargetCdcPort* self, LibXR::UART::Configuration cfg)
        {
          if (self->line_coding_fn_ != nullptr)
          {
            self->line_coding_fn_(self->hook_ctx_, in_isr, cfg);
          }
        },
        this));
  }

  bool IsBound() const { return bound_.load(std::memory_order_acquire) != 0U; }

 protected:
  [[nodiscard]] LibXR::ErrorCode BindEndpoints(LibXR::USB::EndpointPool& pool,
                                               uint8_t first_interface,
                                               bool in_isr) override
  {
    const LibXR::ErrorCode ec =
        LibXR::USB::CDCUart::BindEndpoints(pool, first_interface, in_isr);
    if (ec == LibXR::ErrorCode::OK)
    {
      bound_.store(1U, std::memory_order_release);
    }
    return ec;
  }

  void UnbindEndpoints(LibXR::USB::EndpointPool& pool, bool in_isr) override
  {
    bound_.store(0U, std::memory_order_release);
    LibXR::USB::CDCUart::UnbindEndpoints(pool, in_isr);
    // USB 断开/复位时 CDCBase 已清零 DTR/RTS 但不触发回调，这里补发通知 / CDCBase clears
    // DTR/RTS on unbind without invoking the callback; notify router here.
    if (line_state_fn_ != nullptr)
    {
      line_state_fn_(hook_ctx_, in_isr, false, false);
    }
  }

 private:
  ControlLineFun line_state_fn_ = nullptr;
  LineCodingFun line_coding_fn_ = nullptr;
  void* hook_ctx_ = nullptr;
  std::atomic<uint32_t> bound_{0U};
};

/// @brief 将 LibXR::UART 包装为 UartRouterCore 使用的非阻塞字节端口 / Non-blocking
///        UartBytePort adapter over any LibXR::UART.
class LibxrUartBytePort final : public UartBytePort
{
 public:
  using ReadyFun = bool (*)(void* ctx);

  explicit LibxrUartBytePort(LibXR::UART& uart, ReadyFun ready_fn = nullptr,
                             void* ready_ctx = nullptr)
      : uart_(uart), ready_fn_(ready_fn), ready_ctx_(ready_ctx)
  {
  }

  size_t Read(uint8_t* dst, size_t cap) override
  {
    if (dst == nullptr || cap == 0U || uart_.read_port_ == nullptr)
    {
      return 0U;
    }
    const size_t avail = uart_.read_port_->Size();
    if (avail == 0U)
    {
      return 0U;
    }
    const size_t n = avail < cap ? avail : cap;
    LibXR::ReadOperation op;
    if (uart_.Read(LibXR::RawData{dst, n}, op) != LibXR::ErrorCode::OK)
    {
      return 0U;
    }
    return n;
  }

  size_t Write(const uint8_t* src, size_t len) override
  {
    if (src == nullptr || len == 0U || uart_.write_port_ == nullptr)
    {
      return 0U;
    }
    const size_t space = uart_.write_port_->EmptySize();
    if (space == 0U)
    {
      return 0U;
    }
    const size_t n = len < space ? len : space;
    LibXR::WriteOperation op;
    if (uart_.Write(LibXR::ConstRawData{src, n}, op) != LibXR::ErrorCode::OK)
    {
      return 0U;
    }
    return n;
  }

  bool ApplyConfig(const Control::UartConfig& cfg) override
  {
    LibXR::UART::Configuration libxr_cfg{};
    if (!ToLibxrUartConfig(cfg, libxr_cfg))
    {
      return true;  // 非法参数无需无限重试 / Invalid config: do not retry forever.
    }
    const LibXR::ErrorCode ec = uart_.SetConfig(libxr_cfg, false);
    return ec != LibXR::ErrorCode::BUSY;
  }

  bool ReadyForTx() const override
  {
    return ready_fn_ == nullptr || ready_fn_(ready_ctx_);
  }

  size_t WriteSpace() const override
  {
    return uart_.write_port_ != nullptr ? uart_.write_port_->EmptySize() : 0U;
  }

 private:
  LibXR::UART& uart_;
  ReadyFun ready_fn_ = nullptr;
  void* ready_ctx_ = nullptr;
};

}  // namespace XrDap
