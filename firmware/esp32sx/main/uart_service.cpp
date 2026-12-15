// SPDX-License-Identifier: Apache-2.0
#include "uart_service.hpp"

#include "config.hpp"

#if !CONFIG_XRDAP_BOARD_LITE
#include "esp_uart.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "probe_config.hpp"
#include "target_cdc_port.hpp"
#if !CONFIG_XRDAP_MODE_RADIO
#include "uart_tcp.hpp"
#endif

namespace XrDap
{
namespace
{
using Router = UartRouterCore<2048U>;

Router& GetRouter()
{
  static Router router;
  return router;
}

TargetCdcPort& GetCdc()
{
  static TargetCdcPort cdc(LibXR::USB::Endpoint::EPNumber::EP2,
                           LibXR::USB::Endpoint::EPNumber::EP2,
                           LibXR::USB::Endpoint::EPNumber::EP3, 1024U, 1024U, 16U);
  return cdc;
}

LibXR::ESP32UART& GetTargetUart()
{
#if CONFIG_IDF_TARGET_ESP32S2
  constexpr size_t kBufBytes = 1024U;
#else
  constexpr size_t kBufBytes = 2048U;
#endif
  static LibXR::ESP32UART uart(
      static_cast<uart_port_t>(Config::kTargetUartPort), Config::kTargetUartTxGpio,
      Config::kTargetUartRxGpio, LibXR::ESP32UART::PIN_NO_CHANGE,
      LibXR::ESP32UART::PIN_NO_CHANGE,
      /*rx_buffer_size=*/kBufBytes, /*tx_buffer_size=*/kBufBytes, /*tx_queue_size=*/16U,
      LibXR::UART::Configuration{115200U, LibXR::UART::Parity::NO_PARITY, 8U, 1U},
      /*enable_dma=*/false);
  return uart;
}

struct CdcHookCtx
{
  Router* router;
  TargetUartService::IsrWakeFun dtr_wake;
  void* dtr_wake_ctx;
};

struct RouterTaskCtx
{
  Router* router;
  LibxrUartBytePort* cdc_port;
  LibxrUartBytePort* target_port;
};

}  // namespace

LibXR::USB::DeviceClass* TargetUartService::Init(WakeFun radio_wake, void* radio_wake_ctx,
                                                 IsrWakeFun dtr_wake, void* dtr_wake_ctx)
{
  Router& router = GetRouter();
  TargetCdcPort& cdc = GetCdc();
  (void)GetTargetUart();

  if (radio_wake != nullptr)
  {
    router.SetExtWakeCallback(radio_wake, radio_wake_ctx);
  }

  static CdcHookCtx hook_ctx{&router, dtr_wake, dtr_wake_ctx};
  cdc.SetHooks(
      [](void* ctx, bool in_isr, bool dtr, bool rts)
      {
        auto* hc = static_cast<CdcHookCtx*>(ctx);
        hc->router->OnCdcControlLineState(dtr, rts);
        if (hc->dtr_wake != nullptr)
        {
          hc->dtr_wake(hc->dtr_wake_ctx, in_isr);
        }
      },
      [](void* ctx, bool, const LibXR::UART::Configuration& cfg)
      { static_cast<CdcHookCtx*>(ctx)->router->OnCdcLineCoding(cfg); }, &hook_ctx);
  return &cdc;
}

bool TargetUartService::StartRouter()
{
  Router& router = GetRouter();
  TargetCdcPort& cdc = GetCdc();
  LibXR::ESP32UART& target_uart = GetTargetUart();

  static LibxrUartBytePort cdc_port(
      cdc, [](void* ctx) -> bool { return static_cast<TargetCdcPort*>(ctx)->IsBound(); },
      &cdc);
  static LibxrUartBytePort target_port(target_uart);
  static RouterTaskCtx task_ctx{&router, &cdc_port, &target_port};
  return xTaskCreatePinnedToCore(
             [](void* arg)
             {
               auto* ctx = static_cast<RouterTaskCtx*>(arg);
               for (;;)
               {
                 size_t moved = 0U;
                 for (uint32_t burst = 0U; burst < 8U; ++burst)
                 {
                   const size_t n = ctx->router->Pump(*ctx->cdc_port, *ctx->target_port);
                   moved += n;
                   if (n == 0U)
                   {
                     break;
                   }
                 }
                 vTaskDelay(moved != 0U ? 1U : pdMS_TO_TICKS(2U));
               }
             },
             "uart_router", Config::kUartRouterStack, &task_ctx,
             Config::kUartRouterPriority, nullptr,
#if CONFIG_IDF_TARGET_ESP32S3
             Config::kIoCore
#else
             Config::kSwdCore
#endif
             ) == pdPASS;
}

bool TargetUartService::StartTcpServer(int core)
{
#if !CONFIG_XRDAP_MODE_RADIO
  static UartTcpServer<Router> server(GetRouter(), Config::kUartTcpPort);
  return server.Start(core);
#else
  (void)core;
  return false;
#endif
}

Radio::UartPort* TargetUartService::RadioPort() { return &GetRouter().RadioPort(); }
bool TargetUartService::CdcDtr() { return GetRouter().CdcDtr(); }
bool TargetUartService::ConsumeCdcTxActivity()
{
  return GetRouter().ConsumeCdcTxActivity();
}
void TargetUartService::SetRadioState(bool use_remote, bool remote_active)
{
  GetRouter().SetRadioState(use_remote, remote_active);
}
bool TargetUartService::TakePendingRadioTxConfig(Control::UartConfig& out)
{
  return GetRouter().TakePendingRadioTxConfig(out);
}
bool TargetUartService::TcpConnected() { return GetRouter().TcpConnected(); }
UartRouterStats TargetUartService::Stats() { return GetRouter().Stats(); }
Control::UartConfig TargetUartService::CurrentConfig()
{
  return GetRouter().CurrentConfig();
}
bool TargetUartService::SetConfigFromControl(const Control::UartConfig& cfg)
{
  return GetRouter().SetConfigFromControl(cfg);
}

}  // namespace XrDap
#endif
