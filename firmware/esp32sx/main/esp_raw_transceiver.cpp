// SPDX-License-Identifier: Apache-2.0
#include "esp_raw_transceiver.hpp"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#if !defined(ESP_PLATFORM) || CONFIG_XRDAP_MODE_RADIO

#include <array>
#include <cstring>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_mac.h"
#ifdef ESP_PLATFORM
#include "esp_rom_sys.h"
#endif
#include "esp_timer.h"
#include "xrdap/radio/channel.hpp"
#include "xrdap/radio/identity.hpp"

namespace XrDap
{
namespace
{
constexpr size_t kMacHdrLen = 24U;
constexpr size_t kMacFcsLen = 4U;
constexpr uint16_t kWireMagic = 0x5258U;  // "XR" little-endian
constexpr size_t kWireHdrLen = 6U;        // magic(2) + crc_seed(2) + len_le16(2)
constexpr size_t kWireCrcLen = 2U;
constexpr int64_t kSendGuardUs = 60000LL;
constexpr int64_t kRecoveryBackoffUs = 15000LL;
constexpr int64_t kRssiWindowUs = 2500LL;

EspRawTransceiver* s_instance = nullptr;

wifi_phy_rate_t RateToPhy(Radio::Rate rate)
{
  // ESP32-S3 USB 1.1 FS tops out near 817 KiB/s, which MCS1_LGI (13 Mbps) already
  // saturates with 0% close-range retries while outperforming MCS3 and MCS0 at range.
  (void)rate;
  return WIFI_PHY_RATE_MCS1_LGI;
}

constexpr uint16_t Crc16Entry(uint8_t byte)
{
  uint16_t crc = static_cast<uint16_t>(byte) << 8;
  for (int bit = 0; bit < 8; ++bit)
  {
    crc = ((crc & 0x8000U) != 0U) ? static_cast<uint16_t>((crc << 1) ^ 0x1021U)
                                  : static_cast<uint16_t>(crc << 1);
  }
  return crc;
}

constexpr auto BuildCrc16Table()
{
  std::array<uint16_t, 256> tbl{};
  for (size_t i = 0; i < tbl.size(); ++i)
  {
    tbl[i] = Crc16Entry(static_cast<uint8_t>(i));
  }
  return tbl;
}

static const DRAM_ATTR std::array<uint16_t, 256> kCrc16Table = BuildCrc16Table();

constexpr uint16_t Crc16CcittConstexpr(uint16_t seed, const char* s, size_t len)
{
  constexpr auto tbl = BuildCrc16Table();
  uint16_t crc = seed;
  for (size_t i = 0; i < len; ++i)
  {
    const uint8_t idx = static_cast<uint8_t>((crc >> 8) ^ static_cast<uint8_t>(s[i]));
    crc = static_cast<uint16_t>((crc << 8) ^ tbl[idx]);
  }
  return crc;
}

static_assert(Crc16CcittConstexpr(0xFFFFU, "123456789", 9) == 0x29B1U,
              "CRC-16/CCITT-FALSE mismatch");
}  // namespace

uint8_t EspRawTransceiver::MapFrequencyToWifiChannel(uint32_t frequency_hz)
{
  // Map RadioLink's shared control channel F (2448.5 MHz) cleanly onto Wi-Fi Ch 11
  // so it avoids common Wi-Fi Ch 1/6 interference and aligns both probes.
  if (frequency_hz == Radio::ChannelHz(Radio::kControlChannel))
  {
    return 11U;
  }
  const int mhz = static_cast<int>(frequency_hz / 1'000'000U);
  int ch = (mhz - 2407 + 2) / 5;
  if (ch < 1)
  {
    ch = 1;
  }
  else if (ch > 13)
  {
    ch = 13;
  }
  return static_cast<uint8_t>(ch);
}

IRAM_ATTR uint16_t EspRawTransceiver::Crc16Ccitt(uint16_t seed, const uint8_t* data,
                                                 size_t len)
{
  uint16_t crc = seed;
  for (size_t i = 0; i < len; ++i)
  {
    const uint8_t idx = static_cast<uint8_t>((crc >> 8) ^ data[i]);
    crc = static_cast<uint16_t>((crc << 8) ^ kCrc16Table[idx]);
  }
  return crc;
}

void EspRawTransceiver::SetPeerMac(bool has_peer, const uint8_t mac[6])
{
  has_peer_mac_ = has_peer;
  if (has_peer && mac != nullptr)
  {
    std::memcpy(peer_mac_, mac, 6U);
  }
  else
  {
    std::memset(peer_mac_, 0, 6U);
  }
}

IRAM_ATTR void EspRawTransceiver::TxDoneCb(const esp_80211_tx_info_t* tx_info)
{
  if (s_instance != nullptr)
  {
    s_instance->HandleTxDone(tx_info);
  }
}

IRAM_ATTR void EspRawTransceiver::PromiscRxCb(void* buf, wifi_promiscuous_pkt_type_t type)
{
  if (s_instance != nullptr)
  {
    s_instance->HandlePromiscRx(buf, type);
  }
}

IRAM_ATTR void EspRawTransceiver::HandleTxDone(const esp_80211_tx_info_t* tx_info)
{
  if (tx_info != nullptr && tx_info->tx_status == WIFI_SEND_SUCCESS)
  {
    const int64_t dt_us =
        esp_timer_get_time() - send_start_us_.load(std::memory_order_relaxed);
    if (dt_us > 0)
    {
      const uint32_t dt32 = static_cast<uint32_t>(dt_us);
      uint32_t prev = tx_done_max_us_.load(std::memory_order_relaxed);
      while (dt32 > prev && !tx_done_max_us_.compare_exchange_weak(
                                prev, dt32, std::memory_order_relaxed))
      {
      }
    }
    tx_packets_.fetch_add(1U, std::memory_order_relaxed);
  }
  else
  {
    tx_fail_status_.fetch_add(1U, std::memory_order_relaxed);
    if (!tx_err_accounted_.exchange(true, std::memory_order_acq_rel))
    {
      tx_errors_.fetch_add(1U, std::memory_order_relaxed);
    }
  }
  sending_.store(false, std::memory_order_release);
  if (wake_fn_ != nullptr)
  {
    wake_fn_(wake_ctx_);
  }
}

IRAM_ATTR void EspRawTransceiver::HandlePromiscRx(void* buf,
                                                  wifi_promiscuous_pkt_type_t type)
{
  if (buf == nullptr)
  {
    return;
  }
  const auto* pkt = static_cast<const wifi_promiscuous_pkt_t*>(buf);
  bool rx_active = false;
  portENTER_CRITICAL(&rx_mux_);
  rx_active = rx_enabled_.load(std::memory_order_relaxed) &&
              (pkt->rx_ctrl.channel == cur_wifi_ch_);
  if (rx_active)
  {
    last_air_rssi_.store(pkt->rx_ctrl.rssi, std::memory_order_relaxed);
    last_air_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
  }
  portEXIT_CRITICAL(&rx_mux_);
  if (!rx_active)
  {
    return;
  }

  if (type != WIFI_PKT_DATA)
  {
    return;
  }
  const uint32_t sig_len = pkt->rx_ctrl.sig_len;
  if (sig_len < kMacHdrLen + kWireHdrLen + 1U + kWireCrcLen + kMacFcsLen)
  {
    return;
  }

  const uint8_t* p = pkt->payload;
  const uint16_t fc = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
  // Non-QoS Data frame, ToDS=0, FromDS=0
  if ((fc & 0x00FCU) != 0x0008U || (fc & 0x0300U) != 0x0000U)
  {
    return;
  }
  if (std::memcmp(&p[10], own_mac_, 6U) == 0)
  {
    return;
  }
  static const DRAM_ATTR uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  if (std::memcmp(&p[4], own_mac_, 6U) != 0 && std::memcmp(&p[4], kBroadcast, 6U) != 0)
  {
    return;
  }

  const uint8_t* body = p + kMacHdrLen;
  const uint16_t magic =
      static_cast<uint16_t>(body[0]) | (static_cast<uint16_t>(body[1]) << 8);
  const uint16_t seed =
      static_cast<uint16_t>(body[2]) | (static_cast<uint16_t>(body[3]) << 8);
  const uint16_t payload_len =
      static_cast<uint16_t>(body[4]) | (static_cast<uint16_t>(body[5]) << 8);
  if (magic != kWireMagic || payload_len == 0U || payload_len > kMaxPayload)
  {
    return;
  }
  const size_t body_len = kWireHdrLen + static_cast<size_t>(payload_len);
  if (kMacHdrLen + body_len + kWireCrcLen + kMacFcsLen > sig_len)
  {
    rx_errors_.fetch_add(1U, std::memory_order_relaxed);
    return;
  }

  bool match = false;
  uint32_t snap_epoch = 0U;
  uint16_t snap_seed = 0U;
  portENTER_CRITICAL(&rx_mux_);
  if (rx_enabled_.load(std::memory_order_relaxed) &&
      pkt->rx_ctrl.channel == cur_wifi_ch_ &&
      std::memcmp(&p[16], active_bssid_, 6U) == 0 && seed == active_params_.crc_seed)
  {
    match = true;
    snap_epoch = rx_epoch_;
    snap_seed = active_params_.crc_seed;
  }
  portEXIT_CRITICAL(&rx_mux_);
  if (!match)
  {
    return;
  }

  const uint16_t rx_crc = static_cast<uint16_t>(body[body_len]) |
                          (static_cast<uint16_t>(body[body_len + 1U]) << 8);
  const bool crc_ok = (Crc16Ccitt(snap_seed, body, body_len) == rx_crc);

  bool stale = false;
  bool enqueued = false;
  bool crc_err = false;
  bool overflow = false;
  portENTER_CRITICAL(&rx_mux_);
  if (!rx_enabled_.load(std::memory_order_relaxed) || rx_epoch_ != snap_epoch)
  {
    stale = true;
  }
  else if (!crc_ok)
  {
    crc_err = true;
  }
  else
  {
    const int32_t rssi_raw = pkt->rx_ctrl.rssi;
    const int8_t rssi_clamped =
        static_cast<int8_t>(rssi_raw < -127 ? -127 : (rssi_raw > 0 ? 0 : rssi_raw));
    last_peer_rssi_.store(rssi_clamped, std::memory_order_relaxed);

    // Deduplicate 802.11 hardware MAC retries on Retry bit.
    const uint16_t seq_ctrl =
        static_cast<uint16_t>(p[22]) | (static_cast<uint16_t>(p[23]) << 8);
    if ((fc & 0x0800U) == 0U || !have_last_seq_ || seq_ctrl != last_seq_ctrl_)
    {
      last_seq_ctrl_ = seq_ctrl;
      have_last_seq_ = true;

      const uint8_t head = ring_head_.load(std::memory_order_relaxed);
      const uint8_t next = static_cast<uint8_t>((head + 1U) % kRingSize);
      if (next == ring_tail_.load(std::memory_order_acquire))
      {
        overflow = true;
      }
      else
      {
        ring_[head].len = payload_len;
        std::memcpy(ring_[head].data, body + kWireHdrLen, payload_len);
        ring_head_.store(next, std::memory_order_release);
        enqueued = true;
      }
    }
  }
  portEXIT_CRITICAL(&rx_mux_);
  if (stale)
  {
    return;
  }

  if (crc_err)
  {
    rx_errors_.fetch_add(1U, std::memory_order_relaxed);
    return;
  }
  if (overflow)
  {
    rearms_.fetch_add(1U, std::memory_order_relaxed);
    return;
  }
  if (enqueued)
  {
    rx_packets_.fetch_add(1U, std::memory_order_relaxed);
    if (wake_fn_ != nullptr)
    {
      wake_fn_(wake_ctx_);
    }
  }
}

bool EspRawTransceiver::EnsureWifiInitialized()
{
  if (wifi_inited_)
  {
    return true;
  }
  s_instance = this;
  const esp_err_t loop_err = esp_event_loop_create_default();
  if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE)
  {
    return false;
  }
  wifi_mode_t mode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&mode) == ESP_ERR_WIFI_NOT_INIT)
  {
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK)
    {
      return false;
    }
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK)
    {
      return false;
    }
  }
  else
  {
    // If STA network had already started esp_wifi, stop it before switching to raw link.
    (void)esp_wifi_disconnect();
    (void)esp_wifi_stop();
  }
  (void)esp_wifi_set_country_code("CN", false);
  (void)esp_read_mac(own_mac_, ESP_MAC_WIFI_STA);
