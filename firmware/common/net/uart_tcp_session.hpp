// SPDX-License-Identifier: Apache-2.0
#pragma once

// Raw TCP 串口透传会话（端口 3242）：使用 select + 非阻塞 recv/send 把单个已连接套接字
// 与 UartRouterCore 的 2 KiB + 2 KiB SPSC 环全双工桥接。不依赖 FreeRTOS，可在 Linux 宿主
// 用真实回环套接字直接单测。
//
// Raw TCP UART passthrough session (port 3242): bridges one connected socket with
// UartRouterCore's 2 KiB + 2 KiB SPSC rings in full duplex using select + non-blocking
// recv/send. FreeRTOS-free so it can be unit-tested on Linux loopback sockets.

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "lwip/sockets.h"

namespace XrDap::Net
{

/// @brief 在已连接套接字上运行全双工裸流透传，直到对端断开、出错或发送持续阻塞超时 /
///        Run a full-duplex raw byte stream session until peer close, error, or send
///        stall timeout.
/// @tparam RouterT 提供 ToExtReadable/PeekToExt/ConsumeToExt/DiscardToExt 与
///         FromExtWritable/PushFromExt 的路由器类型 / Router providing SPSC ring ops.
template <typename RouterT>
class UartTcpSession
{
 public:
  using NowMsFun = uint32_t (*)(void* ctx);

  static constexpr size_t kChunkBytes = 256U;
  static constexpr uint32_t kDefaultSendStallMs = 5000U;
  static constexpr int kPollTimeoutUs = 2000;

  static void Serve(int fd, RouterT& router, NowMsFun now_ms, void* now_ctx,
                    uint32_t send_stall_ms = kDefaultSendStallMs)
  {
    uint8_t rx_buf[kChunkBytes];
    uint8_t tx_buf[kChunkBytes];
    bool stalling = false;
    uint32_t stall_since_ms = 0U;

    for (;;)
    {
      const size_t can_rx = router.FromExtWritable();
      const size_t can_tx = router.ToExtReadable();

      fd_set rfds;
      fd_set wfds;
      FD_ZERO(&rfds);
      FD_ZERO(&wfds);
      if (can_rx != 0U)
      {
        FD_SET(fd, &rfds);
      }
      if (can_tx != 0U)
      {
        FD_SET(fd, &wfds);
      }
      else
      {
        stalling = false;
      }

      timeval tv{};
      tv.tv_sec = 0;
      tv.tv_usec = kPollTimeoutUs;
      const int ready = select(fd + 1, can_rx != 0U ? &rfds : nullptr,
                               can_tx != 0U ? &wfds : nullptr, nullptr, &tv);
      if (ready < 0)
      {
        if (errno == EINTR)
        {
          continue;
        }
        break;
      }

      if (ready > 0 && can_rx != 0U && FD_ISSET(fd, &rfds))
      {
        const size_t want = can_rx < sizeof(rx_buf) ? can_rx : sizeof(rx_buf);
        const int r = recv(fd, rx_buf, want, MSG_DONTWAIT);
        if (r == 0)
        {
          break;
        }
        if (r < 0)
        {
          if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
          {
            break;
          }
        }
        else
        {
          (void)router.PushFromExt(rx_buf, static_cast<size_t>(r));
        }
      }

      if (can_tx != 0U)
      {
        const uint32_t now = (now_ms != nullptr) ? now_ms(now_ctx) : 0U;
        if (ready > 0 && FD_ISSET(fd, &wfds))
        {
          const size_t peeked = router.PeekToExt(tx_buf, sizeof(tx_buf));
          if (peeked != 0U)
          {
            int send_flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
            send_flags |= MSG_NOSIGNAL;
#endif
            const int w = send(fd, tx_buf, peeked, send_flags);
            if (w > 0)
            {
              (void)router.ConsumeToExt(static_cast<size_t>(w));
              stalling = false;
            }
            else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            {
              break;
            }
            else if (!stalling)
            {
              stalling = true;
              stall_since_ms = now;
            }
          }
        }
        else
        {
          if (!stalling)
          {
            stalling = true;
            stall_since_ms = now;
          }
          else if (now_ms != nullptr &&
                   static_cast<uint32_t>(now - stall_since_ms) >= send_stall_ms)
          {
            break;
          }
        }
      }
    }

    router.DiscardToExt();
  }
};

}  // namespace XrDap::Net
