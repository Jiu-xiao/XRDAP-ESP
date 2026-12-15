// SPDX-License-Identifier: Apache-2.0
#pragma once

// 各芯片相同的启动步骤：XRDAP-Core 的厂商扩展和命令执行器，执行任务，Wi-Fi、TCP 服务和
// mDNS。各芯片的 main.cpp 只做自己特有的部分（SWD 对象、S2 和 S3 的 USB 设备、
// 串口链路和命令行）。所有传输经同一个执行器驱动 DAP；探针一次只使用一条传输由使用者
// 保证，探针不仲裁（XRDAP-Core docs/protocol.md 3.1）。
//
// Start-up steps shared by every chip: XRDAP-Core's vendor extension and command
// executor, the execution task, Wi-Fi, the TCP server and mDNS. Each chip's
// main.cpp only does its own parts (the SWD objects, the S2 and S3 USB device, the serial
// link and the console). Every transport drives DAP through the one executor; that the
// probe is used over one transport at a time is up to the user, the probe does not
// arbitrate (XRDAP-Core docs/protocol.md 3.1).

#include <atomic>
#include <cstdint>

#include "control_handler.hpp"
#include "dap_tcp.hpp"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mdns_service.hpp"
#include "probe_config.hpp"
#include "probe_info.hpp"
#include "tick_timer.hpp"
#include "wifi_command.hpp"
#include "wifi_posted.hpp"
#include "wifi_sta.hpp"
#include "xrdap/control/usb_control.hpp"
#include "xrdap/session/executor.hpp"

namespace XrDap
{

/// XRDAP-Core 的探针对象：厂商扩展、DAP 活动和命令执行器 / XRDAP-Core probe objects:
/// vendor extension, DAP activity and command executor.
/// @tparam DapT libxr DAP 类 / libxr DAP class.
template <typename DapT>
struct ProbeCore
{
  /// @brief 构造并把执行器的命令钩子装到 dap 上 / Construct and install the executor's
  ///        command hook on dap.
  /// @note app_main 里构造一次；dap 和 swd 的生命周期需长于本对象 / Construct once in
  ///       app_main; dap and swd must outlive this object.
  ProbeCore(DapT& dap, LibXR::Debug::Swd& swd) : vendor(swd), exec(dap, vendor, activity)
  {
  }

