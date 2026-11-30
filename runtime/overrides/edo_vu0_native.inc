// Gerado por tools/gen_vu1_native.py - Executor nativo VU1 para microprogramas quentes.
#include "runtime/ps2_vu1.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using Ps2Vu1NativeFn = bool (*)(uint64_t codeHash, VU1State &st, uint8_t *vuData, uint32_t dataSize,
                                GS &gs, PS2Memory *memory, uint64_t *outGifHash, uint64_t *outGifBytes, bool replaySink);
extern void ps2_vu1_register_native_executor(Ps2Vu1NativeFn fn);

namespace {

inline float normFast(float value) noexcept {
    // MXCSR FTZ+DAZ (0x8040) is enabled by VU1Interpreter::run() on x86-64.
    return value;
}

inline float normMac(float value, uint32_t laneBit, uint32_t &mac) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, 4);
    const uint32_t exp = (bits >> 23) & 0xFFu;
    if (bits & 0x80000000u) mac |= (laneBit << 4);
    if (exp == 0u) {
        if (bits & 0x007FFFFFu) mac |= (laneBit << 8);
        mac |= laneBit;
        bits &= 0x80000000u;
        std::memcpy(&value, &bits, 4);
    } else if (exp == 0xFFu) {
        mac |= (laneBit << 12);
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&value, &bits, 4);
    }
    return value;
}

inline float vuMinMax(float a, float b, bool maximum) noexcept {
    int32_t left, right;
    std::memcpy(&left, &a, 4);
    std::memcpy(&right, &b, 4);
    const bool reverse = left < 0 && right < 0;
    const bool chooseLeft = (maximum != reverse) ? left > right : left < right;
    const int32_t bits = chooseLeft ? left : right;
    float res;
    std::memcpy(&res, &bits, 4);
    return res;
}

inline int32_t vuFloatToInt(float value, float scale) noexcept {
    const double scaled = static_cast<double>(value) * static_cast<double>(scale);
    if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
        return std::numeric_limits<int32_t>::max();
    if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
        return std::numeric_limits<int32_t>::min();
    return static_cast<int32_t>(scaled);
}

inline float vuEsin(float value) noexcept {
    constexpr float c[] = {1.0f, -0.166666567325592f, 0.008333025500178f, -0.000198074136279f, 0.000002601886990f};
    const float sq = value * value;
    float poly = c[4];
    for (int i = 3; i >= 0; --i) poly = c[i] + sq * poly;
    return value * poly;
}

static void vu1Xgkick(uint32_t qwordAddr, uint8_t *vuData, uint32_t dataSize,
                      GS &gs, PS2Memory *memory, uint64_t *outGifHash, uint64_t *outGifBytes, bool replaySink) {
    if (!vuData || dataSize == 0u) return;
    const uint32_t mask = dataSize - 1u;
    const uint32_t startSrc = (qwordAddr * 16u) & mask;
    uint32_t src = startSrc;
    // Zero-copy fast path: single EOP GIFtag that does not wrap VU1 data RAM.
    {
        uint64_t tagLo = 0;
        std::memcpy(&tagLo, vuData + src, 8u);
        const bool eop = ((tagLo >> 15) & 1u) != 0u;
        if (eop) {
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u) nreg = 16u;
            uint64_t tagBytes = 16u;
            if (flg == 0u) tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (flg == 1u) tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1ull) & ~1ull) * 8u;
            else tagBytes += static_cast<uint64_t>(nloop) * 16u;
            if (tagBytes <= 65536u && startSrc + tagBytes <= dataSize) {
                const uint32_t copied = static_cast<uint32_t>(tagBytes);
                const uint8_t *ptr = vuData + startSrc;
                if (outGifHash && outGifBytes) {
                    uint64_t h = *outGifHash;
                    for (uint32_t i = 0; i < copied; ++i) h = (h ^ ptr[i]) * 1099511628211ull;
                    *outGifHash = h;
                    *outGifBytes += copied;
                }
                if (replaySink) return;
                if (memory) memory->submitGifPacket(GifPathId::Path1, ptr, copied);
                else gs.processGIFPacket(ptr, copied);
                return;
            }
        }
    }
    static thread_local uint8_t pkt[65536];
    uint32_t copied = 0u;
    while (copied + 16u <= sizeof(pkt)) {
        uint64_t tagLo = 0;
        std::memcpy(&tagLo, vuData + src, 8u);
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const bool eop = ((tagLo >> 15) & 1u) != 0u;
        const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (nreg == 0u) nreg = 16u;
        uint64_t tagBytes = 16u;
        if (flg == 0u) tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
        else if (flg == 1u) tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1ull) & ~1ull) * 8u;
        else tagBytes += static_cast<uint64_t>(nloop) * 16u;
        if (copied + tagBytes > sizeof(pkt)) break;
        uint32_t rem = static_cast<uint32_t>(tagBytes);
        while (rem > 0u) {
            const uint32_t chunk = std::min<uint32_t>(rem, dataSize - src);
            std::memcpy(pkt + copied, vuData + src, chunk);
            copied += chunk;
            src = (src + chunk) & mask;
            rem -= chunk;
        }
        if (eop) break;
    }
    if (copied == 0u) return;
    if (outGifHash && outGifBytes) {
        uint64_t h = *outGifHash;
        for (uint32_t i = 0; i < copied; ++i) h = (h ^ pkt[i]) * 1099511628211ull;
        *outGifHash = h;
        *outGifBytes += copied;
    }
    if (replaySink) return;
    if (memory) memory->submitGifPacket(GifPathId::Path1, pkt, copied);
    else gs.processGIFPacket(pkt, copied);
}

