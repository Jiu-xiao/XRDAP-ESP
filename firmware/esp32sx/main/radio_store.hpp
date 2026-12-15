// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "xrdap/radio/settings.hpp"

namespace XrDap
{

/// NVS-backed RadioLink settings store for ESP32-S3.
class RadioStore final : public Radio::Store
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

 private:
  OnSaveFn on_save_ = nullptr;
  void* on_save_ctx_ = nullptr;
};

}  // namespace XrDap
