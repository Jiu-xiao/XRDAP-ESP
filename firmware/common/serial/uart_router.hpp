// SPDX-License-Identifier: Apache-2.0
#pragma once

// 目标串口路由器（纯逻辑、无 RTOS/ESP-IDF 依赖、无锁 SPSC 环）：
//   - LOCAL：        USB CDC <-> 本板 UART1（有线直通 / 对端离线回落）
//   - RADIO_HOST：   USB CDC <-> 2.4 GHz RadioLink SPSC 环（核 0 生产/消费，核 1
//   消费/生产）
//   - RADIO_REMOTE： 本板 UART1 <-> 2.4 GHz RadioLink SPSC 环
//   - TCP_BRIDGE：   本板 UART1 <-> Wi-Fi TCP 3242 SPSC 环（连入期间独占 UART1，断开交还
//   CDC）
//
// 线缆配置通过单写者序号锁在 USB owner、核 1 控制口/无线与核 0 路由器之间传递，绝不阻塞
// 核 1 或 USB 中断。
//
// Target UART router (pure logic, no RTOS/ESP-IDF dependency, lock-free SPSC rings):
//   - LOCAL:        USB CDC <-> local UART1 (wired passthrough / offline fallback)
//   - RADIO_HOST:   USB CDC <-> 2.4 GHz RadioLink SPSC rings (core 0 <-> core 1)
//   - RADIO_REMOTE: local UART1 <-> 2.4 GHz RadioLink SPSC rings
//   - TCP_BRIDGE:   local UART1 <-> Wi-Fi TCP 3242 SPSC rings (exclusive UART1 ownership)
//
// Line-coding updates pass through single-writer sequence locks between USB owner, core 1
// control/radio and core 0 router, never blocking core 1 or USB interrupts.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "spsc_ring.hpp"
#include "uart_config_conv.hpp"
#include "xrdap/control/control.hpp"
#include "xrdap/radio/uart_channel.hpp"

namespace XrDap
{

/// 串口路由模式 / Active UART routing mode.
enum class UartRouteMode : uint32_t
{
  kLocal = 0U,        ///< USB CDC <-> local UART1
  kRadioHost = 1U,    ///< USB CDC <-> Radio SPSC rings (host probe)
  kRadioRemote = 2U,  ///< local UART1 <-> Radio SPSC rings (remote probe)
  kTcpBridge = 3U,    ///< local UART1 <-> TCP 3242 SPSC rings (exclusive)
};

/// 串口路由统计快照 / Snapshot of UART router counters.
struct UartRouterStats
{
  uint32_t tx_bytes = 0U;  ///< 主机/上位机发往目标方向的字节 / host-to-target bytes
  uint32_t rx_bytes = 0U;  ///< 目标发回主机/上位机方向的字节 / target-to-host bytes
  uint32_t tx_drop = 0U;   ///< 主机->目标方向丢弃字节 / host-to-target dropped bytes
  uint32_t rx_drop = 0U;   ///< 目标->主机方向丢弃字节 / target-to-host dropped bytes
};

/// @brief 核 0 串口路由器的端口适配接口 / Non-blocking port interface driven by core 0.
class UartBytePort
{
 public:
  virtual size_t Read(uint8_t* dst, size_t cap) = 0;
  virtual size_t Write(const uint8_t* src, size_t len) = 0;
  virtual bool ApplyConfig(const Control::UartConfig& cfg) = 0;
  virtual bool ReadyForTx() const { return true; }
  virtual size_t WriteSpace() const { return static_cast<size_t>(-1); }

 protected:
  ~UartBytePort() = default;
};

/// @brief 单写者无锁 UART 配置槽（仅 32 位原子）/ Single-writer lock-free UART config
/// slot
///        using 32-bit atomics only.
class UartConfigSlot
{
 public:
  void Store(const Control::UartConfig& cfg)
  {
    const uint32_t packed = PackFormat(cfg);
    seq_.fetch_add(1U, std::memory_order_acq_rel);
    baud_.store(cfg.baud, std::memory_order_release);
    fmt_.store(packed, std::memory_order_release);
    seq_.fetch_add(1U, std::memory_order_release);
  }