#ifdef ESP_PLATFORM
  if (tx_worker_ == nullptr)
  {
    (void)xTaskCreatePinnedToCore(&EspRawTransceiver::TxWorkerEntry, "radio_tx", 4096,
                                  this, 22, &tx_worker_, 0);
  }
#endif
  wifi_inited_ = true;
  return true;
}

#ifdef ESP_PLATFORM
void EspRawTransceiver::TxWorkerEntry(void* arg)
{
  static_cast<EspRawTransceiver*>(arg)->TxWorkerLoop();
}

void EspRawTransceiver::TxWorkerLoop()
{
  for (;;)
  {
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    const int len = tx_pending_len_;
    esp_err_t err = ESP_FAIL;
    for (int retry = 0; retry < 5; ++retry)
    {
      err = esp_wifi_80211_tx(WIFI_IF_STA, tx_frame_, len, true);
      if (err != ESP_ERR_NO_MEM && err != ESP_ERR_WIFI_WOULD_BLOCK)
      {
        break;
      }
      esp_rom_delay_us(100);
    }
    if (err != ESP_OK)
    {
      sending_.store(false, std::memory_order_release);
      if (!tx_err_accounted_.exchange(true, std::memory_order_acq_rel))
      {
        tx_errors_.fetch_add(1U, std::memory_order_relaxed);
      }
      if (wake_fn_ != nullptr)
      {
        wake_fn_(wake_ctx_);
      }
    }
    tx_worker_busy_.store(false, std::memory_order_release);
  }
}

