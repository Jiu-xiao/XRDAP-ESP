// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "sdkconfig.h"
#include "xrdap/radio/settings.hpp"
#if CONFIG_XRDAP_BOARD_XRLINK_S3
#include "xrdap/radio/peer_table.hpp"
#endif

namespace XrDap
{

/// NVS-backed RadioLink settings store for ESP32-S3.
class RadioStore final : public Radio::Store
#if CONFIG_XRDAP_BOARD_XRLINK_S3
    ,
                         public Radio::PeerStore
#endif
{
 public:
  using OnSaveFn = void (*)(void* ctx, const Radio::Settings& settings);

  void SetOnSave(OnSaveFn fn, void* ctx)
  {
    on_save_ = fn;
    on_save_ctx_ = ctx;
  }

  /// Load stored radio settings, or return unpaired AUTO/kHigh defaults if absent.
  Radio::Settings Load();

  bool Save(const Radio::Settings& settings) override;

#if CONFIG_XRDAP_BOARD_XRLINK_S3
  /// Atomically load unified Settings + 8-slot peer table from single NVS blob `"state"`.
  void LoadState(Radio::Settings& settings, Radio::PeerTableData& peers);

  bool SavePeers(const Radio::PeerTableData& table) override;

  bool SavePeersAndSettings(const Radio::PeerTableData& table,
                            const Radio::Settings& settings,
                            Radio::Store& settings_store) override;

 private:
  bool WriteCombinedState(const Radio::PeerTableData& table,
                          const Radio::Settings& settings);

  Radio::Settings last_settings_{};
  Radio::PeerTableData last_peers_{};
#endif

 private:
  OnSaveFn on_save_ = nullptr;
  void* on_save_ctx_ = nullptr;
};

}  // namespace XrDap