  /// @brief 读取当前偶数序号与配置快照 / Read a consistent config snapshot and its even
  ///        sequence number.
  bool Load(Control::UartConfig& out, uint32_t& seq_out) const
  {
    for (uint32_t attempt = 0U; attempt < 8U; ++attempt)
    {
      const uint32_t s1 = seq_.load(std::memory_order_acquire);
      if ((s1 & 1U) != 0U)
      {
        continue;
      }
      const uint32_t baud = baud_.load(std::memory_order_acquire);
      const uint32_t fmt = fmt_.load(std::memory_order_acquire);
      const uint32_t s2 = seq_.load(std::memory_order_acquire);
      if (s1 == s2)
      {
        out = Unpack(baud, fmt);
        seq_out = s1;
        return true;
      }
    }
    return false;
  }

  uint32_t Sequence() const { return seq_.load(std::memory_order_acquire); }

 private:
  static uint32_t PackFormat(const Control::UartConfig& cfg)
  {
    return static_cast<uint32_t>(cfg.data_bits) |
           (static_cast<uint32_t>(cfg.parity) << 8U) |
           (static_cast<uint32_t>(cfg.stop_bits) << 16U) |
           (static_cast<uint32_t>(cfg.line_state) << 24U);
  }

  static Control::UartConfig Unpack(uint32_t baud, uint32_t fmt)
  {
    Control::UartConfig cfg{};
    cfg.baud = baud;
    cfg.data_bits = static_cast<uint8_t>(fmt & 0xFFU);
    cfg.parity = static_cast<uint8_t>((fmt >> 8U) & 0xFFU);
    cfg.stop_bits = static_cast<uint8_t>((fmt >> 16U) & 0xFFU);
    cfg.line_state = static_cast<uint8_t>((fmt >> 24U) & 0xFFU);
    return cfg;
  }

  std::atomic<uint32_t> seq_{0U};
  std::atomic<uint32_t> baud_{115200U};
  std::atomic<uint32_t> fmt_{8U};
};

/// @brief 目标串口路由器核心（双向各 RingSize 字节 SPSC 环）/ Target UART router core
///        with a pair of RingSize-byte SPSC rings.
template <size_t RingSize = 2048U>
class UartRouterCore
{
 public:
  using WakeFun = void (*)(void* ctx);

  static constexpr size_t kRingSize = RingSize;
  static constexpr size_t kChunkBytes = 256U;

  /// @brief 核 1 RadioLink::SetUartPort 适配器（全非阻塞）/ Non-blocking Radio::UartPort
  ///        adapter executed on core 1.
  class RadioBridge final : public Radio::UartPort
  {
   public:
    explicit RadioBridge(UartRouterCore& owner) : owner_(owner) {}

    uint16_t ReadTx(uint8_t* dst, uint16_t cap) override
    {
      return static_cast<uint16_t>(owner_.PopToExt(dst, cap));
    }

    uint16_t WriteRx(const uint8_t* src, uint16_t len) override
    {
      return static_cast<uint16_t>(owner_.PushFromExt(src, len));
    }

    uint16_t AvailableRxSpace() const override
    {
      return static_cast<uint16_t>(owner_.FromExtWritable());
    }

    uint8_t ApplyConfig(const Radio::UartLineConfig& cfg, uint32_t& applied_baud) override
    {
      LibXR::UART::Configuration libxr_cfg{};
      if (!ToLibxrUartConfig(cfg, libxr_cfg))
      {
        applied_baud = 0U;
        return Control::kStatusBadRequest;
      }
      owner_.OnRadioRemoteConfig(cfg);
      applied_baud = cfg.baud;
      return Control::kStatusOk;
    }

