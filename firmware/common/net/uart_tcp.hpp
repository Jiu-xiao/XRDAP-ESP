// SPDX-License-Identifier: Apache-2.0
#pragma once

// Wi-Fi Raw TCP 串口透传服务（默认端口 3242）：单客户端接入，配置 TCP_NODELAY 和
// Keepalive（5 s / 2 s × 3），连入期间仲裁独占本地 UART1，断开后交还 USB CDC。
//
// Wi-Fi Raw TCP UART passthrough server (default port 3242): single client at a time,
// TCP_NODELAY + keepalive (5 s / 2 s x 3), takes exclusive ownership of local UART1 while
// connected and hands it back to USB CDC on disconnect.

#include <cstdint>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "probe_config.hpp"
#include "socket_io.hpp"
#include "uart_tcp_session.hpp"

namespace XrDap
{

template <typename RouterT>
class UartTcpServer
{
 public:
  UartTcpServer(RouterT& router, uint16_t port = Config::kUartTcpPort)
      : router_(router), port_(port)
  {
  }

  bool Start(int core)
  {
    return xTaskCreatePinnedToCore(&UartTcpServer::TaskEntry, "xrdap_uart_tcp",
                                   Config::kUartTcpStack, this, Config::kUartTcpPriority,
                                   nullptr, core) == pdPASS;
  }

 private:
  static void TaskEntry(void* arg) { static_cast<UartTcpServer*>(arg)->Run(); }

  static uint32_t NowMs(void*)
  {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
  }

  static int Listen(uint16_t port)
  {
    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0)
    {
      return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(fd, 1) != 0)
    {
      close(fd);
      return -1;
    }
    return fd;
  }

  static bool Configure(int fd)
  {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    const int keep_idle = 5;
    const int keep_interval = 2;
    const int keep_count = 3;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof(keep_idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keep_interval, sizeof(keep_interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keep_count, sizeof(keep_count));
    return Net::ConfigureSendTimeout(fd);
  }

  void Run()
  {
    const int listen_fd = Listen(port_);
    if (listen_fd < 0)
    {
      vTaskDelete(nullptr);
      return;
    }
    for (;;)
    {
      const int fd = accept(listen_fd, nullptr, nullptr);
      if (fd < 0)
      {
        continue;
      }
      if (!Configure(fd))
      {
        close(fd);
        continue;
      }
      router_.SetTcpConnected(true);
      Net::UartTcpSession<RouterT>::Serve(fd, router_, &UartTcpServer::NowMs, nullptr);
      close(fd);
      router_.SetTcpConnected(false);
      // 等待核 0 Pump() 离开 kTcpBridge 并完成停机确认前不接纳下一个 TCP 客户端，
      // 再以消费者身份清空 to_ext_ring_，杜绝上一会话遗留字节泄漏到新客户端。
      // Keep new-client admission closed until core-0 Pump() leaves kTcpBridge and acks
      // the disconnect, then drain to_ext_ring_ as sole consumer before next accept().
      while (!router_.IsTcpQuiesced())
      {
        vTaskDelay(1);
      }
      router_.DiscardToExt();
    }
  }

  RouterT& router_;
  uint16_t port_;
};

}  // namespace XrDap
