// SPDX-License-Identifier: Apache-2.0
// SwdEngine 的高速路径：汇编写死每个半周期的指令，高低半周期指令数相同。
// 每一档展开后都不小，全部档位合起来很大，所以大多放在 flash 里（linker.lf 不把本文件
// 放进 IRAM）。指令缓存未命中只会拉长某一个半周期，SWD 是同步协议，不影响正确性；但
// 缓存与 Wi-Fi、lwIP 共用（S3 上它们在核 0），被挤掉后重新取指会推迟一帧采样。所以
// kIramLevelN 这一档放进 IRAM（S2 和 S3）：它是约 10 MHz 对应的档位；全部放进去要占掉
// 大部分堆。
//
// SwdEngine fast path: the instructions of every half period are fixed in assembly, with
// the same count in the high and low halves. Each unrolled level is sizeable and all the
// levels together are large, so most of them live in flash (linker.lf leaves this file
// out of IRAM). An instruction cache miss only stretches one half period, which SWD,
// being synchronous, tolerates; but the cache is shared with Wi-Fi and lwIP (on core 0 on
// the S3), and a refill after eviction delays a sample frame. The level kIramLevelN
// therefore lives in IRAM (on the S2 and the S3): it is the level for about 10 MHz; all
// levels would take most of the heap.

#include "sdkconfig.h"
#include "swd_engine.hpp"

// 读专用 GPIO 输入的 CPU 指令：S3 在 EE 扩展里，S2 是 get_gpio_in（与 IDF 的
// dedic_gpio_cpu_ll.h 一致）/ The CPU instruction that reads the dedicated-GPIO inputs:
// in the EE extension on the S3, get_gpio_in on the S2 (as in IDF's dedic_gpio_cpu_ll.h).
#if CONFIG_IDF_TARGET_ESP32S3
#define XRDAP_GET_GPIO_IN "ee.get_gpio_in"
#else
#define XRDAP_GET_GPIO_IN "get_gpio_in"
#endif

// kIramLevelN 这一档放进 IRAM（S2 和 S3），见 linker.lf / The level kIramLevelN goes into
// IRAM (S2 and S3), see linker.lf.
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S2
#define XRDAP_IRAM_LEVEL_ATTR IRAM_ATTR
#else
#define XRDAP_IRAM_LEVEL_ATTR
#endif