    bool HasTxData() const override { return owner_.ToExtReadable() != 0U; }

   private:
    UartRouterCore& owner_;
  };

  UartRouterCore() : radio_bridge_(*this) { current_cfg_slot_.Store(active_cfg_); }

  /// @brief 注册外部唤醒回调（RADIO 模式下写入 to_ext_ring_ 后唤醒核 1）/ Register
  ///        external wake callback (wakes core 1 when radio TX data is queued).
  void SetExtWakeCallback(WakeFun fn, void* ctx)
  {
    ext_wake_fn_ = fn;
    ext_wake_ctx_ = ctx;
  }

  /// @brief 取 RadioLink::SetUartPort 用的适配器 / Get Radio::UartPort adapter.
  Radio::UartPort& RadioPort() { return radio_bridge_; }

  /// @brief 判定 RADIO 模式下是否允许开启 RadioLink::SetUartActive（落实 #38 门控：
  ///        本地采样活跃且对端离线时不探测，避免每 1 s 30 ms ReachPeer 干扰 70 kHz
  ///        采样）/ Decide whether RadioLink::SetUartActive should be enabled (gates off
  ///        while local sampling is active and peer is offline to avoid 30 ms ReachPeer
  ///        stalls).
  static constexpr bool ShouldEnableRadioUart(bool local_sampling, bool radio_use_remote,
                                              bool cdc_dtr, bool recent_cdc_tx)
  {
    if (local_sampling && !radio_use_remote)
    {
      return false;
    }
    return cdc_dtr || recent_cdc_tx;
  }

  // ---- USB owner（ISR / 任务）入口 / USB owner (ISR or task) entries ----

  /// @brief USB CDC SET_CONTROL_LINE_STATE / UnbindEndpoints 回调（ISR 安全）/ USB CDC
  ///        DTR/RTS callback (ISR-safe).
  void OnCdcControlLineState(bool dtr, bool rts)
  {
    const uint32_t state =
        (dtr ? Control::kUartLineDtr : 0U) | (rts ? Control::kUartLineRts : 0U);
    cdc_line_state_.store(state, std::memory_order_release);
    if (!dtr)
    {
      cdc_tx_activity_.store(0U, std::memory_order_release);
    }
  }

  /// @brief USB CDC SET_LINE_CODING 回调（ISR 安全）/ USB CDC line-coding callback
  ///        (ISR-safe).
  void OnCdcLineCoding(const LibXR::UART::Configuration& libxr_cfg)
  {
    const uint8_t line_state =
        static_cast<uint8_t>(cdc_line_state_.load(std::memory_order_relaxed));
    const Control::UartConfig cfg = FromLibxrUartConfig(libxr_cfg, line_state);
    if (Control::IsValidUartConfig(cfg))
    {
      cdc_cfg_slot_.Store(cfg);
    }
  }

  bool CdcDtr() const
  {
    return (cdc_line_state_.load(std::memory_order_acquire) & Control::kUartLineDtr) !=
           0U;
  }

  uint8_t CdcLineState() const
  {
    return static_cast<uint8_t>(cdc_line_state_.load(std::memory_order_acquire));
  }

  /// @brief 核 1 检查并消费 CDC 近期发送活跃脉冲（兼容不拉 DTR 的串口工具）/ Core 1
  ///        consumes CDC TX activity pulse (for serial terminals that leave DTR low).
  bool ConsumeCdcTxActivity()
  {
    return cdc_tx_activity_.exchange(0U, std::memory_order_acq_rel) != 0U;
  }

  // ---- 控制口（核 1）入口 / Control port (core 1) entries ----

  /// @brief 控制口 0x41 SET：校验并发布新配置（仅核 1 调用）/ Control 0x41 SET:
  ///        validate and publish new config (core 1 only).
  bool SetConfigFromControl(const Control::UartConfig& cfg)
  {
    LibXR::UART::Configuration libxr_cfg{};
    if (!ToLibxrUartConfig(cfg, libxr_cfg))
    {
      return false;
    }
    ctrl_last_cfg_ = cfg;
    ctrl_cfg_slot_.Store(cfg);
    return true;
  }

