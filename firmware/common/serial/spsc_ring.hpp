// SPDX-License-Identifier: Apache-2.0
#pragma once

// 无锁单生产者单消费者字节环（容量为 2 的幂，仅用 32 位原子计数）。
// 用于核 0（UartRouter / UartTcpServer）与核 1（RadioLink）之间零阻塞传递串口流。
//
// Lock-free single-producer single-consumer byte ring (power-of-two capacity, 32-bit
// atomics only). Passes UART streams without blocking between core 0 (UartRouter /
// UartTcpServer) and core 1 (RadioLink).

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace XrDap
{

template <size_t Capacity>
class SpscByteRing
{
  static_assert(Capacity >= 2U && (Capacity & (Capacity - 1U)) == 0U,
                "SpscByteRing capacity must be a power of two >= 2");
  static_assert(Capacity <= 65536U, "SpscByteRing capacity must fit uint32_t indices");

 public:
  static constexpr size_t kCapacity = Capacity;
  static constexpr uint32_t kMask = static_cast<uint32_t>(Capacity - 1U);

  /// @brief 当前可读字节数（任意上下文可查询近似值，消费者精确）/ Readable bytes.
  size_t Readable() const
  {
    const uint32_t head = head_.load(std::memory_order_acquire);
    const uint32_t tail = tail_.load(std::memory_order_relaxed);
    return static_cast<size_t>(head - tail);
  }

  /// @brief 当前可写字节数（任意上下文可查询近似值，生产者精确）/ Writable space.
  size_t Writable() const
  {
    const uint32_t head = head_.load(std::memory_order_relaxed);
    const uint32_t tail = tail_.load(std::memory_order_acquire);
    return Capacity - static_cast<size_t>(head - tail);
  }

  bool Empty() const { return Readable() == 0U; }

  /// @brief 生产者：写入最多 len 字节，返回实际写入数 / Producer: push up to len bytes.
  size_t Push(const uint8_t* src, size_t len)
  {
    if (src == nullptr || len == 0U)
    {
      return 0U;
    }
    const uint32_t head = head_.load(std::memory_order_relaxed);
    const uint32_t tail = tail_.load(std::memory_order_acquire);
    const size_t space = Capacity - static_cast<size_t>(head - tail);
    const size_t n = len < space ? len : space;
    if (n == 0U)
    {
      return 0U;
    }
    const size_t idx = static_cast<size_t>(head & kMask);
    const size_t first = (Capacity - idx) < n ? (Capacity - idx) : n;
    std::memcpy(buf_ + idx, src, first);
    if (n > first)
    {
      std::memcpy(buf_, src + first, n - first);
    }
    head_.store(head + static_cast<uint32_t>(n), std::memory_order_release);
    return n;
  }

  /// @brief 消费者：只读预览最多 cap 字节，不推进读指针 / Consumer: peek up to cap bytes.
  size_t Peek(uint8_t* dst, size_t cap) const
  {
    if (dst == nullptr || cap == 0U)
    {
      return 0U;
    }
    const uint32_t head = head_.load(std::memory_order_acquire);
    const uint32_t tail = tail_.load(std::memory_order_relaxed);
    const size_t avail = static_cast<size_t>(head - tail);
    const size_t n = cap < avail ? cap : avail;
    if (n == 0U)
    {
      return 0U;
    }
    const size_t idx = static_cast<size_t>(tail & kMask);
    const size_t first = (Capacity - idx) < n ? (Capacity - idx) : n;
    std::memcpy(dst, buf_ + idx, first);
    if (n > first)
    {
      std::memcpy(dst + first, buf_, n - first);
    }
    return n;
  }

  /// @brief 消费者：推进读指针 n 字节（不得超过可读数）/ Consumer: advance tail by n.
  size_t Consume(size_t n)
  {
    if (n == 0U)
    {
      return 0U;
    }
    const uint32_t head = head_.load(std::memory_order_acquire);
    const uint32_t tail = tail_.load(std::memory_order_relaxed);
    const size_t avail = static_cast<size_t>(head - tail);
    const size_t take = n < avail ? n : avail;
    if (take != 0U)
    {
      tail_.store(tail + static_cast<uint32_t>(take), std::memory_order_release);
    }
    return take;
  }

  /// @brief 消费者：弹出最多 cap 字节 / Consumer: pop up to cap bytes.
  size_t Pop(uint8_t* dst, size_t cap)
  {
    const size_t n = Peek(dst, cap);
    if (n != 0U)
    {
      const uint32_t tail = tail_.load(std::memory_order_relaxed);
      tail_.store(tail + static_cast<uint32_t>(n), std::memory_order_release);
    }
    return n;
  }

  /// @brief 消费者：丢弃当前全部可读字节（SPSC 安全）/ Consumer: discard all queued
  ///        bytes safely without racing the producer.
  void DiscardAll()
  {
    const uint32_t head = head_.load(std::memory_order_acquire);
    tail_.store(head, std::memory_order_release);
  }

 private:
  uint8_t buf_[Capacity] = {};
  std::atomic<uint32_t> head_{0U};
  std::atomic<uint32_t> tail_{0U};
};

}  // namespace XrDap