__attribute__((optimize("O2", "no-gcse", "no-tree-pre"))) static bool run_prog_0_03cb84bf2160f87a(VU1State &st, uint8_t * __restrict vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, uint64_t *outGifHash, uint64_t *outGifBytes, bool replaySink) {
  uint32_t pc = st.pc & 0x0FF8u;
  switch (pc) {
  case 0x0000u: break;
  case 0x0008u: break;
  case 0x0010u: break;
  case 0x0018u: break;
  case 0x0020u: break;
  case 0x0028u: break;
  case 0x0030u: break;
  case 0x0038u: break;
  case 0x0040u: break;
  case 0x0048u: break;
  case 0x0050u: break;
  case 0x0058u: break;
  case 0x0060u: break;
  case 0x0068u: break;
  case 0x0070u: break;
  case 0x0078u: break;
  case 0x0080u: break;
  case 0x0088u: break;
  case 0x0090u: break;
  case 0x0098u: break;
  case 0x00A0u: break;
  case 0x00A8u: break;
  case 0x00B0u: break;
  case 0x00B8u: break;
  case 0x00C0u: break;
  case 0x00C8u: break;
  case 0x00D0u: break;
  case 0x00D8u: break;
  case 0x00E0u: break;
  case 0x00E8u: break;
  case 0x00F0u: break;
  case 0x00F8u: break;
  case 0x0100u: break;
  case 0x0108u: break;
  case 0x0110u: break;
  case 0x0118u: break;
  case 0x0120u: break;
  case 0x0128u: break;
  case 0x0130u: break;
  case 0x0138u: break;
  case 0x0140u: break;
  case 0x0148u: break;
  case 0x0150u: break;
  case 0x0158u: break;
  case 0x0160u: break;
  case 0x0168u: break;
  case 0x0170u: break;
  case 0x0178u: break;
  case 0x0180u: break;
  case 0x0188u: break;
  case 0x0190u: break;
  case 0x0198u: break;
  case 0x01A0u: break;
  case 0x01A8u: break;
  case 0x01B0u: break;
  case 0x01B8u: break;
  case 0x01C0u: break;
  case 0x01C8u: break;
  case 0x01D0u: break;
  case 0x01D8u: break;
  case 0x01E0u: break;
  case 0x01E8u: break;
  case 0x01F0u: break;
  case 0x01F8u: break;
  case 0x0200u: break;
  case 0x0208u: break;
  case 0x0210u: break;
  case 0x0218u: break;
  case 0x0220u: break;
  case 0x0228u: break;
  case 0x0230u: break;
  case 0x0238u: break;
  case 0x0240u: break;
  case 0x0248u: break;
  case 0x0250u: break;
  case 0x0258u: break;
  case 0x0260u: break;
  case 0x0268u: break;
  case 0x0270u: break;
  case 0x0278u: break;
  case 0x0280u: break;
  case 0x0288u: break;
  case 0x0290u: break;
  case 0x0298u: break;
  case 0x02A0u: break;
  case 0x02A8u: break;
  case 0x02B0u: break;
  case 0x02B8u: break;
  case 0x02C0u: break;
  case 0x02C8u: break;
  default: return false;
  }
  const uint32_t dataMask = dataSize - 1u;
  float (* __restrict vf)[4] = st.vf;
  float * __restrict acc = st.acc;
  int32_t * __restrict vi = st.vi;
  float q = st.q, p = st.p, ireg = st.i;
  uint32_t macReg = st.mac;
  uint32_t statusReg = st.status;
  uint32_t cyc = 0u;
  uint32_t vfReady[32][4]{};
  bool qPending = false; float qVal = 0.0f; uint32_t qReady = 0u;
  bool pPending = false; float pVal = 0.0f; uint32_t pReady = 0u;
  struct MacSlot { uint32_t mac; uint32_t status; uint32_t ready; uint32_t issue; bool isFsset; bool writesStatus; };
  MacSlot macPipe[8]; uint32_t macHead = 0u; uint32_t macMask = 0u;
  auto commitMac = [&](uint32_t c) noexcept {
    if (!macMask) return;
    for (uint32_t k = 0; k < 8u; ++k) {
      uint32_t idx = (macHead + k) & 7u;
      if ((macMask & (1u << idx)) && macPipe[idx].ready <= c) {
        if (macPipe[idx].isFsset) { statusReg = (statusReg & 0x3Fu) | macPipe[idx].status; }
        else { macReg = macPipe[idx].mac; if (macPipe[idx].writesStatus) { uint32_t s = ((macReg & 0xFu) ? 1u : 0u) | ((macReg & 0xF0u) ? 2u : 0u) | ((macReg & 0xF00u) ? 4u : 0u) | ((macReg & 0xF000u) ? 8u : 0u); statusReg = (statusReg & 0xFC0u) | s | (s << 6); } }
        macMask &= ~(1u << idx);
      }
    }
  };
  auto pushMac = [&](uint32_t m, uint32_t r) noexcept {
    uint32_t idx = macHead & 7u; macPipe[idx] = {m, 0u, r, cyc, false, true}; macMask |= (1u << idx); ++macHead;
  };
  auto pushFsset = [&](uint32_t s, uint32_t r) noexcept {
    if (macMask) { for (uint32_t k = 0; k < 8u; ++k) { if ((macMask & (1u << k)) && macPipe[k].issue == cyc) macPipe[k].writesStatus = false; } }
    uint32_t idx = macHead & 7u; macPipe[idx] = {0u, s, r, cyc, true, false}; macMask |= (1u << idx); ++macHead;
  };
  bool branchPending = false; int branchDelay = 0; uint32_t branchTarget = 0u;
  bool ebit = false;
  bool xgkickPending = false; uint32_t xgkickAddr = 0u;
  auto flushXgkick = [&]() { if (xgkickPending) { xgkickPending = false; vu1Xgkick(xgkickAddr, vuData, dataSize, gs, memory, outGifHash, outGifBytes, replaySink); } };
  int viBakReg = 0; int32_t viBakVal = 0;
  auto readBranchVi = [&](int r) noexcept -> int32_t { return (r != 0 && r == viBakReg) ? viBakVal : vi[r]; };
  switch (pc) {
  case 0x0000u: goto L_0000;
  case 0x0008u: goto L_0008;
  case 0x0010u: goto L_0010;
  case 0x0018u: goto L_0018;
  case 0x0020u: goto L_0020;
  case 0x0028u: goto L_0028;
  case 0x0030u: goto L_0030;
  case 0x0038u: goto L_0038;
  case 0x0040u: goto L_0040;
  case 0x0048u: goto L_0048;
  case 0x0050u: goto L_0050;
  case 0x0058u: goto L_0058;
  case 0x0060u: goto L_0060;
  case 0x0068u: goto L_0068;
  case 0x0070u: goto L_0070;
  case 0x0078u: goto L_0078;
  case 0x0080u: goto L_0080;
  case 0x0088u: goto L_0088;
  case 0x0090u: goto L_0090;
  case 0x0098u: goto L_0098;
  case 0x00A0u: goto L_00A0;
  case 0x00A8u: goto L_00A8;
  case 0x00B0u: goto L_00B0;
  case 0x00B8u: goto L_00B8;
  case 0x00C0u: goto L_00C0;
  case 0x00C8u: goto L_00C8;
  case 0x00D0u: goto L_00D0;
  case 0x00D8u: goto L_00D8;
  case 0x00E0u: goto L_00E0;
  case 0x00E8u: goto L_00E8;
  case 0x00F0u: goto L_00F0;
  case 0x00F8u: goto L_00F8;
  case 0x0100u: goto L_0100;
  case 0x0108u: goto L_0108;
  case 0x0110u: goto L_0110;
  case 0x0118u: goto L_0118;
  case 0x0120u: goto L_0120;
  case 0x0128u: goto L_0128;
  case 0x0130u: goto L_0130;
  case 0x0138u: goto L_0138;
  case 0x0140u: goto L_0140;
  case 0x0148u: goto L_0148;
  case 0x0150u: goto L_0150;
  case 0x0158u: goto L_0158;
  case 0x0160u: goto L_0160;
  case 0x0168u: goto L_0168;
  case 0x0170u: goto L_0170;
  case 0x0178u: goto L_0178;
  case 0x0180u: goto L_0180;
  case 0x0188u: goto L_0188;
  case 0x0190u: goto L_0190;
  case 0x0198u: goto L_0198;
  case 0x01A0u: goto L_01A0;
  case 0x01A8u: goto L_01A8;
  case 0x01B0u: goto L_01B0;
  case 0x01B8u: goto L_01B8;
  case 0x01C0u: goto L_01C0;
  case 0x01C8u: goto L_01C8;
  case 0x01D0u: goto L_01D0;
  case 0x01D8u: goto L_01D8;
  case 0x01E0u: goto L_01E0;
  case 0x01E8u: goto L_01E8;
  case 0x01F0u: goto L_01F0;
  case 0x01F8u: goto L_01F8;
  case 0x0200u: goto L_0200;
  case 0x0208u: goto L_0208;
  case 0x0210u: goto L_0210;
  case 0x0218u: goto L_0218;
  case 0x0220u: goto L_0220;
  case 0x0228u: goto L_0228;
  case 0x0230u: goto L_0230;
  case 0x0238u: goto L_0238;
  case 0x0240u: goto L_0240;
  case 0x0248u: goto L_0248;
  case 0x0250u: goto L_0250;
  case 0x0258u: goto L_0258;
  case 0x0260u: goto L_0260;
  case 0x0268u: goto L_0268;
  case 0x0270u: goto L_0270;
  case 0x0278u: goto L_0278;
  case 0x0280u: goto L_0280;
  case 0x0288u: goto L_0288;
  case 0x0290u: goto L_0290;
  case 0x0298u: goto L_0298;
  case 0x02A0u: goto L_02A0;
  case 0x02A8u: goto L_02A8;
  case 0x02B0u: goto L_02B0;
  case 0x02B8u: goto L_02B8;
  case 0x02C0u: goto L_02C0;
  case 0x02C8u: goto L_02C8;
  default: goto done;
  }
branch_dispatch:
  flushXgkick();
  switch (pc) {
  case 0x0178u: goto L_0178;
  case 0x01A0u: goto L_01A0;
  case 0x02C0u: goto L_02C0;
  default: goto done;
  }
L_0000:
  {
    {
      float r3 = normFast(vf[19][3]) + normFast(vf[20][3]);
      vf[21][3] = r3;
    }
    vi[2] = (int32_t)(int16_t)((vi[0] + 0) & 0xFFFF);
    ++cyc;
  }
L_0008:
  {
    {
      float r3 = normFast(vf[18][3]) + normFast(vf[20][3]);
      vf[20][3] = r3;
    }
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (0)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0010:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (1)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0018:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (2)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0020:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (3)) * 16u) & dataMask;
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0028:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (4)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
    }
    ++cyc;
  }