  /// @brief 控制口 0x41 GET：返回最新生效或刚提交的串口配置 / Control 0x41 GET: return
  ///        current or just-submitted UART config.
  Control::UartConfig CurrentConfig() const
  {
    const uint32_t ctrl_seq = ctrl_cfg_slot_.Sequence();
    if (ctrl_seq != 0U && ctrl_seq != applied_ctrl_seq_.load(std::memory_order_acquire))
    {
      Control::UartConfig pending{};
      uint32_t ignored = 0U;
      if (ctrl_cfg_slot_.Load(pending, ignored))
      {
        return pending;
      }
    }
    Control::UartConfig cfg{};
    uint32_t ignored = 0U;
    if (current_cfg_slot_.Load(cfg, ignored))
    {
      cfg.line_state = CdcLineState();
      return cfg;
    }
    return ctrl_last_cfg_;
  }

  // ---- 核 1 RadioLink 状态与配置同步入口 / Core 1 RadioLink state & config sync ----

  /// @brief 核 1 更新 RadioLink 路由模式（非阻塞）/ Core 1 updates RadioLink mode.
  void SetRadioState(bool use_remote, bool remote_active)
  {
    const UartRouteMode next = use_remote      ? UartRouteMode::kRadioHost
                               : remote_active ? UartRouteMode::kRadioRemote
                                               : UartRouteMode::kLocal;
    desired_mode_.store(static_cast<uint32_t>(next), std::memory_order_release);
    if (next == UartRouteMode::kLocal)
    {
      // 核 1 是 to_ext_ring_ 的消费者，回落本地时可安全丢弃陈旧待发无线字节 /
      // Core 1 owns the consumer side of to_ext_ring_, so discarding is SPSC-safe.
      to_ext_ring_.DiscardAll();
    }
  }

  /// @brief 核 1 取走待向远端下发的 UART 参数（CDC 或 Control 改动时触发）/ Core 1 pops
  ///        pending UART config to sync over radio.
  bool TakePendingRadioTxConfig(Control::UartConfig& out)
  {
    const uint32_t seq = radio_tx_cfg_slot_.Sequence();
    if (seq == 0U || (seq & 1U) != 0U || seq == synced_radio_tx_seq_)
    {
      return false;
    }
    uint32_t loaded_seq = 0U;
    if (!radio_tx_cfg_slot_.Load(out, loaded_seq) || loaded_seq == synced_radio_tx_seq_)
    {
      return false;
    }
    synced_radio_tx_seq_ = loaded_seq;
    return true;
  }

  /// @brief 核 1 RadioPort::ApplyConfig 写入远端下发参数 / Core 1 records remote config.
  void OnRadioRemoteConfig(const Control::UartConfig& cfg)
  {
    radio_rx_cfg_slot_.Store(cfg);
  }

  // ---- Wi-Fi TCP 3242 入口 / Wi-Fi TCP 3242 entries ----

  /// @brief TCP 3242 客户端连接/断开：连入期间仲裁独占本地 UART1，断开交还 USB CDC /
  ///        TCP 3242 client connect/disconnect: exclusive UART1 ownership while
  ///        connected.
  void SetTcpConnected(bool connected)
  {
    if (connected)
    {
      tcp_epoch_.fetch_add(1U, std::memory_order_acq_rel);
      tcp_connected_.store(1U, std::memory_order_release);
      desired_mode_.store(static_cast<uint32_t>(UartRouteMode::kTcpBridge),
                          std::memory_order_release);
      return;
    }
    tcp_disconn_seq_.fetch_add(1U, std::memory_order_acq_rel);
    tcp_connected_.store(0U, std::memory_order_release);
    desired_mode_.store(static_cast<uint32_t>(UartRouteMode::kLocal),
                        std::memory_order_release);
    // TCP 服务端任务是 to_ext_ring_ 的消费者，断开时先清空；等 Pump() 退出 kTcpBridge 后
    // 调用 IsTcpQuiesced() 再二次清空可彻底消除并发残留 / TCP task owns consumer side of
    // to_ext_ring_; pair with IsTcpQuiesced() + DiscardToExt() before next accept.
    to_ext_ring_.DiscardAll();
  }