void EspRawTransceiver::WaitTxWorkerIdle()
{
  const int64_t deadline = esp_timer_get_time() + 20000LL;
  while (tx_worker_busy_.load(std::memory_order_acquire) &&
         esp_timer_get_time() < deadline)
  {
    esp_rom_delay_us(50);
  }
}
#endif

bool EspRawTransceiver::StopWifi()
{
#ifdef ESP_PLATFORM
  WaitTxWorkerIdle();
#endif
  if (!wifi_started_)
  {
    return true;
  }
  (void)esp_wifi_set_promiscuous(false);
  const esp_err_t stop_err = esp_wifi_stop();
  if (stop_err != ESP_OK && stop_err != ESP_ERR_WIFI_NOT_INIT &&
      stop_err != ESP_ERR_WIFI_NOT_STARTED)
  {
    return false;
  }
  wifi_started_ = false;
  return true;
}

bool EspRawTransceiver::ConfigureAndStartWifi(wifi_phy_rate_t phy_rate, uint8_t wifi_ch)
{
  if (!EnsureWifiInitialized())
  {
    return false;
  }
  if (!StopWifi())
  {
    return false;
  }
  if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
      esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                                             WIFI_PROTOCOL_11N) != ESP_OK ||
      esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20) != ESP_OK)
  {
    return false;
  }
  // Configure raw 802.11 TX PHY rate BEFORE esp_wifi_start() per IDF v5.5.2 contract.
  if (esp_wifi_config_80211_tx_rate(WIFI_IF_STA, phy_rate) != ESP_OK)
  {
    return false;
  }
  if (esp_wifi_register_80211_tx_cb(&EspRawTransceiver::TxDoneCb) != ESP_OK)
  {
    return false;
  }
  if (esp_wifi_start() != ESP_OK)
  {
    return false;
  }
  wifi_started_ = true;
  (void)esp_wifi_set_ps(WIFI_PS_NONE);
  (void)esp_wifi_set_max_tx_power(80);

  wifi_promiscuous_filter_t flt{};
  flt.filter_mask = WIFI_PROMIS_FILTER_MASK_DATA | WIFI_PROMIS_FILTER_MASK_MGMT;
  if (esp_wifi_set_channel(wifi_ch, WIFI_SECOND_CHAN_NONE) != ESP_OK ||
      esp_wifi_set_promiscuous_filter(&flt) != ESP_OK ||
      esp_wifi_set_promiscuous_rx_cb(&EspRawTransceiver::PromiscRxCb) != ESP_OK ||
      esp_wifi_set_promiscuous(true) != ESP_OK)
  {
    (void)StopWifi();
    return false;
  }
  portENTER_CRITICAL(&rx_mux_);
  cur_rate_ = phy_rate;
  cur_wifi_ch_ = wifi_ch;
  portEXIT_CRITICAL(&rx_mux_);
  return true;
}