L_0030:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (5)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
    }
    ++cyc;
  }
L_0038:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (6)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
    }
    ++cyc;
  }
L_0040:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (1)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
    }
    ++cyc;
  }
L_0048:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (2)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
    }
    ++cyc;
  }
L_0050:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (3)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
    }
    ++cyc;
  }
L_0058:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (4)) * 16u) & dataMask;
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0060:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (5)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0068:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (6)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0070:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (7)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0078:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (8)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[20][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[20][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[20][2], 4u);
    }
    ++cyc;
  }
L_0080:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (9)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[20][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[20][2], 4u);
    }
    ++cyc;
  }
L_0088:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (10)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[20][0], 4u);
      std::memcpy(vuData + a + 8u, &vf[20][2], 4u);
    }
    ++cyc;
  }
L_0090:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (11)) * 16u) & dataMask;
      std::memcpy(vuData + a + 8u, &vf[20][2], 4u);
    }
    ++cyc;
  }
L_0098:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (12)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[20][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[20][1], 4u);
    }
    ++cyc;
  }
L_00A0:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (13)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[20][1], 4u);
    }
    ++cyc;
  }
L_00A8:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (14)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[20][0], 4u);
    }
    ++cyc;
  }
L_00B0:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (9)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[21][0], 4u);
    }
    ++cyc;
  }