  /// @brief 断开后确认核 0 Pump() 已退出 kTcpBridge 生产期，不会再往 to_ext_ring_
  /// 写旧字节 /
  ///        True once Core-0 Pump() has finished any pre-disconnect kTcpBridge writes.
  bool IsTcpQuiesced() const
  {
    return !TcpConnected() && tcp_quiesced_seq_.load(std::memory_order_acquire) ==
                                  tcp_disconn_seq_.load(std::memory_order_acquire);
  }

  bool TcpConnected() const
  {
    return tcp_connected_.load(std::memory_order_acquire) != 0U;
  }

  UartRouteMode CurrentMode() const
  {
    return static_cast<UartRouteMode>(current_mode_.load(std::memory_order_acquire));
  }

  // ---- 外部（RadioLink 核 1 或 UartTcpServer）SPSC 环操作 / External SPSC ring ops ----

  size_t ToExtReadable() const { return to_ext_ring_.Readable(); }
  size_t PeekToExt(uint8_t* dst, size_t cap) const { return to_ext_ring_.Peek(dst, cap); }
  size_t ConsumeToExt(size_t n) { return to_ext_ring_.Consume(n); }
  size_t PopToExt(uint8_t* dst, size_t cap) { return to_ext_ring_.Pop(dst, cap); }
  void DiscardToExt() { to_ext_ring_.DiscardAll(); }

  size_t FromExtWritable() const { return from_ext_ring_.Writable(); }
  size_t PushFromExt(const uint8_t* src, size_t len)
  {
    return from_ext_ring_.Push(src, len);
  }

  // ---- 核 0 路由主泵 / Core 0 router pump ----