void EspRawTransceiver::ResetRxStateLocked(bool enable)
{
  portENTER_CRITICAL(&rx_mux_);
  rx_enabled_.store(false, std::memory_order_relaxed);
  ++rx_epoch_;
  ring_head_.store(0U, std::memory_order_relaxed);
  ring_tail_.store(0U, std::memory_order_relaxed);
  have_last_seq_ = false;
  last_seq_ctrl_ = 0U;
  last_air_rssi_.store(-100, std::memory_order_relaxed);
  last_air_us_.store(-kRssiWindowUs - 1LL, std::memory_order_relaxed);
  last_peer_rssi_.store(-128, std::memory_order_relaxed);
  if (enable)
  {
    rx_enabled_.store(true, std::memory_order_relaxed);
  }
  portEXIT_CRITICAL(&rx_mux_);
}

bool EspRawTransceiver::TeardownWifiTask()
{
  if (!StopWifi())
  {
    return false;
  }
  if (wifi_inited_)
  {
    // esp_wifi_deinit() stops and destroys the Wi-Fi task synchronously before returning,
    // guaranteeing no stale TxDoneCb/PromiscRxCb from prior submissions can fire later.
    const esp_err_t deinit_err = esp_wifi_deinit();
    if (deinit_err != ESP_OK && deinit_err != ESP_ERR_WIFI_NOT_INIT)
    {
      return false;
    }
    wifi_inited_ = false;
  }
  portENTER_CRITICAL(&rx_mux_);
  cur_wifi_ch_ = 0U;
  portEXIT_CRITICAL(&rx_mux_);
  return true;
}

