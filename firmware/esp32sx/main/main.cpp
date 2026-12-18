// SPDX-License-Identifier: Apache-2.0
// XR-DAP-S3 / XR-DAP-S2：基于 libxr 的 ESP32-S3、ESP32-S2 CMSIS-DAP 调试探针（芯片原生
// USB OTG；板型见 config.hpp）。
//   USB：Bulk v2 的 DAP 接口（支持 SWD，XRLINK-S3/S2 同时支持 JTAG）+ 目标串口透传 CDC
//        （Lite 板关闭 CDC 以省 DIRAM）。
//   控制口（EP0 厂商请求 / TCP / 串口）：0x00..0x0F Wi-Fi、0x10..0x3F RadioLink、
//        0x40 探针诊断快照、0x41 目标串口参数配置。
//   Wi-Fi：连上热点后提供 TCP 3241（DAP）与 TCP 3242（Raw TCP 目标串口透传）。
//   RadioLink（S3）：2.4 GHz 点对点无线 DAP + 无线串口透传子信道（对端离线回落本板
//   UART1）。 串口 DAP：S3 开发板 UART0 上用 libxr Topic 帧提供 CMSIS-DAP。
//
// XR-DAP-S3 / XR-DAP-S2: CMSIS-DAP debug probe for ESP32-S3 and ESP32-S2 built on libxr
// (native USB OTG; board configs in config.hpp).
//   USB:     Bulk v2 DAP interface (SWD, plus JTAG on XRLINK-S3/S2) + target UART CDC
//            passthrough (omitted on Lite to save DIRAM).
//   Control: EP0 vendor requests / TCP / serial for Wi-Fi (0x00..0x0F), RadioLink
//            (0x10..0x3F), probe diagnostics (0x40), and target UART config (0x41).
//   Wi-Fi:   serves TCP 3241 (DAP) and TCP 3242 (Raw TCP target UART passthrough).
//   Radio:   2.4 GHz point-to-point wireless DAP + wireless UART subchannel (S3).
//   Serial:  CMSIS-DAP in libxr Topic frames on UART0 (S3 dev board).

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "config.hpp"
#include "control_handler.hpp"
#if CONFIG_XRDAP_BOARD_XRLINK_S3 || CONFIG_XRDAP_BOARD_S2
#define XRDAP_SX_JTAG 1
#include "daplink_v2_profile_jtag.hpp"
#include "jtag_service.hpp"
#else
#define XRDAP_SX_JTAG 0
#include "daplink_v2_profile_swd.hpp"
#endif
#if !CONFIG_XRDAP_BOARD_LITE
#define XRDAP_SX_TARGET_UART 1
#include "uart_service.hpp"
#else
#define XRDAP_SX_TARGET_UART 0
#endif
#include "dedic_gpio_pin.hpp"
#include "driver/gpio.h"
#include "esp_gpio.hpp"
#include "esp_timebase.hpp"
#include "esp_uart.hpp"
#include "esp_usb.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hold_button.hpp"
#include "libxr.hpp"
#include "probe_app.hpp"
#include "probe_info.hpp"
#include "restart.hpp"
#include "status_panel.hpp"
#include "swd_engine.hpp"
#include "xrdap/control/control.hpp"
#include "xrdap/control/usb_control.hpp"
#include "xrdap/probe/family.hpp"
#if CONFIG_XRDAP_MODE_RADIO
#include "esp_raw_transceiver.hpp"
#include "radio_store.hpp"
#include "xrdap/radio/peer_table.hpp"
#include "xrdap/radio/radio_link.hpp"
#endif
#include "xrdap/serial/serial_link.hpp"
#include "xrdap/vendor/reset_counting_usb.hpp"