L_00B8:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (10)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[21][1], 4u);
    }
    ++cyc;
  }
L_00C0:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (11)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[21][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[21][1], 4u);
    }
    ++cyc;
  }
L_00C8:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (12)) * 16u) & dataMask;
      std::memcpy(vuData + a + 8u, &vf[21][2], 4u);
    }
    ++cyc;
  }
L_00D0:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (13)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[21][0], 4u);
      std::memcpy(vuData + a + 8u, &vf[21][2], 4u);
    }
    ++cyc;
  }
L_00D8:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (14)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[21][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[21][2], 4u);
    }
    ++cyc;
  }
L_00E0:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (15)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[21][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[21][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[21][2], 4u);
    }
    ++cyc;
  }
L_00E8:
  {
    branchPending = true; branchDelay = 1; branchTarget = 0x0178u;
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_00F0:
  {
    int32_t oldVi = vi[3];
    vi[3] = (int32_t)(int16_t)((vi[0] + 16) & 0xFFFF);
    viBakReg = 3; viBakVal = oldVi;
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_00F8:
  {
    vi[2] = (int32_t)(int16_t)((vi[0] + 0) & 0xFFFF);
    ++cyc;
  }
L_0100:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (0)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0108:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (1)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0110:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (2)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0118:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (3)) * 16u) & dataMask;
      std::memcpy(vuData + a + 8u, &vf[18][2], 4u);
    }
    ++cyc;
  }