namespace XrDap
{
namespace
{
using Request = LibXR::Debug::SwdProtocol::Request;
using Response = LibXR::Debug::SwdProtocol::Response;
using Ack = LibXR::Debug::SwdProtocol::Ack;

using LibXR::Debug::SwdProtocol::DecodeAck;
using LibXR::Debug::SwdProtocol::EncodeRequest;

inline uint32_t Now() { return esp_cpu_get_cycle_count(); }

inline void Spin(uint32_t cycles)
{
  const uint32_t t0 = Now();
  while ((Now() - t0) < cycles)
  {
  }
}

inline void Out(uint32_t value) { dedic_gpio_cpu_ll_write_all(value); }

// 输出 BITS 位数据（val 低 BITS 位，低位先发），PAR 为 1 时再输出一位校验位 pb。
// 低半周期：写沿（SWCLK 低，SWDIO 为这一位）、算高电平值、N 个 nop；
// 高半周期：写沿（SWCLK 高）、在空闲指令位算下一位要输出的值、凑够 N + 2 条指令。
// 下一位直接从 val 取（extui 取一位，movnez 选 SWDIO 的位），不先展开成数组。
//
// Writes BITS bits of data (the low BITS bits of val, low bit first), then a parity bit
// pb when PAR is 1. Low half: write the edge (SWCLK low, SWDIO this bit), compute the
// high level value, N nops. High half: write the edge (SWCLK high), compute the next
// bit's value in the free instruction slots, fill up to N + 2 instructions. The next bit
// comes straight from val (extui takes one bit, movnez picks the SWDIO bit), without an
// array first.
template <int N, int BITS, int PAR>
inline __attribute__((always_inline)) void WriteBits(uint32_t val, uint32_t dm,
                                                     uint32_t cm, uint32_t pb)
{
  uint32_t a;
  uint32_t h;
  uint32_t t;
  asm volatile(
      "extui %[t], %[v], 0, 1\n"
      "movi %[a], 0\n"
      "movnez %[a], %[dm], %[t]\n"
      ".set xr_i, 0\n"
      ".rept %c[cnt]\n"
      "wur.gpio_out %[a]\n"
      "or %[h], %[a], %[cm]\n"
      ".rept %c[n]\n nop\n .endr\n"
      "wur.gpio_out %[h]\n"
      ".if xr_i + 1 < %c[bits]\n"
      "extui %[t], %[v], xr_i + 1, 1\n"
      "movi %[a], 0\n"
      "movnez %[a], %[dm], %[t]\n"
      ".rept %c[n] - 2\n nop\n .endr\n"
      ".elseif (xr_i + 1 == %c[bits]) && %c[par]\n"
      "movi %[a], 0\n"
      "movnez %[a], %[dm], %[pb]\n"
      ".rept %c[n] - 1\n nop\n .endr\n"
      ".else\n"
      ".rept %c[n] + 1\n nop\n .endr\n"
      ".endif\n"
      ".set xr_i, xr_i + 1\n"
      ".endr\n"
      : [a] "=&r"(a), [h] "=&r"(h), [t] "=&r"(t)
      : [v] "r"(val), [dm] "r"(dm), [cm] "r"(cm), [pb] "r"(pb), [cnt] "i"(BITS + PAR),
        [bits] "i"(BITS), [par] "i"(PAR), [n] "i"(N)
      : "memory");
}

// 读 COUNT 位。前 32 位在高半周期里直接拼进 acc（srl 移到最低位、extui 取一位、slli
// 放回原位、or 合并，都放在空闲指令位里）；第 32 位起的原始输入寄存器值存进 raw[]。
// 低半周期：写沿、N 个 nop、采样；高半周期：写沿、处理采到的这一位、凑够 N + 2 条指令。
// 采样是低半周期的最后一条指令，紧挨着上升沿。
//
// Reads COUNT bits. The first 32 bits are assembled into acc during the high half (srl to
// the lowest bit, extui one bit, slli back in place, or to merge, all in the free
// instruction slots); from bit 32 on, the raw input register values go into raw[]. Low
// half: write the edge, N nops, sample. High half: write the edge, handle the sampled
// bit, fill up to N + 2 instructions. The sample is the last instruction of the low half,
// right before the rising edge.
template <int N, int COUNT>
inline __attribute__((always_inline)) uint32_t ReadBits(uint32_t* raw, uint32_t vlo,
                                                        uint32_t vhi, uint32_t shift)
{
  uint32_t acc;
  uint32_t x;
  uint32_t t;
  asm volatile(
      "ssr %[sh]\n"
      "movi %[acc], 0\n"
      ".set xr_i, 0\n"
      ".rept %c[cnt]\n"
      "wur.gpio_out %[lo]\n"
      ".rept %c[n]\n nop\n .endr\n" XRDAP_GET_GPIO_IN
      " %[x]\n"
      "wur.gpio_out %[hi]\n"
      ".if xr_i < 32\n"
      "srl %[t], %[x]\n"
      "extui %[t], %[t], 0, 1\n"
      ".if xr_i > 0\n"
      "slli %[t], %[t], xr_i\n"
      ".rept %c[n] - 3\n nop\n .endr\n"
      ".else\n"
      ".rept %c[n] - 2\n nop\n .endr\n"
      ".endif\n"
      "or %[acc], %[acc], %[t]\n"
      ".else\n"
      "s32i %[x], %[p], 4*(xr_i-32)\n"
      ".rept %c[n]\n nop\n .endr\n"
      ".endif\n"
      ".set xr_i, xr_i + 1\n"
      ".endr\n"
      : [acc] "=&r"(acc), [x] "=&r"(x), [t] "=&r"(t)
      : [p] "r"(raw), [lo] "r"(vlo), [hi] "r"(vhi), [sh] "r"(shift), [cnt] "i"(COUNT),
        [n] "i"(N)
      : "memory");
  return acc;
}

template <int N>
inline __attribute__((always_inline)) LibXR::ErrorCode XferBody(const SwdFastPins& pins,
                                                                const Request& req,
                                                                Response& resp)
{
  const uint32_t cm = pins.cm;
  const uint32_t dm = pins.dm;
  const uint32_t sh = static_cast<uint32_t>(__builtin_ctz(pins.im));
  uint32_t raw[2];
  resp.ack = Ack::PROTOCOL;
  resp.rdata = 0U;
  resp.parity_ok = true;

  pins.swdio->SetOutputEnable(true);
  WriteBits<N, 8, 0>(EncodeRequest(req), dm, cm, 0U);

  // 释放 SWDIO：换向时钟 + 3 位 ACK（acc 的位 0 是换向时钟，位 1 到 3 是 ACK）/ Release
  // SWDIO: turnaround clock + 3 ACK bits (bit 0 of acc is the turnaround, bits 1 to 3 the
  // ACK).
  pins.swdio->SetOutputEnable(false);
  const uint32_t ack_bits = ReadBits<N, 4>(raw, dm, dm | cm, sh);
  resp.ack = DecodeAck(static_cast<uint8_t>((ack_bits >> 1) & 7U));

  if (resp.ack != Ack::OK)
  {
    if (resp.ack == Ack::NO_ACK || resp.ack == Ack::PROTOCOL)
    {
      // 与 CMSIS-DAP 一致：ACK 不是 OK、WAIT、FAULT 时目标可能仍在数据阶段，换向时钟加
      // 33 个时钟都在释放 SWDIO 的状态下发出 / As in CMSIS-DAP: with an ACK other than
      // OK, WAIT or FAULT the target may still be in the data phase, so the turnaround
      // and 33 more clocks all run with SWDIO released.
      (void)ReadBits<N, 34>(raw, dm, dm | cm, sh);
    }
    else
    {
      // 换向时钟，不进数据阶段 / Turnaround clock, no data phase.
      (void)ReadBits<N, 1>(raw, dm, dm | cm, sh);
    }
    Out(dm);
    pins.swdio->SetOutputEnable(true);
    return LibXR::ErrorCode::OK;
  }

  if (req.rnw)
  {
    // 32 位数据 + 校验位 + 换向时钟；raw[0] 是校验位的采样 / 32 data bits + parity +
    // turnaround clock; raw[0] is the sampled parity.
    const uint32_t data = ReadBits<N, 34>(raw, dm, dm | cm, sh);
    Out(dm);
    pins.swdio->SetOutputEnable(true);
    const uint32_t parity = (raw[0] >> sh) & 1U;
    resp.rdata = data;
    resp.parity_ok = (parity == static_cast<uint32_t>(__builtin_parity(data)));
  }
  else
  {
    const uint32_t data = req.wdata;
    // 换向时钟，之后主机驱动 SWDIO / Turnaround clock, then the host drives SWDIO.
    (void)ReadBits<N, 1>(raw, dm, dm | cm, sh);
    pins.swdio->SetOutputEnable(true);
    // GPIO_ENABLE 读回之后输出已经生效，不再额外等待 / After the GPIO_ENABLE read-back
    // the output is in effect, so no further wait.
    WriteBits<N, 32, 1>(data, dm, cm, static_cast<uint32_t>(__builtin_parity(data)));
    if (req.port == LibXR::Debug::SwdProtocol::Port::AP)
    {
      // AP 写之后多发几个低电平时钟，让 MEM-AP 忙完，否则紧接着的读会收到 WAIT / After an
      // AP write, a few more clocks with SWDIO low let the MEM-AP finish; a read right
      // after would get WAIT.
      for (uint32_t i = 0; i < pins.idle_after_ap_write; ++i)
      {
        WriteBits<N, 1, 0>(0U, dm, cm, 0U);
      }
    }
    Out(dm);
  }
  return LibXR::ErrorCode::OK;
}

// 放在 flash 里的档位 / A level in flash.
template <int N>
LibXR::ErrorCode Xfer(const SwdFastPins& pins, const Request& req, Response& resp)
{
  return XferBody<N>(pins, req, resp);
}

/// 放进 IRAM 的档位：每个半周期 N + 2 条指令，240 MHz 下约 10 MHz / The level in IRAM:
/// N + 2 instructions per half period, about 10 MHz at 240 MHz.
constexpr int kIramLevelN = 10;

XRDAP_IRAM_LEVEL_ATTR LibXR::ErrorCode XferIram(const SwdFastPins& pins,
                                                const Request& req, Response& resp)
{
  return XferBody<kIramLevelN>(pins, req, resp);
}

#if CONFIG_IDF_TARGET_ESP32S3
/// S3 专用的 24 MHz (N = 3, ~23.7 MHz) 与 20 MHz (N = 4, ~19.8 MHz) IRAM 档位：避免高主频
/// 采样时 SWD 快路径被 Wi-Fi 挤出 ICache。 /
/// S3-only 24 MHz (N = 3) and 20 MHz (N = 4) IRAM levels: prevent Wi-Fi ICache eviction
/// during fast sampling.
IRAM_ATTR LibXR::ErrorCode Xfer24MHzIram(const SwdFastPins& pins, const Request& req,
                                         Response& resp)
{
  return XferBody<3>(pins, req, resp);
}

IRAM_ATTR LibXR::ErrorCode Xfer20MHzIram(const SwdFastPins& pins, const Request& req,
                                         Response& resp)
{
  return XferBody<4>(pins, req, resp);
}
#endif

// 用这一档读 32 位（64 个半周期），取 4 次里最少的一次。调用前 SWDIO 应已释放。
//
// Reads 32 bits at this level (64 half periods), the least of 4 runs. SWDIO must be
// released before the call.
template <int N>
uint32_t MeasureHalfX16(const SwdFastPins& pins)
{
  uint32_t raw[2];
  uint32_t best = UINT32_MAX;
  const uint32_t sh = static_cast<uint32_t>(__builtin_ctz(pins.im));
  for (int rep = 0; rep < 4; ++rep)
  {
    const uint32_t t0 = Now();
    (void)ReadBits<N, 32>(raw, pins.dm, pins.dm | pins.cm, sh);
    const uint32_t used = Now() - t0;
    best = (used < best) ? used : best;
  }
  Out(pins.dm);
  return (best * 16U + 32U) / 64U;
}

// 档位：每个半周期 N + 2 条指令。240 MHz 下 N = 3 约 23.7 MHz，N = 4 约 19.8 MHz，
// N = 16 约 6.7 MHz。不提供 N = 2（约 29.5 MHz）：目标在上升沿后约 45 ns 才让数据有效，
// 半周期短于约 4.5 个 CPU 周期就采不到。N = 3 裕量很小。
//
// Levels: N + 2 instructions per half period. At 240 MHz N = 3 is about 23.7 MHz, N = 4
// about 19.8 MHz, N = 16 about 6.7 MHz. N = 2 (about 29.5 MHz) is left out: the target's
// data becomes valid about 45 ns after the rising edge, so a half period under about 4.5
// CPU cycles cannot sample it. N = 3 has little margin.
struct Level
{
  SwdFastXferFn xfer;
  uint32_t (*measure)(const SwdFastPins&);
};

constexpr Level kLevels[kSwdFastLevels] = {
#if CONFIG_IDF_TARGET_ESP32S3
    {&Xfer24MHzIram, &MeasureHalfX16<3>}, {&Xfer20MHzIram, &MeasureHalfX16<4>},
#else
    {&Xfer<3>, &MeasureHalfX16<3>},   {&Xfer<4>, &MeasureHalfX16<4>},
#endif
    {&Xfer<5>, &MeasureHalfX16<5>},       {&Xfer<6>, &MeasureHalfX16<6>},
    {&Xfer<7>, &MeasureHalfX16<7>},       {&Xfer<8>, &MeasureHalfX16<8>},
    {&Xfer<9>, &MeasureHalfX16<9>},       {&XferIram, &MeasureHalfX16<kIramLevelN>},
    {&Xfer<11>, &MeasureHalfX16<11>},     {&Xfer<12>, &MeasureHalfX16<12>},
    {&Xfer<14>, &MeasureHalfX16<14>},     {&Xfer<16>, &MeasureHalfX16<16>},
};
}  // namespace

SwdFastXferFn SwdFastTransferFn(size_t level) { return kLevels[level].xfer; }

uint32_t SwdFastMeasureHalfX16(size_t level, const SwdFastPins& pins)
{
  return kLevels[level].measure(pins);
}

}  // namespace XrDap