namespace
{
using namespace XrDap;

static_assert(XRDAP_SX_JTAG == (Config::kJtagEnabled ? 1 : 0),
              "XRDAP_SX_JTAG macro must match Config::kJtagEnabled");
static_assert(XRDAP_SX_TARGET_UART == (Config::kTargetUartEnabled ? 1 : 0),
              "XRDAP_SX_TARGET_UART macro must match Config::kTargetUartEnabled");

// S3/S2 的 IN 端点只有 EP0 和 EP1 到 EP4。EP1 是 DAP（收发共用），EP2 是 CDC 数据，EP3 的
// IN 是 CDC 通知。缓冲按 64 字节对齐（DMA 缓存行），每个方向至少两倍最大包长。
//
// S3/S2 have IN endpoints EP0 and EP1 to EP4 only. EP1 is DAP (both directions), EP2 CDC
// data, and the IN side of EP3 CDC notifications. Buffers are 64-byte aligned (DMA cache
// line), with at least twice the largest packet per direction.
alignas(64) uint8_t ep0_buffer[128];
alignas(64) uint8_t ep1_dap[4096];
#if XRDAP_SX_TARGET_UART
alignas(64) uint8_t ep2_cdc[1024];
alignas(64) uint8_t ep3_comm[128];
#endif

void RequireStartup(bool ready)
{
  if (!ready)
  {
    // 资源创建失败不能继续初始化或无限等待。
    // A failed allocation must not continue startup or wait forever.
    abort();
  }
}

#if XRDAP_SX_TARGET_UART
uint8_t BuildUartStatusFlags(bool active, bool remote, bool sync_pending)
{
  uint8_t flags = 0U;
  if (active)
  {
    flags = static_cast<uint8_t>(flags | Control::kUartFlagActive);
  }
  if (remote)
  {
    flags = static_cast<uint8_t>(flags | Control::kUartFlagRemote);
  }
  if (sync_pending)
  {
    flags = static_cast<uint8_t>(flags | Control::kUartFlagSyncPending);
  }
  return flags;
}
#endif

using DapBase =
    LibXR::USB::DapLinkV2Class<SwdEngine, Config::kDapPacketSize, Config::kDapPacketCount,
                               Config::kDapPacketSize>;

// USB 的 DAP 接口：套两层装饰，外层承载 EP0 厂商控制口（96 B 缓冲），内层数 USB 端点解绑
// 次数以作废旧会话 / USB DAP interface: outer layer hosts the EP0 vendor control port
// (96 B buffer), inner layer counts USB unbinds to lapse stale sessions.
using DapLink = Control::UsbControlClass<ResetCountingUsb<DapBase>, 96U>;

// SWD/JTAG 相关对象。必须在 Config::kSwdCore 上创建：专用 GPIO 只能在创建它的核上访问 /
// SWD/JTAG objects. They must be created on Config::kSwdCore: a dedicated GPIO is only
// accessible from the core that created it.
struct SwdSet
{
  DedicGpioPin swclk{Config::kSwclkGpio, /*bidirectional=*/false, /*pull_up=*/false,
                     Config::kPadDriveStrength};
  DedicGpioPin swdio{Config::kSwdioGpio, /*bidirectional=*/true, /*pull_up=*/true,
                     Config::kPadDriveStrength};
  SwdEngine swd{swclk, swdio, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000000U};
#if XRDAP_SX_JTAG
  LibXR::Debug::Jtag* jtag = CreateSharedJtag(swclk, swdio);
#endif
};

SwdSet& GetSwdSet()
{
  static SwdSet set;
  return set;
}

bool StartSerialLink(ProbeCore<DapLink>& probe)
{
  using Link = SerialLink<Executor<DapLink>, Config::kDapPacketSize>;
  static LibXR::ESP32UART uart(
      static_cast<uart_port_t>(Config::kSerialUart), Config::kSerialTxGpio,
      Config::kSerialRxGpio, LibXR::ESP32UART::PIN_NO_CHANGE,
      LibXR::ESP32UART::PIN_NO_CHANGE,
      /*rx_buffer_size=*/8192, /*tx_buffer_size=*/4096, /*tx_queue_size=*/5,
      LibXR::UART::Configuration{Config::kSerialBaud, LibXR::UART::Parity::NO_PARITY, 8,
                                 1},
      /*enable_dma=*/false);
  static Link link(probe.exec, uart);
  // ThreadStarter 同步调用，状态保留到固件退出；任务本身不读写此标志。
  // ThreadStarter runs synchronously; this state outlives the link and is not shared
  // with its worker task.
  static bool task_created = false;
  link.SetThreadStarter(
      [](void* ctx, const Link::ThreadConfig&, void (*entry)(void*), void* arg)
      {
        const BaseType_t created = xTaskCreatePinnedToCore(
            entry, "dap_serial", 4096, arg, Config::kSerialPriority, nullptr,
#if CONFIG_IDF_TARGET_ESP32S3
            Config::kIoCore
#else
            Config::kSwdCore
#endif
        );
        *static_cast<bool*>(ctx) = created == pdPASS;
      },
      &task_created);
  const LibXR::ErrorCode started = link.Start();
  return started == LibXR::ErrorCode::OK && task_created;
}

}  // namespace