  /// @brief 核 0 每轮调用：同步配置、切换模式、非阻塞搬运双向字节 / Called on core 0:
  ///        applies configs, handles mode switches, and pumps bytes non-blockingly.
  /// @return 本轮搬运的字节总数（用于决定调度休眠）/ Total bytes moved this step.
  size_t Pump(UartBytePort& cdc, UartBytePort& target_uart)
  {
    // 必须在读 desired_mode_ 之前采样 disconn_seq，确保任何在这之后才发出的断开请求
    // 不会在旧 kTcpBridge 尚未写完前被提前标记为已静止。
    // Sample disconn_seq before reading desired_mode_ so a concurrent disconnect cannot
    // be marked quiesced before an in-flight kTcpBridge write completes.
    const uint32_t disconn_snap = tcp_disconn_seq_.load(std::memory_order_acquire);
    const uint32_t tcp_ep = tcp_epoch_.load(std::memory_order_acquire);
    const UartRouteMode desired =
        static_cast<UartRouteMode>(desired_mode_.load(std::memory_order_acquire));
    const UartRouteMode cur =
        static_cast<UartRouteMode>(current_mode_.load(std::memory_order_relaxed));
    if (desired != cur || tcp_ep != seen_tcp_epoch_)
    {
      // 仅在离开旧外部模式（或 TCP 会话代次切换）时丢弃残留，避免切入新会话时误丢对端
      // 首包 / Discard only when leaving an active external mode (or across TCP session
      // epoch changes) so first bytes of a newly connected session are never lost.
      if (cur != UartRouteMode::kLocal)
      {
        from_ext_ring_.DiscardAll();
      }
      if (cur == UartRouteMode::kLocal)
      {
        local_tx_.Reset();
        local_rx_.Reset();
      }
      seen_tcp_epoch_ = tcp_ep;
      current_mode_.store(static_cast<uint32_t>(desired), std::memory_order_release);
      if (desired == UartRouteMode::kRadioHost)
      {
        // 刚切到无线主机模式时同步当前参数到对端 / Sync current config on host entry.
        radio_tx_cfg_slot_.Store(active_cfg_);
        NotifyExtWake();
      }
    }

    ApplyPendingConfigs(cdc, target_uart);

    size_t moved = 0U;
    switch (desired)
    {
      case UartRouteMode::kLocal:
        moved += PumpPortToPort(cdc, target_uart, /*host_to_target=*/true);
        moved += PumpPortToPort(target_uart, cdc, /*host_to_target=*/false);
        break;
      case UartRouteMode::kRadioHost:
        moved += PumpPortToExt(cdc, /*host_to_target=*/true, /*mark_cdc_tx=*/true);
        moved += PumpExtToPort(cdc, /*host_to_target=*/false);
        break;
      case UartRouteMode::kRadioRemote:
        moved +=
            PumpPortToExt(target_uart, /*host_to_target=*/false, /*mark_cdc_tx=*/false);
        moved += PumpExtToPort(target_uart, /*host_to_target=*/true);
        break;
      case UartRouteMode::kTcpBridge:
        // TCP 独占本地 UART1：排空 CDC OUT 避免主机 USB 阻塞，不写入 UART1 / TCP owns
        // local UART1 exclusively: drain CDC OUT without forwarding to UART1.
        DrainDiscardedCdc(cdc);
        moved +=
            PumpPortToExt(target_uart, /*host_to_target=*/false, /*mark_cdc_tx=*/false);
        moved += PumpExtToPort(target_uart, /*host_to_target=*/true);
        break;
    }
    if (desired != UartRouteMode::kTcpBridge)
    {
      tcp_quiesced_seq_.store(disconn_snap, std::memory_order_release);
    }
    return moved;
  }

  UartRouterStats Stats() const
  {
    UartRouterStats s{};
    s.tx_bytes = tx_bytes_.load(std::memory_order_relaxed);
    s.rx_bytes = rx_bytes_.load(std::memory_order_relaxed);
    s.tx_drop = tx_drop_.load(std::memory_order_relaxed);
    s.rx_drop = rx_drop_.load(std::memory_order_relaxed);
    return s;
  }

 private:
  void NotifyExtWake()
  {
    if (ext_wake_fn_ != nullptr)
    {
      ext_wake_fn_(ext_wake_ctx_);
    }
  }

  void ApplyPendingConfigs(UartBytePort& cdc, UartBytePort& target_uart)
  {
    Control::UartConfig cfg{};
    uint32_t seq = 0U;

    // 1. USB CDC SET_LINE_CODING
    const uint32_t cdc_seq = cdc_cfg_slot_.Sequence();
    if (cdc_seq != 0U && (cdc_seq & 1U) == 0U && cdc_seq != seen_cdc_cfg_seq_ &&
        cdc_cfg_slot_.Load(cfg, seq) && seq != seen_cdc_cfg_seq_)
    {
      seen_cdc_cfg_seq_ = seq;
      active_cfg_ = cfg;
      current_cfg_slot_.Store(active_cfg_);
      local_cfg_dirty_ = true;
      radio_tx_cfg_slot_.Store(active_cfg_);
      NotifyExtWake();
    }

    // 2. 控制口 0x41 SET（若在 RADIO 主机模式，核 1 处理 0x41 时已直接发起
    // RequestUartConfig）
    const uint32_t ctrl_seq = ctrl_cfg_slot_.Sequence();
    if (ctrl_seq != 0U && (ctrl_seq & 1U) == 0U && ctrl_seq != seen_ctrl_cfg_seq_ &&
        ctrl_cfg_slot_.Load(cfg, seq) && seq != seen_ctrl_cfg_seq_)
    {
      seen_ctrl_cfg_seq_ = seq;
      active_cfg_ = cfg;
      current_cfg_slot_.Store(active_cfg_);
      applied_ctrl_seq_.store(seq, std::memory_order_release);
      local_cfg_dirty_ = true;
      (void)cdc.ApplyConfig(active_cfg_);
    }

    // 3. 远端无线下发 kUartConfig
    const uint32_t rrx_seq = radio_rx_cfg_slot_.Sequence();
    if (rrx_seq != 0U && (rrx_seq & 1U) == 0U && rrx_seq != seen_radio_rx_seq_ &&
        radio_rx_cfg_slot_.Load(cfg, seq) && seq != seen_radio_rx_seq_)
    {
      seen_radio_rx_seq_ = seq;
      active_cfg_ = cfg;
      current_cfg_slot_.Store(active_cfg_);
      local_cfg_dirty_ = true;
    }

    if (local_cfg_dirty_)
    {
      if (target_uart.ApplyConfig(active_cfg_))
      {
        local_cfg_dirty_ = false;
      }
    }
  }