L_0120:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (4)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
    }
    ++cyc;
  }
L_0128:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (5)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[18][1], 4u);
    }
    ++cyc;
  }
L_0130:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (6)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[18][0], 4u);
    }
    ++cyc;
  }
L_0138:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (1)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
    }
    ++cyc;
  }
L_0140:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (2)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
    }
    ++cyc;
  }
L_0148:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (3)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
    }
    ++cyc;
  }
L_0150:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (4)) * 16u) & dataMask;
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0158:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (5)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0160:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (6)) * 16u) & dataMask;
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0168:
  {
    { uint32_t a = ((uint32_t)(int32_t)(vi[2] + (7)) * 16u) & dataMask;
      std::memcpy(vuData + a + 0u, &vf[19][0], 4u);
      std::memcpy(vuData + a + 4u, &vf[19][1], 4u);
      std::memcpy(vuData + a + 8u, &vf[19][2], 4u);
    }
    ++cyc;
  }
L_0170:
  {
    vi[3] = (int32_t)(int16_t)((vi[0] + 8) & 0xFFFF);
    ++cyc;
  }
L_0178:
  {
    vi[3] = (int32_t)(int16_t)((vi[3] + vi[2]) & 0xFFFF);
    ++cyc;
  }
L_0180:
  {
    {
      float r3 = normFast(vf[13][3]) + normFast(vf[0][0]);
      vf[28][3] = r3;
    }
    vi[9] = (int32_t)(int16_t)((vi[0] + 208) & 0xFFFF);
    ++cyc;
  }
L_0188:
  {
    {
      float r3 = normFast(vf[14][3]) + normFast(vf[0][0]);
      vf[29][3] = r3;
    }
    vi[10] = (int32_t)(int16_t)((vi[0] + 0) & 0xFFFF);
    ++cyc;
  }
L_0190:
  {
    {
      float r3 = normFast(vf[15][3]) + normFast(vf[0][0]);
      vf[30][3] = r3;
    }
    vi[13] = (int32_t)(int16_t)((vi[0] + 208) & 0xFFFF);
    ++cyc;
  }
L_0198:
  {
    {
      float r3 = normFast(vf[16][3]) + normFast(vf[0][0]);
      vf[31][3] = r3;
    }
    vi[14] = (int32_t)(int16_t)((vi[0] + 3536) & 0xFFFF);
    ++cyc;
  }
L_01A0:
  {
    { uint32_t a = ((uint32_t)(uint16_t)vi[2] * 16u) & dataMask;
      std::memcpy(vf[20], vuData + a, 16u);
      vi[2] = (int32_t)(int16_t)(vi[2] + 1);
    }
    ++cyc;
  }
L_01A8:
  {
    ++cyc;
  }
L_01B0:
  {
    ++cyc;
  }
L_01B8:
  {
    ++cyc;
  }