  DapVendor vendor;      ///< 0x80 到 0x85 和附加的 0x86 / 0x80 to 0x85 plus 0x86.
  DapActivity activity;  ///< 给状态灯的 DAP 活动 / DAP activity for the status light.
  Executor<DapT> exec;   ///< 唯一的命令执行器 / The single command executor.
};

/// @brief 创建执行任务：固定在 SWD 所在的核上，USB 命令、别的链路投来的请求和采样都在这里
///        一件一件做 / Create the execution task: pinned to the core that drives SWD,
///        where USB commands, requests posted by other links and sampling are done one
///        after the other.
/// @param core 必须是 SWD 所在的核 / Must be the core that drives SWD.
/// @param priority 应为该核上最高 / Should be the highest on that core.
/// @return 任务创建失败（内存不足）时返回 false / False when the task could not be
///         created (out of memory).
template <typename DapT>
bool StartExecutionTask(ProbeCore<DapT>& probe, int core, unsigned priority)
{
  static GptimerTick tick(probe.vendor);
  return xTaskCreatePinnedToCore(
             +[](void* arg)
             {
               auto& core = *static_cast<ProbeCore<DapT>*>(arg);
               tick.Create();
               for (;;)
               {
                 (void)tick.PollSpinTick();
                 core.exec.Run(tick, tick.SpinActive() ? 0U : UINT32_MAX);
               }
             },
             "dap", Config::kDapStack, &probe, priority, nullptr, core) == pdPASS;
}

/// @brief 填充芯片通用的堆/运行时间/采样/Wi-Fi 诊断快照 / Populate common ESP diagnostics
///        snapshot (heap, uptime, sampling, Wi-Fi state).
inline void FillBaseDiagInfo(const DapVendor& vendor, bool wifi_mode,
                             Control::DiagInfo& info)
{
  constexpr uint32_t kCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  info.free_heap = static_cast<uint32_t>(heap_caps_get_free_size(kCaps));
  info.min_free_heap = static_cast<uint32_t>(heap_caps_get_minimum_free_size(kCaps));
  info.uptime_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
  if (wifi_mode && WifiStaGetLink() == WifiLink::UP)
  {
    info.flags = static_cast<uint8_t>(info.flags | Control::kDiagFlagWifiConnected);
  }
  if (vendor.Sampling())
  {
    info.flags = static_cast<uint8_t>(info.flags | Control::kDiagFlagSampling);
  }
}

/// @brief 设置 DAP_Info 身份，挂上 0x86 Wi-Fi 命令和控制口，启动执行任务 / Set the
///        DAP_Info identity, attach 0x86 Wi-Fi and control handlers, and start execution.
/// @param wifi 0x86 读写的 Wi-Fi 设置，生命周期需长于 probe / Wi-Fi settings behind 0x86;
///        must outlive probe.
/// @param product DAP_Info 产品名，例如 "XR-DAP-S3" / DAP_Info product, e.g. "XR-DAP-S3".
/// @tparam kUsbControl 在 USB 上提供控制口（EP0 厂商请求）/ Offer the control port over
///         USB (EP0 vendor requests).
/// @param core SWD 所在的核 / Core that owns the SWD pins.
/// @param priority 执行任务优先级 / Execution task priority.
/// @param control_hooks 可选自定义控制口分发钩子；为空时自动启用 0x40 诊断 + Wi-Fi 控制 /
///        Optional custom control hooks; when null, enables 0x40 diag + Wi-Fi control.
/// @return 执行任务建不起来时返回 false / False when the execution task cannot be
///         created.
/// @note 在 app_main 里、DAP 命令开始处理之前调用一次 / Call once from app_main before
///       DAP commands are processed.
template <bool kUsbControl = false, typename DapT>
bool InstallProbe(ProbeCore<DapT>& probe, DapT& dap, WifiSettings& wifi,
                  const char* product, int core, unsigned priority,
                  const ControlHooks* control_hooks = nullptr)
{
  SetProbeInfo(dap, ProbeIdentity{product, product, ProbeSerial(), kFirmwareVersion});
  probe.vendor.SetExtraCommand(WifiCommand::kCmd, Vendor::kFeatureWifi,
                               &WifiCommand::Handle, &wifi, &WifiCommand::Length);
  if (control_hooks != nullptr)
  {
    probe.exec.SetControl(&DispatchControl, const_cast<ControlHooks*>(control_hooks));
  }
  else
  {
    static ControlHooks default_hooks{};
    default_hooks.fallback = &WifiCommand::Control;
    default_hooks.fallback_ctx = &wifi;
    default_hooks.fill_diag = [](void* ctx, Control::DiagInfo& info)
    { FillBaseDiagInfo(*static_cast<const DapVendor*>(ctx), /*wifi_mode=*/true, info); };
    default_hooks.diag_ctx = &probe.vendor;
    probe.exec.SetControl(&DispatchControl, &default_hooks);
  }
  if constexpr (kUsbControl)
  {
    dap.BindExecutor(probe.exec);
  }
  return StartExecutionTask(probe, core, priority);
}

/// 网络服务的参数 / Network service options.
struct NetworkOptions
{
  /// mDNS TXT 里的芯片名，例如 "esp32s3" / Chip name for the mDNS TXT, e.g. "esp32s3".
  const char* chip;
  /// 服务任务所在的核，须能访问 SWD / Core for the server task; must reach the SWD pins.
  int core;
  /// 有网络客户端时置 true，可为空（给状态灯）/ Set to true while a network client is
  /// connected; may be null (for the status light).
  std::atomic<bool>* client;
  /// Wi-Fi Raw TCP 串口透传端口（0 表示不广播）/ Raw TCP UART port (0 if absent).
  uint16_t uart_port = 0U;
};

/// @brief 连 Wi-Fi，启动 TCP（OpenOCD）服务及 mDNS / Join Wi-Fi and start the TCP
///        (OpenOCD) service plus mDNS.
/// @return Wi-Fi 没有启动（没有热点参数）或服务任务建不起来时返回 false / False when
///         Wi-Fi is not started (no credentials) or the server task cannot be created.
/// @note app_main 里调用一次。最多阻塞 Config::kWifiWaitMs；没连上时 Wi-Fi 在后台重连，
///       服务照常启动 / Call once from app_main. Blocks for up to Config::kWifiWaitMs; if
///       not yet joined, Wi-Fi keeps reconnecting in the background and the services
///       start anyway.
template <typename DapT>
bool StartNetwork(ProbeCore<DapT>& probe, const NetworkOptions& opt)
{
  const esp_err_t wifi = WifiStaStart(Config::kWifiWaitMs);
  if (wifi != ESP_OK && wifi != ESP_ERR_TIMEOUT)
  {
    return false;
  }
  static DapTcpServer<Executor<DapT>> server(probe.exec, Config::kTcpPort, opt.client);
  if (!server.Start(opt.core))
  {
    return false;
  }
  (void)MdnsStart(opt.chip, Config::kTcpPort, opt.uart_port);
  return true;
}

}  // namespace XrDap