  struct LocalTxStaging
  {
    uint8_t buf[kChunkBytes] = {};
    uint16_t head = 0U;
    uint16_t len = 0U;

    size_t Remaining() const { return static_cast<size_t>(len - head); }
    void Reset()
    {
      head = 0U;
      len = 0U;
    }
  };

  size_t PumpPortToPort(UartBytePort& src, UartBytePort& dst, bool host_to_target)
  {
    LocalTxStaging& stage = host_to_target ? local_tx_ : local_rx_;
    if (!dst.ReadyForTx())
    {
      size_t dropped = stage.Remaining();
      if (dropped != 0U)
      {
        stage.Reset();
        AddDrop(host_to_target, dropped);
      }
      uint8_t discard[kChunkBytes];
      const size_t n = src.Read(discard, sizeof(discard));
      if (n != 0U)
      {
        if (host_to_target)
        {
          cdc_tx_activity_.store(1U, std::memory_order_release);
        }
        AddDrop(host_to_target, n);
        dropped += n;
      }
      return dropped;
    }

    size_t moved = 0U;
    while (stage.Remaining() > 0U)
    {
      const size_t wrote = dst.Write(stage.buf + stage.head, stage.Remaining());
      if (wrote == 0U)
      {
        return moved;
      }
      stage.head = static_cast<uint16_t>(stage.head + wrote);
      AddBytes(host_to_target, wrote);
      moved += wrote;
      if (stage.head >= stage.len)
      {
        stage.Reset();
      }
    }

    const size_t dst_space = dst.WriteSpace();
    if (dst_space == 0U)
    {
      return moved;
    }
    const size_t want = dst_space < sizeof(stage.buf) ? dst_space : sizeof(stage.buf);
    const size_t n = src.Read(stage.buf, want);
    if (n == 0U)
    {
      return moved;
    }
    if (host_to_target)
    {
      cdc_tx_activity_.store(1U, std::memory_order_release);
    }
    const size_t wrote = dst.Write(stage.buf, n);
    AddBytes(host_to_target, wrote);
    moved += wrote;
    if (wrote < n)
    {
      stage.head = static_cast<uint16_t>(wrote);
      stage.len = static_cast<uint16_t>(n);
    }
    return moved;
  }

  size_t PumpPortToExt(UartBytePort& src, bool host_to_target, bool mark_cdc_tx)
  {
    const size_t space = to_ext_ring_.Writable();
    if (space == 0U)
    {
      return 0U;
    }
    uint8_t buf[kChunkBytes];
    const size_t want = space < sizeof(buf) ? space : sizeof(buf);
    const size_t n = src.Read(buf, want);
    if (n == 0U)
    {
      return 0U;
    }
    if (mark_cdc_tx)
    {
      cdc_tx_activity_.store(1U, std::memory_order_release);
    }
    const size_t pushed = to_ext_ring_.Push(buf, n);
    AddBytes(host_to_target, pushed);
    if (pushed < n)
    {
      AddDrop(host_to_target, n - pushed);
    }
    if (pushed != 0U)
    {
      NotifyExtWake();
    }
    return n;
  }