L_01C0:
  {
    {
      float r0 = normFast(vf[1][0]) * normFast(vf[20][0]);
      float r1 = normFast(vf[1][1]) * normFast(vf[20][0]);
      float r2 = normFast(vf[1][2]) * normFast(vf[20][0]);
      float r3 = normFast(vf[1][3]) * normFast(vf[20][0]);
      acc[0] = r0;
      acc[1] = r1;
      acc[2] = r2;
      acc[3] = r3;
    }
    ++cyc;
  }
L_01C8:
  {
    {
      float r0 = normFast(acc[0]) + normFast(vf[2][0]) * normFast(vf[20][1]);
      float r1 = normFast(acc[1]) + normFast(vf[2][1]) * normFast(vf[20][1]);
      float r2 = normFast(acc[2]) + normFast(vf[2][2]) * normFast(vf[20][1]);
      float r3 = normFast(acc[3]) + normFast(vf[2][3]) * normFast(vf[20][1]);
      acc[0] = r0;
      acc[1] = r1;
      acc[2] = r2;
      acc[3] = r3;
    }
    ++cyc;
  }
L_01D0:
  {
    {
      float r0 = normFast(acc[0]) + normFast(vf[3][0]) * normFast(vf[20][2]);
      float r1 = normFast(acc[1]) + normFast(vf[3][1]) * normFast(vf[20][2]);
      float r2 = normFast(acc[2]) + normFast(vf[3][2]) * normFast(vf[20][2]);
      float r3 = normFast(acc[3]) + normFast(vf[3][3]) * normFast(vf[20][2]);
      acc[0] = r0;
      acc[1] = r1;
      acc[2] = r2;
      acc[3] = r3;
    }
    ++cyc;
  }
L_01D8:
  {
    {
      float r0 = normFast(acc[0]) + normFast(vf[4][0]) * normFast(vf[0][3]);
      float r1 = normFast(acc[1]) + normFast(vf[4][1]) * normFast(vf[0][3]);
      float r2 = normFast(acc[2]) + normFast(vf[4][2]) * normFast(vf[0][3]);
      float r3 = normFast(acc[3]) + normFast(vf[4][3]) * normFast(vf[0][3]);
      vf[21][0] = r0;
      vf[21][1] = r1;
      vf[21][2] = r2;
      vf[21][3] = r3;
    }
    ++cyc;
  }
L_01E0:
  {
    ++cyc;
  }
L_01E8:
  {
    ++cyc;
  }
L_01F0:
  {
    ++cyc;
  }
