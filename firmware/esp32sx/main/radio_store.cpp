// SPDX-License-Identifier: Apache-2.0
#include "radio_store.hpp"

#include "sdkconfig.h"

#if CONFIG_XRDAP_MODE_RADIO

#include <cstring>

#include "esp_rom_crc.h"
#include "nvs.h"

namespace XrDap
{
namespace
{
constexpr const char* kNvsNamespace = "xrdap_rad";

Radio::Settings DefaultSettings()
{
  Radio::Settings def{};
  def.role = Radio::RoleSetting::AUTO;
  def.rate = Radio::Rate::kHigh;
  def.paired = 0U;
  def.channel_lock = 0U;
  return def;
}

#if CONFIG_XRDAP_BOARD_XRLINK_S3
// XRLINK-S3 统一单 key 复合记录（单次 nvs_set_blob + crc32，无跨 key 半写风险）。
constexpr const char* kStateKey = "state";
constexpr uint32_t kStateMagic = 0x58525354U;  // "XRST"

struct PersistedRadioState
{
  uint32_t magic;
  uint8_t version;
  uint8_t reserved[3];
  Radio::Settings settings;
  Radio::PeerTableData peers;
  uint32_t crc32;
};

uint32_t CalcStateCrc(const PersistedRadioState& rec)
{
  return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&rec),
                          offsetof(PersistedRadioState, crc32));
}
#else
constexpr const char* kNvsKey = "cfg";
constexpr uint32_t kMagic = 0x52444150U;  // "RDAP"

struct PersistedRadio
{
  uint32_t magic;
  uint8_t version;
  uint8_t reserved[3];
  Radio::Settings settings;
  uint32_t crc32;
};

uint32_t CalcCrc(const PersistedRadio& rec)
{
  return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&rec),
                          offsetof(PersistedRadio, crc32));
}
#endif
}  // namespace

#if CONFIG_XRDAP_BOARD_XRLINK_S3
void RadioStore::LoadState(Radio::Settings& settings, Radio::PeerTableData& peers)
{
  settings = DefaultSettings();
  peers = Radio::PeerTableData{};

  nvs_handle_t nvs;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &nvs) != ESP_OK)
  {
    last_settings_ = settings;
    last_peers_ = peers;
    return;
  }
  PersistedRadioState rec{};
  size_t size = sizeof(rec);
  const esp_err_t err = nvs_get_blob(nvs, kStateKey, &rec, &size);
  nvs_close(nvs);
  if (err == ESP_OK && size == sizeof(rec) && rec.magic == kStateMagic &&
      rec.version == 1U && rec.crc32 == CalcStateCrc(rec))
  {
    settings = rec.settings;
    peers = rec.peers;
    if (peers.active_slot >= Radio::kMaxPeerSlots)
    {
      peers.active_slot = 0U;
    }
  }
  last_settings_ = settings;
  last_peers_ = peers;
}

Radio::Settings RadioStore::Load()
{
  Radio::Settings s{};
  Radio::PeerTableData p{};
  LoadState(s, p);
  return s;
}

bool RadioStore::WriteCombinedState(const Radio::PeerTableData& table,
                                    const Radio::Settings& settings)
{
  PersistedRadioState rec{};
  rec.magic = kStateMagic;
  rec.version = 1U;
  rec.settings = settings;
  rec.peers = table;
  if (rec.peers.active_slot >= Radio::kMaxPeerSlots)
  {
    rec.peers.active_slot = 0U;
  }
  rec.crc32 = CalcStateCrc(rec);

  nvs_handle_t nvs;
  esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
  if (err == ESP_OK)
  {
    err = nvs_set_blob(nvs, kStateKey, &rec, sizeof(rec));
    if (err == ESP_OK)
    {
      err = nvs_commit(nvs);
    }
    nvs_close(nvs);
  }
  if (err != ESP_OK)
  {
    return false;
  }
  last_peers_ = rec.peers;
  last_settings_ = rec.settings;
  return true;
}

bool RadioStore::Save(const Radio::Settings& settings)
{
  if (!WriteCombinedState(last_peers_, settings))
  {
    return false;
  }
  if (on_save_ != nullptr)
  {
    on_save_(on_save_ctx_, settings);
  }
  return true;
}

bool RadioStore::SavePeers(const Radio::PeerTableData& table)
{
  return WriteCombinedState(table, last_settings_);
}

bool RadioStore::SavePeersAndSettings(const Radio::PeerTableData& table,
                                      const Radio::Settings& settings,
                                      Radio::Store& settings_store)
{
  (void)settings_store;
  if (!WriteCombinedState(table, settings))
  {
    return false;
  }
  if (on_save_ != nullptr)
  {
    on_save_(on_save_ctx_, settings);
  }
  return true;
}
#else
Radio::Settings RadioStore::Load()
{
  const Radio::Settings def = DefaultSettings();

  nvs_handle_t nvs;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &nvs) != ESP_OK)
  {
    return def;
  }
  PersistedRadio rec{};
  size_t size = sizeof(rec);
  const esp_err_t err = nvs_get_blob(nvs, kNvsKey, &rec, &size);
  nvs_close(nvs);
  if (err != ESP_OK || size != sizeof(rec) || rec.magic != kMagic || rec.version != 1U ||
      rec.crc32 != CalcCrc(rec))
  {
    return def;
  }
  return rec.settings;
}

bool RadioStore::Save(const Radio::Settings& settings)
{
  PersistedRadio rec{};
  rec.magic = kMagic;
  rec.version = 1U;
  rec.settings = settings;
  rec.crc32 = CalcCrc(rec);

  nvs_handle_t nvs;
  esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
  if (err == ESP_OK)
  {
    err = nvs_set_blob(nvs, kNvsKey, &rec, sizeof(rec));
    if (err == ESP_OK)
    {
      err = nvs_commit(nvs);
    }
    nvs_close(nvs);
  }
  if (err != ESP_OK)
  {
    return false;
  }
  if (on_save_ != nullptr)
  {
    on_save_(on_save_ctx_, settings);
  }
  return true;
}
#endif

}  // namespace XrDap

#endif  // CONFIG_XRDAP_MODE_RADIO