  size_t PumpExtToPort(UartBytePort& dst, bool host_to_target)
  {
    const size_t avail = from_ext_ring_.Readable();
    if (avail == 0U)
    {
      return 0U;
    }
    uint8_t buf[kChunkBytes];
    const size_t want = avail < sizeof(buf) ? avail : sizeof(buf);
    const size_t peeked = from_ext_ring_.Peek(buf, want);
    if (peeked == 0U)
    {
      return 0U;
    }
    if (!dst.ReadyForTx())
    {
      // 对端 USB 未配置/未连接时温和丢弃，不卡死接收环 / Drop gently when USB is unbound.
      from_ext_ring_.Consume(peeked);
      AddDrop(host_to_target, peeked);
      return peeked;
    }
    const size_t wrote = dst.Write(buf, peeked);
    if (wrote != 0U)
    {
      from_ext_ring_.Consume(wrote);
      AddBytes(host_to_target, wrote);
    }
    return wrote;
  }

  void DrainDiscardedCdc(UartBytePort& cdc)
  {
    uint8_t discard[64];
    const size_t n = cdc.Read(discard, sizeof(discard));
    if (n != 0U)
    {
      tx_drop_.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
  }

  void AddBytes(bool host_to_target, size_t n)
  {
    if (n == 0U)
    {
      return;
    }
    if (host_to_target)
    {
      tx_bytes_.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
    else
    {
      rx_bytes_.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
  }

  void AddDrop(bool host_to_target, size_t n)
  {
    if (n == 0U)
    {
      return;
    }
    if (host_to_target)
    {
      tx_drop_.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
    else
    {
      rx_drop_.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
  }

  SpscByteRing<RingSize> to_ext_ring_{};
  SpscByteRing<RingSize> from_ext_ring_{};
  LocalTxStaging local_tx_{};
  LocalTxStaging local_rx_{};
  RadioBridge radio_bridge_;

  std::atomic<uint32_t> desired_mode_{static_cast<uint32_t>(UartRouteMode::kLocal)};
  std::atomic<uint32_t> current_mode_{static_cast<uint32_t>(UartRouteMode::kLocal)};
  std::atomic<uint32_t> tcp_connected_{0U};
  std::atomic<uint32_t> tcp_epoch_{0U};
  std::atomic<uint32_t> tcp_disconn_seq_{0U};
  std::atomic<uint32_t> tcp_quiesced_seq_{0U};
  uint32_t seen_tcp_epoch_ = 0U;
  std::atomic<uint32_t> cdc_line_state_{0U};
  std::atomic<uint32_t> cdc_tx_activity_{0U};

  UartConfigSlot cdc_cfg_slot_{};
  UartConfigSlot ctrl_cfg_slot_{};
  UartConfigSlot radio_rx_cfg_slot_{};
  UartConfigSlot radio_tx_cfg_slot_{};
  UartConfigSlot current_cfg_slot_{};

  std::atomic<uint32_t> applied_ctrl_seq_{0U};
  Control::UartConfig ctrl_last_cfg_{};
  Control::UartConfig active_cfg_{};
  uint32_t seen_cdc_cfg_seq_ = 0U;
  uint32_t seen_ctrl_cfg_seq_ = 0U;
  uint32_t seen_radio_rx_seq_ = 0U;
  uint32_t synced_radio_tx_seq_ = 0U;
  bool local_cfg_dirty_ = false;

  std::atomic<uint32_t> tx_bytes_{0U};
  std::atomic<uint32_t> rx_bytes_{0U};
  std::atomic<uint32_t> tx_drop_{0U};
  std::atomic<uint32_t> rx_drop_{0U};

  WakeFun ext_wake_fn_ = nullptr;
  void* ext_wake_ctx_ = nullptr;
};

}  // namespace XrDap
