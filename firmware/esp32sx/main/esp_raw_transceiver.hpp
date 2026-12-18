// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>

#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#ifdef ESP_PLATFORM
#include "freertos/task.h"
#endif
#include "libxr_def.hpp"
#include "xrdap/radio/transceiver.hpp"

namespace XrDap
{

/// Raw 802.11 non-QoS Data + promiscuous RX transceiver for XRDAP-Core RadioLink on
/// ESP32-S3 (fixed HT20 MCS1 LGI for both `Rate::kHigh` and `Rate::kLow`).
class EspRawTransceiver
{
 public:
  using WakeFn = void (*)(void* ctx);

  struct ChannelProfile
  {
    static constexpr uint8_t kScanCount = 4U;
    static constexpr uint8_t ScanChannel(uint8_t idx)
    {
      constexpr uint8_t kOrtho[4] = {20U, 70U, 120U, 140U};  // Wi-Fi Ch 1 / 6 / 11 / 13
      return kOrtho[idx % 4U];
    }
    static constexpr uint8_t kScanPasses = 4U;
    static constexpr uint32_t kSettleUs = 300U;
    static constexpr uint32_t kDwellUs =
        20'000U;                              // 80 ms/ch, 4*4*20.3 ms ~ 325 ms (< 1 s)
    static constexpr uint8_t kBanSpan = 10U;  // ban only the failing Wi-Fi channel
  };

  static constexpr uint16_t kMaxPayload = 1032U;
  static constexpr uint8_t kRingSize = 8U;
  static constexpr size_t kTxFrameCap = 24U + 6U + kMaxPayload + 2U;

  EspRawTransceiver() = default;

  void SetWakeCallback(WakeFn fn, void* ctx)
  {
    wake_fn_ = fn;
    wake_ctx_ = ctx;
  }

  /// Set the paired peer's 6-byte factory Wi-Fi STA MAC (used as 802.11 Addr1 unicast
  /// target for hardware MAC ACK/retries when paired).
  void SetPeerMac(bool has_peer, const uint8_t mac[6]);

  LibXR::ErrorCode Start(const Radio::LinkParams& params);
  uint16_t MaxPayload() const { return kMaxPayload; }
  LibXR::ErrorCode Send(const uint8_t* data, uint16_t size);
  bool Sending() const;
  IRAM_ATTR bool HasRx() const
  {
    return ring_head_.load(std::memory_order_acquire) !=
           ring_tail_.load(std::memory_order_relaxed);
  }
  IRAM_ATTR bool RecoveryPending() const { return tx_recovery_pending_; }
  void Poll();
  int Receive(uint8_t* out);
  LibXR::ErrorCode Tune(uint32_t frequency_hz);
  int16_t RssiInstant();
  /// Return the latest valid peer packet RSSI (dBm), or -128 when none seen yet.
  int8_t LastPeerRssi() const
  {
    return last_peer_rssi_.load(std::memory_order_relaxed);
  }
  void PrepareSend() {}

  uint32_t TxPackets() const { return tx_packets_.load(std::memory_order_relaxed); }
  uint32_t TxErrors() const { return tx_errors_.load(std::memory_order_relaxed); }
  uint32_t TxFailStatus() const
  {
    return tx_fail_status_.load(std::memory_order_relaxed);
  }
  uint32_t TxGuardStucks() const
  {
    return tx_guard_stucks_.load(std::memory_order_relaxed);
  }
  uint32_t TxDoneMaxUs() const { return tx_done_max_us_.load(std::memory_order_relaxed); }
  uint32_t RxPackets() const { return rx_packets_.load(std::memory_order_relaxed); }
  uint32_t RxErrors() const { return rx_errors_.load(std::memory_order_relaxed); }
  uint32_t Rearms() const { return rearms_.load(std::memory_order_relaxed); }
  uint32_t Restarts() const { return restarts_.load(std::memory_order_relaxed); }

 private:
  struct RxSlot
  {
    uint16_t len;
    uint8_t data[kMaxPayload];
  };

  static uint8_t MapFrequencyToWifiChannel(uint32_t frequency_hz);
  static uint16_t Crc16Ccitt(uint16_t seed, const uint8_t* data, size_t len);
  static void TxDoneCb(const esp_80211_tx_info_t* tx_info);
  static void PromiscRxCb(void* buf, wifi_promiscuous_pkt_type_t type);

  void HandleTxDone(const esp_80211_tx_info_t* tx_info);
  void HandlePromiscRx(void* buf, wifi_promiscuous_pkt_type_t type);
  void ResetRxStateLocked(bool enable);
  bool StopWifi();
  bool TeardownWifiTask();
  void RecoverStuckTx();
  bool EnsureWifiInitialized();
  bool ConfigureAndStartWifi(wifi_phy_rate_t phy_rate, uint8_t wifi_ch);
#ifdef ESP_PLATFORM
  static void TxWorkerEntry(void* arg);
  void TxWorkerLoop();
  void WaitTxWorkerIdle();
#endif

  Radio::LinkParams active_params_{};
  uint8_t own_mac_[6] = {};
  uint8_t peer_mac_[6] = {};
  uint8_t active_bssid_[6] = {};
  bool has_peer_mac_ = false;
  bool use_unicast_ = false;

  bool wifi_inited_ = false;
  bool wifi_started_ = false;
  bool tx_recovery_pending_ = false;
  wifi_phy_rate_t cur_rate_ = WIFI_PHY_RATE_MCS1_LGI;
  uint8_t cur_wifi_ch_ = 0U;
  wifi_phy_rate_t recovery_rate_ = WIFI_PHY_RATE_MCS1_LGI;
  uint8_t recovery_ch_ = 0U;
  int64_t recover_next_us_ = 0;

  std::atomic<bool> rx_enabled_{false};
  std::atomic<bool> sending_{false};
  std::atomic<bool> tx_err_accounted_{false};
  std::atomic<int64_t> send_start_us_{0};
  mutable portMUX_TYPE rx_mux_ = portMUX_INITIALIZER_UNLOCKED;
  uint32_t rx_epoch_ = 0U;

  RxSlot ring_[kRingSize]{};
  std::atomic<uint8_t> ring_head_{0U};
  std::atomic<uint8_t> ring_tail_{0U};
  uint8_t tx_frame_[kTxFrameCap]{};

  uint16_t last_seq_ctrl_ = 0U;
  bool have_last_seq_ = false;

  std::atomic<int32_t> last_air_rssi_{-100};
  std::atomic<int64_t> last_air_us_{0};
  std::atomic<int8_t> last_peer_rssi_{-128};

  std::atomic<uint32_t> tx_packets_{0U};
  std::atomic<uint32_t> tx_errors_{0U};
  std::atomic<uint32_t> tx_fail_status_{0U};
  std::atomic<uint32_t> tx_guard_stucks_{0U};
  std::atomic<uint32_t> tx_done_max_us_{0U};
  std::atomic<uint32_t> rx_packets_{0U};
  std::atomic<uint32_t> rx_errors_{0U};
  std::atomic<uint32_t> rearms_{0U};
  std::atomic<uint32_t> restarts_{0U};

  WakeFn wake_fn_ = nullptr;
  void* wake_ctx_ = nullptr;
#ifdef ESP_PLATFORM
  TaskHandle_t tx_worker_ = nullptr;
  std::atomic<bool> tx_worker_busy_{false};
  int tx_pending_len_ = 0;
#endif
};

}  // namespace XrDap
