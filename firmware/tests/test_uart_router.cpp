// SPDX-License-Identifier: Apache-2.0
#include <cstdint>
#include <cstring>
#include <vector>

#include "control_handler.hpp"
#include "spsc_ring.hpp"
#include "test.hpp"
#include "uart_config_conv.hpp"
#include "uart_router.hpp"

#define CHECK_EQ(a, b) CHECK((a) == (b))

namespace
{
using namespace XrDap;

struct FakeBytePort final : public UartBytePort
{
  std::vector<uint8_t> rx_in;
  std::vector<uint8_t> tx_out;
  size_t write_limit = 4096U;
  size_t write_space = 4096U;
  bool ready = true;
  bool busy_config = false;
  uint32_t config_calls = 0U;
  Control::UartConfig last_cfg{};

  size_t Read(uint8_t* dst, size_t cap) override
  {
    const size_t n = rx_in.size() < cap ? rx_in.size() : cap;
    if (n != 0U)
    {
      std::memcpy(dst, rx_in.data(), n);
      rx_in.erase(rx_in.begin(), rx_in.begin() + static_cast<ptrdiff_t>(n));
    }
    return n;
  }

  size_t Write(const uint8_t* src, size_t len) override
  {
    const size_t n = len < write_limit ? len : write_limit;
    if (n != 0U)
    {
      tx_out.insert(tx_out.end(), src, src + n);
    }
    return n;
  }

  bool ApplyConfig(const Control::UartConfig& cfg) override
  {
    ++config_calls;
    if (busy_config)
    {
      return false;
    }
    last_cfg = cfg;
    return true;
  }

