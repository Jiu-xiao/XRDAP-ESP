// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "uart_router.hpp"
#include "uart_tcp_session.hpp"

namespace
{
uint32_t SteadyNowMs(void*)
{
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

struct LoopbackPort final : public XrDap::UartBytePort
{
  std::vector<uint8_t> buf;

  size_t Read(uint8_t* dst, size_t cap) override
  {
    const size_t n = buf.size() < cap ? buf.size() : cap;
    if (n != 0U)
    {
      std::memcpy(dst, buf.data(), n);
      buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(n));
    }
    return n;
  }

  size_t Write(const uint8_t* src, size_t len) override
  {
    buf.insert(buf.end(), src, src + len);
    return len;
  }

  bool ApplyConfig(const XrDap::Control::UartConfig&) override { return true; }
};

}  // namespace

int main()
{
  using namespace XrDap;

  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
  {
    return 1;
  }

  UartRouterCore<2048U> router;
  LoopbackPort cdc;
  LoopbackPort target_uart;
  std::atomic<bool> stop_pump{false};

  router.SetTcpConnected(true);

  std::thread pump_thread(
      [&]()
      {
        while (!stop_pump.load(std::memory_order_acquire))
        {
          (void)router.Pump(cdc, target_uart);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      });

  std::thread server_thread(
      [&]()
      {
        Net::UartTcpSession<UartRouterCore<2048U>>::Serve(fds[0], router, &SteadyNowMs,
                                                          nullptr, 500U);
        close(fds[0]);
      });

  // Send 4096 bytes (exceeds 2 KiB ring) and verify exact echo back through UART1
  // loopback
  std::vector<uint8_t> payload(4096U);
  for (size_t i = 0U; i < payload.size(); ++i)
  {
    payload[i] = static_cast<uint8_t>((i * 37U + 11U) & 0xFFU);
  }

  std::vector<uint8_t> received;
  received.reserve(payload.size());
  std::thread reader_thread(
      [&]()
      {
        uint8_t tmp[256];
        while (received.size() < payload.size())
        {
          const ssize_t r = recv(fds[1], tmp, sizeof(tmp), 0);
          if (r <= 0)
          {
            break;
          }
          received.insert(received.end(), tmp, tmp + r);
        }
      });

  size_t sent = 0U;
  while (sent < payload.size())
  {
    const ssize_t w = send(fds[1], payload.data() + sent, payload.size() - sent, 0);
    if (w <= 0)
    {
      break;
    }
    sent += static_cast<size_t>(w);
  }

  reader_thread.join();
  close(fds[1]);
  server_thread.join();
  router.SetTcpConnected(false);
  stop_pump.store(true, std::memory_order_release);
  pump_thread.join();

  if (sent != payload.size() || received != payload)
  {
    std::printf("echo mismatch: sent=%zu recv=%zu\n", sent, received.size());
    return 2;
  }
  if (!cdc.buf.empty())
  {
    std::puts("CDC leaked data during exclusive TCP session");
    return 3;
  }
  std::puts("uart_tcp full-duplex 4 KiB loopback and clean peer close PASS");
  return 0;
}
