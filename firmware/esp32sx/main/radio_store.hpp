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
  /// Load 8-slot peer table for XRLINK-S3, migrating legacy single-peer Settings if
  /// needed.
  Radio::PeerTableData LoadPeers(const Radio::Settings& legacy);

  bool SavePeers(const Radio::PeerTableData& table) override;
#endif

 private:
  OnSaveFn on_save_ = nullptr;
  void* on_save_ctx_ = nullptr;
};

}  // namespace XrDap