  bool ReadyForTx() const override { return ready; }
  size_t WriteSpace() const override { return write_space; }
};

TEST(spsc_ring_wrap_peek_consume_discard)
{
  SpscByteRing<8U> ring;
  CHECK(ring.Empty());
  CHECK_EQ(ring.Writable(), 8U);

  const uint8_t a[6] = {1, 2, 3, 4, 5, 6};
  CHECK_EQ(ring.Push(a, 6U), 6U);
  CHECK_EQ(ring.Readable(), 6U);
  CHECK_EQ(ring.Writable(), 2U);

  uint8_t out[8] = {};
  CHECK_EQ(ring.Peek(out, 4U), 4U);
  CHECK_EQ(out[0], 1U);
  CHECK_EQ(out[3], 4U);
  CHECK_EQ(ring.Readable(), 6U);
  CHECK_EQ(ring.Consume(4U), 4U);
  CHECK_EQ(ring.Readable(), 2U);

  // Push across wrap boundary
  const uint8_t b[6] = {10, 11, 12, 13, 14, 15};
  CHECK_EQ(ring.Push(b, 6U), 6U);
  CHECK_EQ(ring.Writable(), 0U);
  CHECK_EQ(ring.Push(b, 1U), 0U);

  CHECK_EQ(ring.Pop(out, 8U), 8U);
  CHECK_EQ(out[0], 5U);
  CHECK_EQ(out[1], 6U);
  CHECK_EQ(out[2], 10U);
  CHECK_EQ(out[7], 15U);
  CHECK(ring.Empty());

  CHECK_EQ(ring.Push(a, 5U), 5U);
  ring.DiscardAll();
  CHECK(ring.Empty());
  CHECK_EQ(ring.Writable(), 8U);
}

TEST(uart_config_conv_parity_and_stop_bits)
{
  Control::UartConfig in{};
  in.baud = 921600U;
  in.data_bits = 8U;
  in.parity = Control::kUartParityOdd;
  in.stop_bits = Control::kUartStopBits2;
  in.line_state = Control::kUartLineDtr;

  LibXR::UART::Configuration libxr{};
  CHECK(ToLibxrUartConfig(in, libxr));
  CHECK_EQ(libxr.baudrate, 921600U);
  CHECK_EQ(libxr.data_bits, 8U);
  CHECK(libxr.parity == LibXR::UART::Parity::ODD);
  CHECK_EQ(libxr.stop_bits, 2U);

  const Control::UartConfig back = FromLibxrUartConfig(libxr, Control::kUartLineRts);
  CHECK_EQ(back.baud, 921600U);
  CHECK_EQ(back.parity, Control::kUartParityOdd);
  CHECK_EQ(back.stop_bits, Control::kUartStopBits2);
  CHECK_EQ(back.line_state, Control::kUartLineRts);

  // Even parity must not swap with odd
  in.parity = Control::kUartParityEven;
  in.stop_bits = Control::kUartStopBits1;
  CHECK(ToLibxrUartConfig(in, libxr));
  CHECK(libxr.parity == LibXR::UART::Parity::EVEN);
  CHECK_EQ(libxr.stop_bits, 1U);
  CHECK_EQ(FromLibxrUartConfig(libxr).parity, Control::kUartParityEven);

  // Mark/Space parity and 1.5 stop bits are rejected
  in.parity = Control::kUartParityMark;
  CHECK(!ToLibxrUartConfig(in, libxr));
  in.parity = Control::kUartParityNone;
  in.stop_bits = Control::kUartStopBits1_5;
  CHECK(!ToLibxrUartConfig(in, libxr));
}

TEST(uart_router_local_passthrough_and_drops)
{
  UartRouterCore<256U> router;
  FakeBytePort cdc;
  FakeBytePort uart1;

  cdc.rx_in = {'h', 'i'};
  uart1.rx_in = {'o', 'k', '!'};
  CHECK_EQ(router.Pump(cdc, uart1), 5U);
  CHECK_EQ(uart1.tx_out.size(), 2U);
  CHECK_EQ(uart1.tx_out[0], 'h');
  CHECK_EQ(uart1.tx_out[1], 'i');
  CHECK_EQ(cdc.tx_out.size(), 3U);
  CHECK_EQ(cdc.tx_out[2], '!');

  // Unbound CDC drops target RX gently
  cdc.ready = false;
  uart1.rx_in = {1, 2, 3, 4};
  CHECK_EQ(router.Pump(cdc, uart1), 4U);
  CHECK_EQ(cdc.tx_out.size(), 3U);
  const UartRouterStats s = router.Stats();
  CHECK_EQ(s.tx_bytes, 2U);
  CHECK_EQ(s.rx_bytes, 3U);
  CHECK_EQ(s.rx_drop, 4U);

  // Backpressure / partial write on local path: zero drops while ReadyForTx() is true.
  cdc.ready = true;
  cdc.rx_in = {10, 11, 12, 13, 14, 15};
  uart1.write_space = 2U;
  uart1.write_limit = 1U;
  const size_t before_tx = uart1.tx_out.size();
  CHECK_EQ(router.Pump(cdc, uart1), 1U);  // reads 2 (10,11), writes 10, stages 11
  CHECK_EQ(router.Stats().tx_drop, 0U);
  uart1.write_limit = 0U;
  CHECK_EQ(router.Pump(cdc, uart1), 0U);  // stalled: stages 11 untouched, skips Read
  CHECK_EQ(cdc.rx_in.size(), 4U);
  uart1.write_space = 4096U;
  uart1.write_limit = 4096U;
  CHECK_EQ(router.Pump(cdc, uart1), 5U);  // flushes staged 11 then forwards 12..15
  CHECK_EQ(router.Pump(cdc, uart1), 0U);
  CHECK_EQ(uart1.tx_out.size(), before_tx + 6U);
  for (size_t i = 0; i < 6U; ++i)
  {
    CHECK_EQ(uart1.tx_out[before_tx + i], static_cast<uint8_t>(10U + i));
  }
  CHECK_EQ(router.Stats().tx_drop, 0U);
}

TEST(uart_router_radio_host_and_remote_and_sampling_gate)
{
  // Verify #38 sampling gate: local sampling while peer offline disables radio UART
  CHECK(!UartRouterCore<256U>::ShouldEnableRadioUart(true, false, true, true));
  // Remote already active keeps wireless UART enabled
  CHECK(UartRouterCore<256U>::ShouldEnableRadioUart(true, true, true, false));
  // Not sampling follows DTR || recent_tx
  CHECK(UartRouterCore<256U>::ShouldEnableRadioUart(false, false, true, false));
  CHECK(UartRouterCore<256U>::ShouldEnableRadioUart(false, false, false, true));
  CHECK(!UartRouterCore<256U>::ShouldEnableRadioUart(false, false, false, false));

  UartRouterCore<256U> router;
  uint32_t wakes = 0U;
  router.SetExtWakeCallback([](void* c) { ++(*static_cast<uint32_t*>(c)); }, &wakes);
  FakeBytePort cdc;
  FakeBytePort uart1;

  // Enter RADIO_HOST: CDC <-> Radio rings, local UART1 untouched
  router.SetRadioState(/*use_remote=*/true, /*remote_active=*/false);
  cdc.rx_in = {'A', 'B', 'C'};
  CHECK(router.Pump(cdc, uart1) >= 3U);
  CHECK(uart1.tx_out.empty());
  CHECK(wakes >= 1U);
  CHECK(router.RadioPort().HasTxData());

  uint8_t air_tx[16] = {};
  CHECK_EQ(router.RadioPort().ReadTx(air_tx, sizeof(air_tx)), 3U);
  CHECK_EQ(air_tx[0], 'A');
  CHECK_EQ(air_tx[2], 'C');

  const uint8_t air_rx[2] = {'X', 'Y'};
  CHECK_EQ(router.RadioPort().WriteRx(air_rx, 2U), 2U);
  CHECK_EQ(router.Pump(cdc, uart1), 2U);
  CHECK_EQ(cdc.tx_out.size(), 2U);
  CHECK_EQ(cdc.tx_out[0], 'X');
  CHECK_EQ(cdc.tx_out[1], 'Y');

  // Switch to RADIO_REMOTE: local UART1 <-> Radio rings, CDC untouched
  cdc.tx_out.clear();
  router.SetRadioState(/*use_remote=*/false, /*remote_active=*/true);
  uart1.rx_in = {'R', 'M'};
  CHECK_EQ(router.Pump(cdc, uart1), 2U);
  CHECK(cdc.tx_out.empty());
  CHECK_EQ(router.RadioPort().ReadTx(air_tx, sizeof(air_tx)), 2U);
  CHECK_EQ(air_tx[0], 'R');
  CHECK_EQ(air_tx[1], 'M');

  // Remote applies config received over radio non-blockingly on core 1, then core 0
  // applies
  Radio::UartLineConfig rcfg{};
  rcfg.baud = 460800U;
  rcfg.data_bits = 8U;
  rcfg.parity = Control::kUartParityEven;
  rcfg.stop_bits = Control::kUartStopBits1;
  uint32_t applied_baud = 0U;
  CHECK_EQ(router.RadioPort().ApplyConfig(rcfg, applied_baud), Control::kStatusOk);
  CHECK_EQ(applied_baud, 460800U);

  // Simulate UART1 temporarily BUSY, then succeeding on next pump
  uart1.busy_config = true;
  (void)router.Pump(cdc, uart1);
  CHECK_EQ(uart1.config_calls, 1U);
  CHECK_EQ(uart1.last_cfg.baud, 115200U);
  uart1.busy_config = false;
  (void)router.Pump(cdc, uart1);
  CHECK_EQ(uart1.config_calls, 2U);
  CHECK_EQ(uart1.last_cfg.baud, 460800U);
  CHECK_EQ(uart1.last_cfg.parity, Control::kUartParityEven);
}

TEST(uart_router_tcp_exclusive_arbitration_and_handback)
{
  UartRouterCore<256U> router;
  FakeBytePort cdc;
  FakeBytePort uart1;

  // TCP connects: exclusive UART1 ownership
  router.SetTcpConnected(true);
  CHECK(router.TcpConnected());

  const uint8_t tcp_in[4] = {'T', 'C', 'P', '!'};
  CHECK_EQ(router.PushFromExt(tcp_in, 4U), 4U);
  cdc.rx_in = {'D', 'R', 'O', 'P'};
  uart1.rx_in = {'U', '1'};

  CHECK(router.Pump(cdc, uart1) >= 6U);
  // UART1 received ONLY TCP bytes, NOT CDC bytes
  CHECK_EQ(uart1.tx_out.size(), 4U);
  CHECK_EQ(uart1.tx_out[0], 'T');
  CHECK_EQ(uart1.tx_out[3], '!');
  // CDC did NOT receive UART1 RX while TCP owns UART1
  CHECK(cdc.tx_out.empty());
  // TCP ring received UART1 RX
  uint8_t tcp_out[8] = {};
  CHECK_EQ(router.PopToExt(tcp_out, sizeof(tcp_out)), 2U);
  CHECK_EQ(tcp_out[0], 'U');
  CHECK_EQ(tcp_out[1], '1');
  // Discarded CDC bytes accounted in tx_drop
  CHECK_EQ(router.Stats().tx_drop, 4U);

  // TCP disconnects: UART1 hands back immediately to CDC
  router.SetTcpConnected(false);
  CHECK(!router.TcpConnected());
  uart1.tx_out.clear();
  cdc.rx_in = {'C', 'D'};
  uart1.rx_in = {'B', 'K'};
  CHECK_EQ(router.Pump(cdc, uart1), 4U);
  CHECK_EQ(uart1.tx_out.size(), 2U);
  CHECK_EQ(uart1.tx_out[0], 'C');
  CHECK_EQ(cdc.tx_out.size(), 2U);
  CHECK_EQ(cdc.tx_out[0], 'B');
  CHECK(router.IsTcpQuiesced());

  // 模拟断开期间旧 Pump 刚在 DiscardAll 后写入的残留与 tcp_epoch_ 快速切新会话：
  // IsTcpQuiesced() 在 Pump 完成本地切换后才为 true，之后消费者清空再接入无任何残留。
  router.SetTcpConnected(true);
  (void)router.Pump(cdc, uart1);
  router.SetTcpConnected(false);
  CHECK(!router.IsTcpQuiesced());
  // 假定断开后快速复用（或经过 quiesce 清理）
  CHECK_EQ(router.Pump(cdc, uart1), 0U);
  CHECK(router.IsTcpQuiesced());
  router.DiscardToExt();

  // 快速切会话（未等中间 kLocal Pump）时，旧会话 from_ext 残包必须被丢弃
  router.SetTcpConnected(true);
  (void)router.Pump(cdc, uart1);
  const uint8_t stale_tcp[3] = {'O', 'L', 'D'};
  CHECK_EQ(router.PushFromExt(stale_tcp, 3U), 3U);
  router.SetTcpConnected(false);
  router.SetTcpConnected(true);  // bumps tcp_epoch_ even before Pump runs
  uart1.tx_out.clear();
  CHECK_EQ(router.Pump(cdc, uart1), 0U);
  CHECK(uart1.tx_out.empty());  // stale bytes from prior TCP epoch discarded!
}

TEST(control_dispatcher_diag_and_uart_config)
{
  UartRouterCore<256U> router;
  FakeBytePort cdc;
  FakeBytePort uart1;

  struct Ctx
  {
    UartRouterCore<256U>* router;
    uint32_t fallback_calls = 0U;
  } ctx{&router, 0U};

  ControlHooks hooks{};
  hooks.fill_diag = [](void* c, Control::DiagInfo& info)
  {
    auto* cx = static_cast<Ctx*>(c);
    info.flags = Control::kDiagFlagWifiConnected | Control::kDiagFlagSampling;
    info.free_heap = 45000U;
    info.min_free_heap = 32000U;
    info.uptime_ms = 12345U;
    info.radio_tx = 77U;
    const UartRouterStats s = cx->router->Stats();
    info.uart_tx_bytes = s.tx_bytes;
    info.uart_rx_bytes = s.rx_bytes;
  };
  hooks.diag_ctx = &ctx;
  hooks.get_uart_config = [](void* c, Control::UartConfig& cfg, uint8_t& flags) -> bool
  {
    auto* cx = static_cast<Ctx*>(c);
    cfg = cx->router->CurrentConfig();
    flags = cx->router->TcpConnected() ? Control::kUartFlagRemote : 0U;
    return true;
  };
  hooks.set_uart_config = [](void* c, const Control::UartConfig& req,
                             Control::UartConfig& applied, uint8_t& flags) -> bool
  {
    auto* cx = static_cast<Ctx*>(c);
    if (!cx->router->SetConfigFromControl(req))
    {
      return false;
    }
    applied = req;
    flags = Control::kUartFlagActive;
    return true;
  };
  hooks.uart_ctx = &ctx;
  hooks.fallback = [](void* c, const uint8_t* req, uint16_t, uint8_t* resp,
                      uint16_t cap) -> uint16_t
  {
    ++static_cast<Ctx*>(c)->fallback_calls;
    return Control::StatusOnly(req[0], Control::kStatusOk, resp, cap);
  };
  hooks.fallback_ctx = &ctx;

  // 1. kOpDiag (0x40)
  uint8_t req_diag[1] = {Control::kOpDiag};
  uint8_t resp[96] = {};
  uint16_t out = DispatchControl(&hooks, req_diag, 1U, resp, sizeof(resp));
  CHECK_EQ(out, Control::kDiagResponseSize);
  Control::DiagInfo decoded{};
  uint8_t status = 0xFFU;
  CHECK(Control::DecodeDiagResponse(resp, out, decoded, status));
  CHECK_EQ(status, Control::kStatusOk);
  CHECK_EQ(decoded.free_heap, 45000U);
  CHECK_EQ(decoded.min_free_heap, 32000U);
  CHECK_EQ(decoded.uptime_ms, 12345U);
  CHECK_EQ(decoded.radio_tx, 77U);
  CHECK_EQ(decoded.flags, static_cast<uint8_t>(Control::kDiagFlagWifiConnected |
                                               Control::kDiagFlagSampling));

  // Extra trailing byte in kOpDiag -> bad request
  uint8_t bad_diag[2] = {Control::kOpDiag, 0x00U};
  out = DispatchControl(&hooks, bad_diag, 2U, resp, sizeof(resp));
  CHECK_EQ(out, 2U);
  CHECK_EQ(resp[1], Control::kStatusBadRequest);

  // 2. kOpUartConfig (0x41) SET then immediate GET
  Control::UartConfig set_cfg{};
  set_cfg.baud = 230400U;
  set_cfg.data_bits = 8U;
  set_cfg.parity = Control::kUartParityOdd;
  set_cfg.stop_bits = Control::kUartStopBits2;
  uint8_t req_set[16] = {};
  const uint16_t req_len =
      Control::EncodeUartConfigRequest(true, set_cfg, req_set, sizeof(req_set));
  CHECK_EQ(req_len, Control::kUartConfigSetRequestSize);

  out = DispatchControl(&hooks, req_set, req_len, resp, sizeof(resp));
  CHECK_EQ(out, Control::kUartConfigResponseSize);
  Control::UartConfig got{};
  uint8_t flags = 0U;
  CHECK(Control::DecodeUartConfigResponse(resp, out, status, got, flags));
  CHECK_EQ(status, Control::kStatusOk);
  CHECK_EQ(got.baud, 230400U);
  CHECK_EQ(got.parity, Control::kUartParityOdd);
  CHECK_EQ(got.stop_bits, Control::kUartStopBits2);

  // Immediate GET before Pump() still reflects the just-set config
  uint8_t req_get[1] = {Control::kOpUartConfig};
  out = DispatchControl(&hooks, req_get, 1U, resp, sizeof(resp));
  CHECK_EQ(out, Control::kUartConfigResponseSize);
  CHECK(Control::DecodeUartConfigResponse(resp, out, status, got, flags));
  CHECK_EQ(got.baud, 230400U);

  // Pump applies it to both local UART1 and CDC
  (void)router.Pump(cdc, uart1);
  CHECK_EQ(uart1.last_cfg.baud, 230400U);
  CHECK_EQ(cdc.last_cfg.baud, 230400U);

  // Unsupported 1.5 stop bits rejected
  Control::UartConfig bad_cfg = set_cfg;
  bad_cfg.stop_bits = Control::kUartStopBits1_5;
  const uint16_t bad_len =
      Control::EncodeUartConfigRequest(true, bad_cfg, req_set, sizeof(req_set));
  out = DispatchControl(&hooks, req_set, bad_len, resp, sizeof(resp));
  CHECK_EQ(out, 2U);
  CHECK_EQ(resp[1], Control::kStatusBadRequest);

  // Unknown op falls through to fallback (Wi-Fi)
  uint8_t wifi_req[1] = {0x00U};
  out = DispatchControl(&hooks, wifi_req, 1U, resp, sizeof(resp));
  CHECK_EQ(out, 2U);
  CHECK_EQ(ctx.fallback_calls, 1U);
}

}  // namespace
