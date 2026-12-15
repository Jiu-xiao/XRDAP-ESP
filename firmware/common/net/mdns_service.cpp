// SPDX-License-Identifier: Apache-2.0
#include "mdns_service.hpp"

#include <cstdio>

#include "mdns.h"
#include "probe_info.hpp"

namespace XrDap
{

bool MdnsStart(const char* chip, uint16_t port, uint16_t uart_port)
{
  if (mdns_init() != ESP_OK)
  {
    return false;
  }
  (void)mdns_hostname_set(ProbeHostname());
  (void)mdns_instance_name_set(ProbeSerial());
  char uart_port_str[8] = {};
  mdns_txt_item_t txt[4] = {
      {"serial", ProbeSerial()},
      {"chip", chip},
      {"fw", kFirmwareVersion},
      {"uart_port", uart_port_str},
  };
  size_t txt_count = 3U;
  if (uart_port != 0U)
  {
    (void)std::snprintf(uart_port_str, sizeof(uart_port_str), "%u",
                        static_cast<unsigned>(uart_port));
    txt_count = 4U;
  }
  return mdns_service_add(ProbeSerial(), "_xrdap", "_tcp", port, txt, txt_count) ==
         ESP_OK;
}

}  // namespace XrDap