L_01F8:
  {
    if (vfReady[13][0] > cyc) { cyc = vfReady[13][0]; viBakReg = 0; } if (vfReady[13][1] > cyc) { cyc = vfReady[13][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[13][0]) * normFast(vf[21][3]);
      float r1 = normFast(vf[13][1]) * normFast(vf[21][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      pushMac(mac, cyc + 4u);
      vf[28][0] = r0;
      vf[28][1] = r1;
    }
    vfReady[28][0] = cyc + 4u; vfReady[28][1] = cyc + 4u;
    ++cyc;
  }
L_0200:
  {
    if (vfReady[14][0] > cyc) { cyc = vfReady[14][0]; viBakReg = 0; } if (vfReady[14][1] > cyc) { cyc = vfReady[14][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[14][0]) * normFast(vf[21][3]);
      float r1 = normFast(vf[14][1]) * normFast(vf[21][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      pushMac(mac, cyc + 4u);
      vf[29][0] = r0;
      vf[29][1] = r1;
    }
    vfReady[29][0] = cyc + 4u; vfReady[29][1] = cyc + 4u;
    ++cyc;
  }
L_0208:
  {
    if (vfReady[15][0] > cyc) { cyc = vfReady[15][0]; viBakReg = 0; } if (vfReady[15][1] > cyc) { cyc = vfReady[15][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[15][0]) * normFast(vf[21][3]);
      float r1 = normFast(vf[15][1]) * normFast(vf[21][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      pushMac(mac, cyc + 4u);
      vf[30][0] = r0;
      vf[30][1] = r1;
    }
    vfReady[30][0] = cyc + 4u; vfReady[30][1] = cyc + 4u;
    ++cyc;
  }
L_0210:
  {
    if (vfReady[16][0] > cyc) { cyc = vfReady[16][0]; viBakReg = 0; } if (vfReady[16][1] > cyc) { cyc = vfReady[16][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[16][0]) * normFast(vf[21][3]);
      float r1 = normFast(vf[16][1]) * normFast(vf[21][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      pushMac(mac, cyc + 4u);
      vf[31][0] = r0;
      vf[31][1] = r1;
    }
    vfReady[31][0] = cyc + 4u; vfReady[31][1] = cyc + 4u;
    ++cyc;
  }
L_0218:
  {
    if (vfReady[21][0] > cyc) { cyc = vfReady[21][0]; viBakReg = 0; } if (vfReady[21][1] > cyc) { cyc = vfReady[21][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; } if (vfReady[28][0] > cyc) { cyc = vfReady[28][0]; viBakReg = 0; } if (vfReady[28][1] > cyc) { cyc = vfReady[28][1]; viBakReg = 0; } if (vfReady[28][3] > cyc) { cyc = vfReady[28][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[28][0]) - normFast(vf[21][0]);
      float r1 = normFast(vf[28][1]) - normFast(vf[21][1]);
      float r3 = normFast(vf[28][3]) - normFast(vf[21][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      r3 = normMac(r3, 1u, mac);
      pushMac(mac, cyc + 4u);
      acc[0] = r0;
      acc[1] = r1;
      acc[3] = r3;
    }
    ++cyc;
  }
L_0220:
  {
    if (vfReady[21][0] > cyc) { cyc = vfReady[21][0]; viBakReg = 0; } if (vfReady[21][1] > cyc) { cyc = vfReady[21][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; } if (vfReady[29][0] > cyc) { cyc = vfReady[29][0]; viBakReg = 0; } if (vfReady[29][1] > cyc) { cyc = vfReady[29][1]; viBakReg = 0; } if (vfReady[29][3] > cyc) { cyc = vfReady[29][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[21][0]) - normFast(vf[29][0]);
      float r1 = normFast(vf[21][1]) - normFast(vf[29][1]);
      float r3 = normFast(vf[21][3]) - normFast(vf[29][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      r3 = normMac(r3, 1u, mac);
      pushMac(mac, cyc + 4u);
      acc[0] = r0;
      acc[1] = r1;
      acc[3] = r3;
    }
    ++cyc;
  }
L_0228:
  {
    if (vfReady[21][0] > cyc) { cyc = vfReady[21][0]; viBakReg = 0; } if (vfReady[21][1] > cyc) { cyc = vfReady[21][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; } if (vfReady[30][0] > cyc) { cyc = vfReady[30][0]; viBakReg = 0; } if (vfReady[30][1] > cyc) { cyc = vfReady[30][1]; viBakReg = 0; } if (vfReady[30][3] > cyc) { cyc = vfReady[30][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[30][0]) - normFast(vf[21][0]);
      float r1 = normFast(vf[30][1]) - normFast(vf[21][1]);
      float r3 = normFast(vf[30][3]) - normFast(vf[21][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      r3 = normMac(r3, 1u, mac);
      pushMac(mac, cyc + 4u);
      acc[0] = r0;
      acc[1] = r1;
      acc[3] = r3;
    }
    ++cyc;
  }
L_0230:
  {
    if (vfReady[21][0] > cyc) { cyc = vfReady[21][0]; viBakReg = 0; } if (vfReady[21][1] > cyc) { cyc = vfReady[21][1]; viBakReg = 0; } if (vfReady[21][3] > cyc) { cyc = vfReady[21][3]; viBakReg = 0; } if (vfReady[31][0] > cyc) { cyc = vfReady[31][0]; viBakReg = 0; } if (vfReady[31][1] > cyc) { cyc = vfReady[31][1]; viBakReg = 0; } if (vfReady[31][3] > cyc) { cyc = vfReady[31][3]; viBakReg = 0; }
    {
      float r0 = normFast(vf[21][0]) - normFast(vf[31][0]);
      float r1 = normFast(vf[21][1]) - normFast(vf[31][1]);
      float r3 = normFast(vf[21][3]) - normFast(vf[31][3]);
      uint32_t mac = 0u;
      r0 = normMac(r0, 8u, mac);
      r1 = normMac(r1, 4u, mac);
      r3 = normMac(r3, 1u, mac);
      pushMac(mac, cyc + 4u);
      acc[0] = r0;
      acc[1] = r1;
      acc[3] = r3;
    }
    ++cyc;
  }
L_0238:
  {
    commitMac(cyc);
    vi[9] = (int32_t)(int16_t)(macReg & (uint32_t)(uint16_t)vi[9]);
    ++cyc;
  }
L_0240:
  {
    commitMac(cyc);
    vi[9] = (int32_t)(int16_t)(macReg & (uint32_t)(uint16_t)vi[9]);
    ++cyc;
  }
L_0248:
  {
    commitMac(cyc);
    vi[11] = (int32_t)(int16_t)(macReg & (uint32_t)(uint16_t)vi[13]);
    ++cyc;
  }
L_0250:
  {
    commitMac(cyc);
    vi[12] = (int32_t)(int16_t)(macReg & (uint32_t)(uint16_t)vi[13]);
    ++cyc;
  }
L_0258:
  {
    vi[12] = (int32_t)(int16_t)((vi[12] + vi[12]) & 0xFFFF);
    ++cyc;
  }
L_0260:
  {
    vi[12] = (int32_t)(int16_t)((vi[12] + vi[12]) & 0xFFFF);
    ++cyc;
  }
L_0268:
  {
    vi[12] = (int32_t)(int16_t)((vi[12] + vi[12]) & 0xFFFF);
    ++cyc;
  }
L_0270:
  {
    vi[12] = (int32_t)(int16_t)((vi[12] + vi[12]) & 0xFFFF);
    ++cyc;
  }
L_0278:
  {
    vi[10] = vi[10] | vi[11];
    ++cyc;
  }
L_0280:
  {
    int32_t oldVi = vi[10];
    vi[10] = vi[10] | vi[12];
    viBakReg = 10; viBakVal = oldVi;
    ++cyc;
  }
L_0288:
  {
    if ((int16_t)readBranchVi(3) != (int16_t)readBranchVi(2)) { branchPending = true; branchDelay = 1; branchTarget = 0x01A0u; }
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_0290:
  {
    viBakReg = 0;
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_0298:
  {
    if ((int16_t)readBranchVi(14) != (int16_t)readBranchVi(10)) { branchPending = true; branchDelay = 1; branchTarget = 0x02C0u; }
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_02A0:
  {
    int32_t oldVi = vi[1];
    vi[1] = (int32_t)(int16_t)((vi[0] + 0) & 0xFFFF);
    viBakReg = 1; viBakVal = oldVi;
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_02A8:
  {
    if ((int16_t)readBranchVi(13) == (int16_t)readBranchVi(9)) { branchPending = true; branchDelay = 1; branchTarget = 0x02C0u; }
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_02B0:
  {
    int32_t oldVi = vi[1];
    vi[1] = (int32_t)(int16_t)((vi[0] + 1) & 0xFFFF);
    viBakReg = 1; viBakVal = oldVi;
    ++cyc;
    if (branchPending) { if (branchDelay > 0) { --branchDelay; } else { pc = branchTarget; branchPending = false; goto branch_dispatch; } }
  }
L_02B8:
  {
    vi[1] = (int32_t)(int16_t)((vi[0] + 2) & 0xFFFF);
    ++cyc;
  }
L_02C0:
  {
    ++cyc;
    ebit = true;
  }
L_02C8:
  {
    ++cyc;
    bool wasEbit = ebit;
    if (wasEbit) { pc = branchPending && branchDelay == 0 ? branchTarget : 0x02D0u; goto done; }
  }
done:
  flushXgkick();
  if (qPending) { q = qVal; }
  if (pPending) { p = pVal; }
  commitMac(0xFFFFFFFFu);
  vf[0][0] = 0.0f; vf[0][1] = 0.0f; vf[0][2] = 0.0f; vf[0][3] = 1.0f;
  vi[0] = 0;
  st.q = q; st.p = p; st.i = ireg; st.mac = macReg; st.status = statusReg;
  st.pc = pc; st.ebit = false; st.branchPending = false;
  st.cycles += cyc;
  return true;
}
static bool edoVu1NativeExecute(uint64_t codeHash, VU1State &st, uint8_t *vuData, uint32_t dataSize,
                                GS &gs, PS2Memory *memory, uint64_t *outGifHash, uint64_t *outGifBytes, bool replaySink) {
  switch (codeHash) {
  case 0x03CB84BF2160F87Aull:
    return run_prog_0_03cb84bf2160f87a(st, vuData, dataSize, gs, memory, outGifHash, outGifBytes, replaySink);
  default: return false;
  }
}

struct EdoVu1NativeAutoRegister {
  EdoVu1NativeAutoRegister() {
    const char *dis = std::getenv("EDO_DISABLE_VU1_NATIVE");
    if (!dis || !*dis || *dis == '0') ps2_vu1_register_native_executor(&edoVu1NativeExecute);
  }
} g_edoVu1NativeAutoRegister;
} // namespace
