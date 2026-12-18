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

#if CONFIG_XRDAP_BOARD_XRLINK_S3
constexpr const char* kPeersKey = "peers";
constexpr uint32_t kPeersMagic = 0x50454552U;  // "PEER"

struct PersistedPeers
{
  uint32_t magic;
  uint8_t version;
  uint8_t reserved[3];
  Radio::PeerTableData peers;
  uint32_t crc32;
};

uint32_t CalcPeersCrc(const PersistedPeers& rec)
{
  return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&rec),
                          offsetof(PersistedPeers, crc32));
}
#endif
}  // namespace

Radio::Settings RadioStore::Load()
{
  Radio::Settings def{};
  def.role = Radio::RoleSetting::AUTO;
  def.rate = Radio::Rate::kHigh;
  def.paired = 0U;
  def.channel_lock = 0U;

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

#if CONFIG_XRDAP_BOARD_XRLINK_S3
Radio::PeerTableData RadioStore::LoadPeers(const Radio::Settings& legacy)
{
  nvs_handle_t nvs;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &nvs) != ESP_OK)
  {
    return Radio::MigrateLegacyPeer(legacy);
  }
  PersistedPeers rec{};
  size_t size = sizeof(rec);
  const esp_err_t err = nvs_get_blob(nvs, kPeersKey, &rec, &size);
  nvs_close(nvs);
  if (err != ESP_OK || size != sizeof(rec) || rec.magic != kPeersMagic ||
      rec.version != 1U || rec.crc32 != CalcPeersCrc(rec))
  {
    return Radio::MigrateLegacyPeer(legacy);
  }
  if (rec.peers.active_slot >= Radio::kMaxPeerSlots)
  {
    rec.peers.active_slot = 0U;
  }
  return rec.peers;
}

bool RadioStore::SavePeers(const Radio::PeerTableData& table)
{
  PersistedPeers rec{};
  rec.magic = kPeersMagic;
  rec.version = 1U;
  rec.peers = table;
  if (rec.peers.active_slot >= Radio::kMaxPeerSlots)
  {
    rec.peers.active_slot = 0U;
  }
  rec.crc32 = CalcPeersCrc(rec);

  nvs_handle_t nvs;
  esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
  if (err == ESP_OK)
  {
    err = nvs_set_blob(nvs, kPeersKey, &rec, sizeof(rec));
    if (err == ESP_OK)
    {
      err = nvs_commit(nvs);
    }
    nvs_close(nvs);
  }
  return err == ESP_OK;
}
#endif

}  // namespace XrDap

#endif  // CONFIG_XRDAP_MODE_RADIO