extern "C" void app_main(void)
{
  static LibXR::ESP32Timebase timebase;
  LibXR::PlatformInit(Config::kLibxrTimerPriority, Config::kLibxrTimerStack);
  // 失败时 RestartLater 立即重启 / RestartLater restarts at once on failure.
  (void)RestartInit();
  // NVS 在 0x86、RadioStore 和状态灯之前初始化一次 / NVS is set up once before 0x86,
  // RadioStore and the status light.
  (void)WifiStaInitStorage();

  // 有 SWDIO 模拟开关的板子（Lite）先把开关接到 SWDIO 引脚那一侧，再建 SWD 对象 / On a
  // board with a SWDIO analog switch (Lite), connect the switch to the SWDIO pin before
  // the SWD objects are built.
  if constexpr (Config::kSwdioSelectGpio >= 0)
  {
    const auto sel = static_cast<gpio_num_t>(Config::kSwdioSelectGpio);
    gpio_reset_pin(sel);
    gpio_set_level(sel, 0);
    gpio_set_direction(sel, GPIO_MODE_OUTPUT);
  }

  // 在 SWD 核上创建对象，用专用静态信号量同步，不占用 app_main 的任务通知。
  // Construct on the SWD core; a dedicated static semaphore leaves task notifications
  // available to app_main's other startup helpers and bounds the wait.
  static StaticSemaphore_t swd_ready_storage;
  const SemaphoreHandle_t swd_ready = xSemaphoreCreateBinaryStatic(&swd_ready_storage);
  RequireStartup(swd_ready != nullptr);
  const BaseType_t swd_created = xTaskCreatePinnedToCore(
      [](void* ctx)
      {
        (void)GetSwdSet();
        const BaseType_t notified = xSemaphoreGive(static_cast<SemaphoreHandle_t>(ctx));
        RequireStartup(notified == pdTRUE);
        vTaskDelete(nullptr);
      },
      "swdinit", 4096, swd_ready, 5, nullptr, Config::kSwdCore);
  RequireStartup(swd_created == pdPASS);
  const BaseType_t swd_signalled = xSemaphoreTake(swd_ready, pdMS_TO_TICKS(5000));
  RequireStartup(swd_signalled == pdTRUE);

  // 目标 nRESET（有的板子才有）：开漏，先写高再设方向，上电时不复位目标 / Target nRESET
  // (on boards that have it): open drain, written high before the direction is set, so
  // power-up does not reset the target.
  LibXR::GPIO* nreset = nullptr;
  if constexpr (Config::kNresetGpio >= 0)
  {
    static LibXR::ESP32GPIO pin(static_cast<gpio_num_t>(Config::kNresetGpio));
    (void)pin.Write(true);
    (void)pin.SetConfig(
        {LibXR::GPIO::Direction::OUTPUT_OPEN_DRAIN, LibXR::GPIO::Pull::UP});
    nreset = &pin;
  }

  static DapLink dap(LibXR::USB::Endpoint::EPNumber::EP1,
                     LibXR::USB::Endpoint::EPNumber::EP1, GetSwdSet().swd, nreset);
#if XRDAP_SX_JTAG
  dap.SetJtag(GetSwdSet().jtag);
#endif

  // 厂商扩展和执行器；所有传输经执行器驱动 DAP / Vendor extension and executor; every
  // transport drives DAP through the executor.
  static ProbeCore<DapLink> probe(dap, GetSwdSet().swd);
  probe.vendor.SetUsbResetSource(&dap.BusResets());
#if !defined(CONFIG_FREERTOS_UNICORE) || !CONFIG_FREERTOS_UNICORE
  static_assert(XRDAP_PORT_DEDICATED_SAMPLER_CORE ==
                    ((Config::kSwdCore != Config::kIoCore) ? 1 : 0),
                "Dedicated sampler core macro must match S3 SWD/IO core split");
#else
  static_assert(XRDAP_PORT_DEDICATED_SAMPLER_CORE == 0,
                "Unicore build must keep shared-core sampler gap enabled");
#endif

#if CONFIG_XRDAP_MODE_RADIO
  SetProbeInfo(dap, ProbeIdentity{Config::kProductName, Config::kProductName,
                                  ProbeSerial(), kFirmwareVersion});

  static uint8_t radio_uid[Radio::kUidSize] = {};
  std::memcpy(radio_uid, ProbeMac(), 6U);
  static constexpr uint8_t kUidTag[6] = {'X', 'R', 'S', '3', '0', '6'};
  std::memcpy(radio_uid + 6U, kUidTag, 6U);

  using S3RadioLink =
      Radio::RadioLink<EspRawTransceiver, Executor<DapLink>, 4, Radio::kUartMaxChunk,
                       Config::kRadioMultiPeer ? Radio::kMaxPeerSlots : 1U>;
  static EspRawTransceiver radio_tx;
  static RadioStore radio_store;
  static S3RadioLink radio_link(radio_tx, probe.exec, radio_store, radio_uid);
  radio_link.SetUsbPipe(
      [](void* ctx, uint8_t* out, uint16_t cap, uint16_t& len, uint32_t& epoch) -> bool
      { return static_cast<DapLink*>(ctx)->TryTakeCommand(out, cap, len, epoch); },
      [](void* ctx, uint32_t epoch, const uint8_t* resp, uint16_t len) -> bool
      { return static_cast<DapLink*>(ctx)->SubmitAsyncResponse(epoch, resp, len); },
      &dap);
  radio_link.SetPeerMacHook(
      [](void* ctx, bool has_peer, const uint8_t* peer_uid)
      { static_cast<EspRawTransceiver*>(ctx)->SetPeerMac(has_peer, peer_uid); },
      &radio_tx);
  static Radio::Settings radio_settings = radio_store.Load();
  static std::atomic<bool> radio_event{true};
  struct RadioWakeCtx
  {
    DapLink* dap;
    std::atomic<bool>* radio_event;
  };
  static RadioWakeCtx radio_wake_ctx{&dap, &radio_event};
  auto wake_radio = [](void* ctx)
  {
    auto* w = static_cast<RadioWakeCtx*>(ctx);
    w->radio_event->store(true, std::memory_order_release);
    w->dap->WakeStep(false);
  };
  radio_tx.SetWakeCallback(wake_radio, &radio_wake_ctx);
#if XRDAP_SX_TARGET_UART
  auto dtr_wake = [](void* ctx, bool in_isr)
  {
    auto* w = static_cast<RadioWakeCtx*>(ctx);
    w->radio_event->store(true, std::memory_order_release);
    w->dap->WakeStep(in_isr);
  };
  LibXR::USB::DeviceClass* cdc_dev =
      TargetUartService::Init(wake_radio, &radio_wake_ctx, dtr_wake, &radio_wake_ctx);
  radio_link.SetUartPort(TargetUartService::RadioPort());
#endif

  struct RadioControlCtx
  {
    ProbeCore<DapLink>* probe;
    S3RadioLink* radio;
    EspRawTransceiver* radio_tx;
  };
  static RadioControlCtx radio_ctrl_ctx{&probe, &radio_link, &radio_tx};
  static ControlHooks radio_ctrl_hooks{};
  radio_ctrl_hooks.primary = [](void* c, const uint8_t* req, uint16_t len, uint8_t* resp,
                                uint16_t cap, uint16_t& out) -> bool
  {
    return static_cast<RadioControlCtx*>(c)->radio->HandleControl(req, len, resp, cap,
                                                                  out);
  };
  radio_ctrl_hooks.primary_ctx = &radio_ctrl_ctx;
  radio_ctrl_hooks.fill_diag = [](void* c, Control::DiagInfo& info)
  {
    auto* rc = static_cast<RadioControlCtx*>(c);
    FillBaseDiagInfo(rc->probe->vendor, /*wifi_mode=*/false, info);
    if (rc->radio->Running())
    {
      info.flags = static_cast<uint8_t>(info.flags | Control::kDiagFlagRadioRunning);
    }
    if (rc->radio->UartUseRemote())
    {
      info.flags = static_cast<uint8_t>(info.flags | Control::kDiagFlagUartRemote);
    }
    info.radio_tx = rc->radio_tx->TxPackets();
    info.radio_rx = rc->radio_tx->RxPackets();
    info.radio_err = rc->radio_tx->TxErrors() + rc->radio_tx->RxErrors();
#if XRDAP_SX_TARGET_UART
    const UartRouterStats rs = TargetUartService::Stats();
    const Radio::UartChannelStats us = rc->radio->UartStats();
    info.uart_tx_bytes = rs.tx_bytes;
    info.uart_rx_bytes = rs.rx_bytes;
    info.uart_tx_drop = rs.tx_drop + us.tx_drop;
    info.uart_rx_drop = rs.rx_drop + us.rx_drop;
    info.uart_retries = us.tx_retries;
#endif
  };
  radio_ctrl_hooks.diag_ctx = &radio_ctrl_ctx;
#if XRDAP_SX_TARGET_UART
  radio_ctrl_hooks.get_uart_config = [](void* c, Control::UartConfig& cfg,
                                        uint8_t& flags) -> bool
  {
    auto* rc = static_cast<RadioControlCtx*>(c);
    cfg = TargetUartService::CurrentConfig();
    flags = BuildUartStatusFlags(
        TargetUartService::CdcDtr() || rc->radio->UartActive() ||
            rc->radio->RemoteUartActive(),
        rc->radio->UartUseRemote(),
        rc->radio->UartUseRemote() && rc->radio->UartChannel().ConfigPending());
    return true;
  };
  radio_ctrl_hooks.set_uart_config = [](void* c, const Control::UartConfig& req_cfg,
                                        Control::UartConfig& applied_cfg,
                                        uint8_t& flags) -> bool
  {
    auto* rc = static_cast<RadioControlCtx*>(c);
    if (!TargetUartService::SetConfigFromControl(req_cfg))
    {
      return false;
    }
    if (rc->radio->UartUseRemote())
    {
      (void)rc->radio->RequestUartConfig(req_cfg);
    }
    applied_cfg = req_cfg;
    flags = BuildUartStatusFlags(
        TargetUartService::CdcDtr() || rc->radio->UartActive() ||
            rc->radio->RemoteUartActive(),
        rc->radio->UartUseRemote(),
        rc->radio->UartUseRemote() && rc->radio->UartChannel().ConfigPending());
    return true;
  };
  radio_ctrl_hooks.uart_ctx = &radio_ctrl_ctx;
#endif

  probe.exec.SetControl(&DispatchControl, &radio_ctrl_hooks);
  dap.BindExecutor(probe.exec);
#if CONFIG_XRDAP_BOARD_XRLINK_S3
  static Radio::PeerTableData radio_peers = radio_store.LoadPeers(radio_settings);
  radio_link.BeginWithPeers(radio_settings, radio_peers, radio_store, false);
#else
  radio_link.Begin(radio_settings, false);
#endif

  static GptimerTick s3_tick(probe.vendor);
  static std::atomic<bool> radio_pair_req{false};
  static std::atomic<uint32_t> radio_slot_cycle_req{0U};
  struct S3ExecCtx
  {
    ProbeCore<DapLink>* probe;
    DapLink* dap;
    S3RadioLink* radio;
    EspRawTransceiver* radio_tx;
    std::atomic<bool>* radio_event;
    std::atomic<bool>* pair_req;
    std::atomic<uint32_t>* slot_cycle_req;
  };
  static S3ExecCtx s3_exec_ctx{&probe,
                               &dap,
                               &radio_link,
                               &radio_tx,
                               &radio_event,
                               &radio_pair_req,
                               &radio_slot_cycle_req};
  const BaseType_t dap_created = xTaskCreatePinnedToCore(
      [](void* arg)
      {
        auto* ctx = static_cast<S3ExecCtx*>(arg);
        s3_tick.Create();
        TickType_t last_radio_tick = xTaskGetTickCount();
        bool radio_busy = ctx->radio->Running();
        constexpr TickType_t kRadioHousekeepingTicks =
            pdMS_TO_TICKS(Config::kRadioPollWaitMs);
#if XRDAP_SX_TARGET_UART
        constexpr TickType_t kCdcTxHoldTicks = pdMS_TO_TICKS(5000U);
        bool cdc_tx_recent = false;
        bool prev_dtr = false;
        TickType_t cdc_tx_since = 0U;
#endif
        for (;;)
        {
          (void)s3_tick.PollSpinTick();
          if (ctx->probe->vendor.SampleDue())
          {
            (void)ctx->probe->vendor.Sample(s3_tick);
          }
          if (ctx->slot_cycle_req != nullptr)
          {
            uint32_t cycles =
                ctx->slot_cycle_req->exchange(0U, std::memory_order_acq_rel);
            while (cycles-- > 0U)
            {
              ctx->radio->CycleSlot();
            }
          }
          if (ctx->pair_req != nullptr &&
              ctx->pair_req->exchange(false, std::memory_order_acq_rel))
          {
            ctx->radio->RequestPairing();
          }
          const TickType_t now_tick = xTaskGetTickCount();
#if XRDAP_SX_TARGET_UART
          const bool dtr = TargetUartService::CdcDtr();
          if (prev_dtr && !dtr)
          {
            cdc_tx_recent = false;
          }
          prev_dtr = dtr;
          if (TargetUartService::ConsumeCdcTxActivity())
          {
            cdc_tx_recent = true;
            cdc_tx_since = now_tick;
          }
          else if (cdc_tx_recent &&
                   static_cast<TickType_t>(now_tick - cdc_tx_since) >= kCdcTxHoldTicks)
          {
            cdc_tx_recent = false;
          }
          const bool use_remote_before = ctx->radio->UartUseRemote();
          const bool want_uart = UartRouterCore<2048U>::ShouldEnableRadioUart(
              ctx->probe->vendor.Sampling(), use_remote_before, dtr, cdc_tx_recent);
          ctx->radio->SetUartActive(want_uart);
          Control::UartConfig pending_cfg{};
          if (TargetUartService::TakePendingRadioTxConfig(pending_cfg))
          {
            if (use_remote_before || want_uart)
            {
              (void)ctx->radio->RequestUartConfig(pending_cfg);
            }
          }
#endif
          const bool radio_due =
              ctx->radio_event->exchange(false, std::memory_order_acq_rel) ||
              ctx->radio_tx->HasRx() || ctx->radio_tx->RecoveryPending() ||
              ctx->radio->NeedsServiceNow() || ctx->radio->PendingPeerSave() ||
              static_cast<TickType_t>(now_tick - last_radio_tick) >=
                  kRadioHousekeepingTicks;
          if (radio_due)
          {
            last_radio_tick = now_tick;
            radio_busy = ctx->radio->Service();
#if XRDAP_SX_TARGET_UART
            TargetUartService::SetRadioState(ctx->radio->UartUseRemote(),
                                             ctx->radio->RemoteUartActive());
#endif
          }
          const bool allow_usb_step =
              ctx->dap->HasPendingStepCommand() ||
              (!ctx->radio->PipelineActive() && ctx->radio->InFlight() == 0U);
          const uint32_t wait_ms =
              (s3_tick.SpinActive() || ctx->radio->PipelineHot())
                  ? 0U
                  : (ctx->radio->InFlight() > 0U || ctx->radio->PairingActive()
                         ? Config::kRadioInFlightWaitMs
                         : ((radio_busy || ctx->radio->PendingPeerSave())
                                ? Config::kRadioPollWaitMs
                                : UINT32_MAX));
          ctx->probe->exec.Run(s3_tick, wait_ms, allow_usb_step);
        }
      },
      "dap", Config::kDapStack, &s3_exec_ctx, Config::kDapPriority, nullptr,
      Config::kSwdCore);
  RequireStartup(dap_created == pdPASS);
#else
#if XRDAP_SX_TARGET_UART
  LibXR::USB::DeviceClass* cdc_dev =
      TargetUartService::Init(nullptr, nullptr, nullptr, nullptr);
#endif
  static ControlHooks wifi_ctrl_hooks{};
  wifi_ctrl_hooks.fallback = &WifiCommand::Control;
  wifi_ctrl_hooks.fallback_ctx = &WifiStaSettings();
  wifi_ctrl_hooks.fill_diag = [](void* c, Control::DiagInfo& info)
  {
    FillBaseDiagInfo(static_cast<ProbeCore<DapLink>*>(c)->vendor, /*wifi_mode=*/true,
                     info);
#if XRDAP_SX_TARGET_UART
    if (TargetUartService::TcpConnected())
    {
      info.flags = static_cast<uint8_t>(info.flags | Control::kDiagFlagUartRemote);
    }
    const UartRouterStats rs = TargetUartService::Stats();
    info.uart_tx_bytes = rs.tx_bytes;
    info.uart_rx_bytes = rs.rx_bytes;
    info.uart_tx_drop = rs.tx_drop;
    info.uart_rx_drop = rs.rx_drop;
#endif
  };
  wifi_ctrl_hooks.diag_ctx = &probe;
#if XRDAP_SX_TARGET_UART
  wifi_ctrl_hooks.get_uart_config = [](void*, Control::UartConfig& cfg,
                                       uint8_t& flags) -> bool
  {
    cfg = TargetUartService::CurrentConfig();
    flags = BuildUartStatusFlags(
        TargetUartService::CdcDtr() || TargetUartService::TcpConnected(),
        TargetUartService::TcpConnected(), false);
    return true;
  };
  wifi_ctrl_hooks.set_uart_config = [](void*, const Control::UartConfig& req_cfg,
                                       Control::UartConfig& applied_cfg,
                                       uint8_t& flags) -> bool
  {
    if (!TargetUartService::SetConfigFromControl(req_cfg))
    {
      return false;
    }
    applied_cfg = req_cfg;
    flags = BuildUartStatusFlags(
        TargetUartService::CdcDtr() || TargetUartService::TcpConnected(),
        TargetUartService::TcpConnected(), false);
    return true;
  };
#endif

  const bool dap_created =
      InstallProbe<true>(probe, dap, WifiStaSettings(), Config::kProductName,
                         Config::kSwdCore, Config::kDapPriority, &wifi_ctrl_hooks);
#if CONFIG_IDF_TARGET_ESP32S2
  RequireStartup(dap_created);
#else
  (void)dap_created;
#endif

  static PostedWifiSettings<Executor<DapLink> > wifi_posted(probe.exec,
                                                            WifiStaSettings());
#endif

  // USB
  static constexpr auto lang = LibXR::USB::DescriptorStrings::MakeLanguagePack(
      LibXR::USB::DescriptorStrings::Language::EN_US, kVendorName,
      Config::kUsbProductName, kSerialPrefix);
  static LibXR::ESP32USBDevice usb(
      {
          {LibXR::RawData{ep0_buffer, sizeof(ep0_buffer)}},
          {LibXR::RawData{ep1_dap, sizeof(ep1_dap)}},
#if XRDAP_SX_TARGET_UART
          {LibXR::RawData{ep2_cdc, sizeof(ep2_cdc)}},
          {LibXR::RawData{ep3_comm, sizeof(ep3_comm)}, true},
#endif
      },
      LibXR::USB::DeviceDescriptor::PacketSize0::SIZE_64, Family::kUsbVid,
      Family::kUsbPid, Config::kUsbBcdDevice, {&lang},
#if XRDAP_SX_TARGET_UART
      {{&dap, cdc_dev}},
#else
      {{&dap}},
#endif
      LibXR::ConstRawData{ProbeMac(), 6});
  usb.Init(false);
  usb.Start(false);

#if XRDAP_SX_TARGET_UART
  (void)TargetUartService::StartRouter();
#endif

  if constexpr (Config::kSerialLink)
  {
    (void)StartSerialLink(probe);
  }

  // 按键 / Buttons.
  static HoldButton* button = nullptr;
#if CONFIG_XRDAP_MODE_RADIO
  if constexpr (Config::kPairButtonGpio >= 0)
  {
    struct PairButtonCtx
    {
      std::atomic<bool>* pair_req;
      std::atomic<uint32_t>* slot_cycle_req;
      DapLink* dap;
    };
    static PairButtonCtx pair_ctx{&radio_pair_req, &radio_slot_cycle_req, &dap};
    constexpr uint32_t pair_hold_ms =
        (Config::kPairButtonGpio == Config::kWifiButtonGpio && !Config::kRadioMultiPeer)
            ? Config::kLitePairMinHoldMs
            : Config::kPairHoldMs;
    constexpr uint32_t short_hold_ms =
        Config::kRadioMultiPeer ? Config::kSlotShortPressMs : 0U;
    auto on_short = [](void* c)
    {
      auto* bc = static_cast<PairButtonCtx*>(c);
      if (bc->slot_cycle_req != nullptr)
      {
        bc->slot_cycle_req->fetch_add(1U, std::memory_order_acq_rel);
        bc->dap->WakeStep(false);
      }
    };
    static HoldButton pair_hold(
        Config::kPairButtonGpio, pair_hold_ms,
        [](void* c)
        {
          auto* bc = static_cast<PairButtonCtx*>(c);
          bc->pair_req->store(true, std::memory_order_release);
          bc->dap->WakeStep(false);
        },
        &pair_ctx, short_hold_ms,
        Config::kRadioMultiPeer ? static_cast<HoldButton::HoldFn>(on_short) : nullptr);
    if (pair_hold.Start(0))
    {
      button = &pair_hold;
    }
  }
#else
  if constexpr (Config::kWifiButtonGpio >= 0)
  {
    static HoldButton hold(
        Config::kWifiButtonGpio, Config::kWifiClearHoldMs,
        [](void*)
        {
          WifiSettings& wifi = wifi_posted;
          if (wifi.Clear(EraseSource::BUTTON))
          {
            wifi.RestartLater();
          }
        },
        nullptr);
    if (hold.Start(0))
    {
      button = &hold;
    }
  }
#endif

#if !CONFIG_XRDAP_MODE_RADIO
  static std::atomic<bool> net_client{false};
#endif
  static StatusLed led(Config::kStatusLedGpio, Config::kStatusLedCount,
                       Config::kStatusLedPeak);
#if CONFIG_XRDAP_BOARD_XRLINK_S3
  static StatusPanel panel(
      led, probe.activity,
      [](void*) -> RmlinkLedInput
      {
        RmlinkLedInput in{};
        in.usb_inited = dap.IsInited();
        in.restart_pending = RestartPending();
        in.button_held = (button != nullptr && button->Held());
        in.button_hold_ms =
            (button != nullptr) ? static_cast<uint16_t>(button->HeldMs()) : 0U;
#if CONFIG_XRDAP_MODE_RADIO
        in.radio_mode = true;
        in.pair_hold_ms = Config::kPairHoldMs;
        const auto snap = radio_link.ReadStatusSnapshot();
        in.role = static_cast<uint8_t>(snap.role);
        in.role_setting = static_cast<uint8_t>(snap.role_setting);
        in.pair_state = static_cast<uint8_t>(snap.pair_state);
        in.remote_active = snap.remote_active;
        in.host_wireless_active = snap.host_wireless_active;
        in.active_slot = snap.active_slot;
        in.valid_mask = snap.valid_mask;
        in.online_mask = snap.online_mask;
        in.slot_switch_seq = snap.slot_switch_seq;
#else
        in.radio_mode = false;
        in.wifi_link =
            ClassifyLink(LinkInputs{net_client.load(), in.usb_inited, WifiStaGetLink(),
                                    in.restart_pending, in.button_held},
                         false);
#endif
        return in;
      },
      nullptr);
#else
  static StatusPanel panel(
      led, probe.activity,
      [](void*)
      {
#if CONFIG_XRDAP_MODE_RADIO
        const bool radio_on =
            radio_link.RemoteActive() || radio_link.CurrentRole() == Radio::Role::HOST;
        const bool radio_pairing = radio_link.Pairing() == Radio::PairState::RUNNING;
        return LinkInputs{radio_on, dap.IsInited(), WifiLink::OFF, RestartPending(),
                          (button != nullptr && button->Held()) || radio_pairing};
#else
        return LinkInputs{net_client.load(), dap.IsInited(), WifiStaGetLink(),
                          RestartPending(), button != nullptr && button->Held()};
#endif
      },
      nullptr);
#endif
  (void)panel.Start(0);

#if !CONFIG_XRDAP_MODE_RADIO
#if CONFIG_IDF_TARGET_ESP32S3
  constexpr int kNetCore = Config::kIoCore;
#else
  constexpr int kNetCore = Config::kSwdCore;
#endif
  const bool net_ok =
      StartNetwork(probe, {Config::kChipName, kNetCore, &net_client,
                           Config::kTargetUartEnabled ? Config::kUartTcpPort : 0U});
#if XRDAP_SX_TARGET_UART
  if (net_ok)
  {
    (void)TargetUartService::StartTcpServer(kNetCore);
  }
#else
  (void)net_ok;
#endif
#endif
}
