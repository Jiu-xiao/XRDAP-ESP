// SPDX-License-Identifier: Apache-2.0
#include "control_handler.hpp"

namespace XrDap
{

uint16_t DispatchControl(void* ctx, const uint8_t* req, uint16_t len, uint8_t* resp,
                         uint16_t cap)
{
  const auto* hooks = static_cast<const ControlHooks*>(ctx);
  if (req == nullptr || len == 0U)
  {
    return Control::StatusOnly(0U, Control::kStatusBadRequest, resp, cap);
  }
  if (hooks == nullptr)
  {
    return Control::StatusOnly(req[0], Control::kStatusUnsupported, resp, cap);
  }

  if (hooks->primary != nullptr)
  {
    uint16_t out = 0U;
    if (hooks->primary(hooks->primary_ctx, req, len, resp, cap, out))
    {
      return out;
    }
  }

  const uint8_t op = req[0];
  if (op == Control::kOpDiag)
  {
    if (hooks->fill_diag == nullptr)
    {
      return Control::StatusOnly(op, Control::kStatusUnsupported, resp, cap);
    }
    if (len != 1U)
    {
      return Control::StatusOnly(op, Control::kStatusBadRequest, resp, cap);
    }
    Control::DiagInfo info{};
    hooks->fill_diag(hooks->diag_ctx, info);
    return Control::EncodeDiagResponse(info, resp, cap);
  }

  if (op == Control::kOpUartConfig)
  {
    if (hooks->get_uart_config == nullptr || hooks->set_uart_config == nullptr)
    {
      return Control::StatusOnly(op, Control::kStatusUnsupported, resp, cap);
    }
    bool is_set = false;
    Control::UartConfig req_cfg{};
    if (!Control::ParseUartConfigRequest(req, len, is_set, req_cfg))
    {
      return Control::StatusOnly(op, Control::kStatusBadRequest, resp, cap);
    }
    Control::UartConfig out_cfg{};
    uint8_t flags = 0U;
    if (is_set)
    {
      if (!hooks->set_uart_config(hooks->uart_ctx, req_cfg, out_cfg, flags))
      {
        return Control::StatusOnly(op, Control::kStatusBadRequest, resp, cap);
      }
    }
    else
    {
      if (!hooks->get_uart_config(hooks->uart_ctx, out_cfg, flags))
      {
        return Control::StatusOnly(op, Control::kStatusUnsupported, resp, cap);
      }
    }
    return Control::EncodeUartConfigResponse(Control::kStatusOk, out_cfg, flags, resp,
                                             cap);
  }

  if (hooks->fallback != nullptr)
  {
    return hooks->fallback(hooks->fallback_ctx, req, len, resp, cap);
  }

  return Control::StatusOnly(op, Control::kStatusUnsupported, resp, cap);
}

}  // namespace XrDap