LibXR::ErrorCode EspRawTransceiver::Start(const Radio::LinkParams& params)
{
  ResetRxStateLocked(false);

  // Wait briefly for any in-flight TX to finish naturally; if it does not clear within
  // kSendGuardUs, latch recovery config and destroy/reinit Wi-Fi only if teardown passes.
  while (sending_.load(std::memory_order_acquire))
  {
    if (esp_timer_get_time() - send_start_us_.load(std::memory_order_relaxed) >
        kSendGuardUs)
    {
      if (!tx_recovery_pending_)
      {
        tx_recovery_pending_ = true;
        recovery_rate_ = cur_rate_;
        recovery_ch_ = (cur_wifi_ch_ != 0U)
                           ? cur_wifi_ch_
                           : MapFrequencyToWifiChannel(active_params_.frequency_hz);
        tx_guard_stucks_.fetch_add(1U, std::memory_order_relaxed);
        if (!tx_err_accounted_.exchange(true, std::memory_order_acq_rel))
        {
          tx_errors_.fetch_add(1U, std::memory_order_relaxed);
        }
      }
      if (!TeardownWifiTask())
      {
        recover_next_us_ = esp_timer_get_time() + kRecoveryBackoffUs;
        restarts_.fetch_add(1U, std::memory_order_relaxed);
        return LibXR::ErrorCode::FAILED;
      }
      sending_.store(false, std::memory_order_release);
      break;
    }
  }

  const Radio::Identity def_id = Radio::DefaultIdentity();
  const bool is_default =
      (params.crc_seed == def_id.crc_seed &&
       std::memcmp(params.address, def_id.address, sizeof(def_id.address)) == 0);

  portENTER_CRITICAL(&rx_mux_);
  active_params_ = params;
  active_bssid_[0] = 0x02U;
  active_bssid_[1] = 0x58U;
  std::memcpy(&active_bssid_[2], params.address, 4U);
  use_unicast_ = !is_default && has_peer_mac_;
  portEXIT_CRITICAL(&rx_mux_);

  const wifi_phy_rate_t target_rate = RateToPhy(params.rate);
  const uint8_t target_ch = MapFrequencyToWifiChannel(params.frequency_hz);

  if (tx_recovery_pending_)
  {
    recovery_rate_ = target_rate;
    recovery_ch_ = target_ch;
    if (!TeardownWifiTask())
    {
      recover_next_us_ = esp_timer_get_time() + kRecoveryBackoffUs;
      restarts_.fetch_add(1U, std::memory_order_relaxed);
      return LibXR::ErrorCode::FAILED;
    }
  }

  if (!wifi_started_ || tx_recovery_pending_ || target_rate != cur_rate_)
  {
    if (!ConfigureAndStartWifi(target_rate, target_ch))
    {
      tx_recovery_pending_ = true;
      recovery_rate_ = target_rate;
      recovery_ch_ = target_ch;
      recover_next_us_ = esp_timer_get_time() + kRecoveryBackoffUs;
      restarts_.fetch_add(1U, std::memory_order_relaxed);
      return LibXR::ErrorCode::FAILED;
    }
    restarts_.fetch_add(1U, std::memory_order_relaxed);
  }
  else if (target_ch != cur_wifi_ch_)
  {
    if (esp_wifi_set_channel(target_ch, WIFI_SECOND_CHAN_NONE) != ESP_OK)
    {
      (void)StopWifi();
      tx_recovery_pending_ = true;
      recovery_rate_ = target_rate;
      recovery_ch_ = target_ch;
      recover_next_us_ = esp_timer_get_time() + kRecoveryBackoffUs;
      restarts_.fetch_add(1U, std::memory_order_relaxed);
      return LibXR::ErrorCode::FAILED;
    }
    portENTER_CRITICAL(&rx_mux_);
    cur_wifi_ch_ = target_ch;
    portEXIT_CRITICAL(&rx_mux_);
  }

  ResetRxStateLocked(true);
  tx_recovery_pending_ = false;
  return LibXR::ErrorCode::OK;
}

LibXR::ErrorCode EspRawTransceiver::Send(const uint8_t* data, uint16_t size)
{
  if (data == nullptr || size == 0U || size > kMaxPayload)
  {
    return LibXR::ErrorCode::ARG_ERR;
  }
  if (Sending())
  {
    Poll();
  }
  if (tx_recovery_pending_ || !wifi_started_ ||
      !rx_enabled_.load(std::memory_order_relaxed))
  {
    return LibXR::ErrorCode::FAILED;
  }
  if (sending_.load(std::memory_order_acquire)
#ifdef ESP_PLATFORM
      || tx_worker_busy_.load(std::memory_order_acquire)
#endif
  )
  {
    return LibXR::ErrorCode::BUSY;
  }

  static constexpr uint16_t kFcData = 0x0008U;
  std::memcpy(&tx_frame_[0], &kFcData, 2U);
  if (use_unicast_)
  {
    std::memcpy(&tx_frame_[4], peer_mac_, 6U);
  }
  else
  {
    std::memset(&tx_frame_[4], 0xFF, 6U);
  }
  std::memcpy(&tx_frame_[10], own_mac_, 6U);
  std::memcpy(&tx_frame_[16], active_bssid_, 6U);
  std::memset(&tx_frame_[22], 0, 2U);

  uint8_t* body = tx_frame_ + kMacHdrLen;
  std::memcpy(&body[0], &kWireMagic, 2U);
  std::memcpy(&body[2], &active_params_.crc_seed, 2U);
  body[4] = static_cast<uint8_t>(size & 0xFFU);
  body[5] = static_cast<uint8_t>(size >> 8);
  std::memcpy(&body[kWireHdrLen], data, size);

  const size_t body_len = kWireHdrLen + static_cast<size_t>(size);
  const uint16_t crc = Crc16Ccitt(active_params_.crc_seed, body, body_len);
  std::memcpy(&body[body_len], &crc, 2U);

  tx_err_accounted_.store(false, std::memory_order_release);
  send_start_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
  sending_.store(true, std::memory_order_release);

#ifdef ESP_PLATFORM
  if (tx_worker_ != nullptr)
  {
    tx_pending_len_ = static_cast<int>(kMacHdrLen + body_len + kWireCrcLen);
    tx_worker_busy_.store(true, std::memory_order_release);
    xTaskNotifyGive(tx_worker_);
    return LibXR::ErrorCode::OK;
  }
#endif
  const esp_err_t err =
      esp_wifi_80211_tx(WIFI_IF_STA, tx_frame_,
                        static_cast<int>(kMacHdrLen + body_len + kWireCrcLen), true);
  if (err == ESP_ERR_NO_MEM || err == ESP_ERR_WIFI_WOULD_BLOCK)
  {
    sending_.store(false, std::memory_order_release);
    return LibXR::ErrorCode::BUSY;
  }
  if (err != ESP_OK)
  {
    sending_.store(false, std::memory_order_release);
    if (!tx_err_accounted_.exchange(true, std::memory_order_acq_rel))
    {
      tx_errors_.fetch_add(1U, std::memory_order_relaxed);
    }
    return LibXR::ErrorCode::FAILED;
  }
  return LibXR::ErrorCode::OK;
}

IRAM_ATTR bool EspRawTransceiver::Sending() const
{
  return sending_.load(std::memory_order_acquire) ||
#ifdef ESP_PLATFORM
         tx_worker_busy_.load(std::memory_order_acquire) ||
#endif
         tx_recovery_pending_;
}

void EspRawTransceiver::RecoverStuckTx()
{
  restarts_.fetch_add(1U, std::memory_order_relaxed);
  if (!tx_recovery_pending_)
  {
    tx_recovery_pending_ = true;
    recovery_rate_ = cur_rate_;
    recovery_ch_ = (cur_wifi_ch_ != 0U)
                       ? cur_wifi_ch_
                       : MapFrequencyToWifiChannel(active_params_.frequency_hz);
  }
  ResetRxStateLocked(false);

  if (!TeardownWifiTask())
  {
    // Recovery state stays latched in tx_recovery_pending_ independently of sending_,
    // so a late TxDoneCb cannot re-open TX or stop recovery retries.
    recover_next_us_ = esp_timer_get_time() + kRecoveryBackoffUs;
    return;
  }
  sending_.store(false, std::memory_order_release);

  if (recovery_ch_ == 0U || !ConfigureAndStartWifi(recovery_rate_, recovery_ch_))
  {
    recover_next_us_ = esp_timer_get_time() + kRecoveryBackoffUs;
    return;
  }
  ResetRxStateLocked(true);
  tx_recovery_pending_ = false;
}

IRAM_ATTR void EspRawTransceiver::Poll()
{
  if (!tx_recovery_pending_ && !sending_.load(std::memory_order_acquire))
  {
    return;
  }
  const int64_t now = esp_timer_get_time();
  if (tx_recovery_pending_)
  {
    if (now >= recover_next_us_)
    {
      RecoverStuckTx();
    }
    return;
  }
  if (sending_.load(std::memory_order_acquire) &&
      now - send_start_us_.load(std::memory_order_relaxed) > kSendGuardUs)
  {
    tx_guard_stucks_.fetch_add(1U, std::memory_order_relaxed);
    if (!tx_err_accounted_.exchange(true, std::memory_order_acq_rel))
    {
      tx_errors_.fetch_add(1U, std::memory_order_relaxed);
    }
    RecoverStuckTx();
  }
}

IRAM_ATTR int EspRawTransceiver::Receive(uint8_t* out)
{
  const uint8_t tail = ring_tail_.load(std::memory_order_relaxed);
  if (tail == ring_head_.load(std::memory_order_acquire))
  {
    return 0;
  }
  const uint16_t len = ring_[tail].len;
  if (out != nullptr)
  {
    std::memcpy(out, ring_[tail].data, len);
  }
  ring_tail_.store(static_cast<uint8_t>((tail + 1U) % kRingSize),
                   std::memory_order_release);
  return static_cast<int>(len);
}

LibXR::ErrorCode EspRawTransceiver::Tune(uint32_t frequency_hz)
{
  if (!wifi_started_ || tx_recovery_pending_)
  {
    return LibXR::ErrorCode::STATE_ERR;
  }
  ResetRxStateLocked(false);
#ifdef ESP_PLATFORM
  WaitTxWorkerIdle();
#endif

  const uint8_t target_ch = MapFrequencyToWifiChannel(frequency_hz);
  if (target_ch != cur_wifi_ch_)
  {
    const esp_err_t err = esp_wifi_set_channel(target_ch, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK)
    {
      if (wifi_started_)
      {
        ResetRxStateLocked(true);
      }
      return LibXR::ErrorCode::FAILED;
    }
    portENTER_CRITICAL(&rx_mux_);
    cur_wifi_ch_ = target_ch;
    portEXIT_CRITICAL(&rx_mux_);
  }
  ResetRxStateLocked(true);
  return LibXR::ErrorCode::OK;
}

int16_t EspRawTransceiver::RssiInstant()
{
  if (esp_timer_get_time() - last_air_us_.load(std::memory_order_relaxed) <=
      kRssiWindowUs)
  {
    int32_t rssi = last_air_rssi_.load(std::memory_order_relaxed) * 2;
    if (rssi > 40)
    {
      rssi = 40;
    }
    if (rssi < -240)
    {
      rssi = -240;
    }
    return static_cast<int16_t>(rssi);
  }
  return -200;  // -100 dBm quiet baseline in 0.5 dBm units
}

}  // namespace XrDap

#endif  // !defined(ESP_PLATFORM) || CONFIG_XRDAP_MODE_RADIO
