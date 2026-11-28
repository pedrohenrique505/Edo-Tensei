#include "battle_debugger.h"

#ifdef EDO_HAS_PARALLEL_GS
#include "edo_parallel_gs.h"
#endif
#include "ps2_recompiled_functions.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "imgui.h"
#include "raylib.h"
#endif

#ifdef EDO_HAS_OVL_BTL
extern void ovl_btl_FUN_006e95f0_0x6e95f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void ovl_btl_FUN_006e99f0_0x6e99f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
#endif

namespace edo_debug
{

const char *categoryName(Category cat)
{
    switch (cat)
    {
    case Category::Camera:
        return "CAMERA";
    case Category::Math:
        return "MATH";
    case Category::Matrix:
        return "MATRIX";
    case Category::Collision:
        return "COLLISION";
    case Category::General:
        return "GENERAL";
    }
    return "?";
}

const char *severityName(Severity sev)
{
    switch (sev)
    {
    case Severity::Info:
        return "INFO";
    case Severity::Warning:
        return "WARN";
    case Severity::Error:
        return "ERROR";
    case Severity::Critical:
        return "CRIT";
    }
    return "?";
}

namespace
{
bool envFlagEnabled(const char *name, bool defaultVal = false)
{
    const char *v = std::getenv(name);
    if (!v || !*v)
        return defaultVal;
    return v[0] != '0';
}

uint64_t envU64(const char *name, uint64_t defaultVal = 0)
{
    const char *v = std::getenv(name);
    if (!v || !*v)
        return defaultVal;
    return std::strtoull(v, nullptr, 10);
}

uint64_t makeDedupKey(Category cat, uint32_t funcAddr, uint32_t callerRa)
{
    return (static_cast<uint64_t>(cat) << 56) ^
           (static_cast<uint64_t>(funcAddr) << 24) ^
           static_cast<uint64_t>(callerRa);
}

std::string formatVarArgs(const char *fmt, va_list args)
{
    char buf[512];
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    return std::string(buf);
}

std::string jsonEscape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                char esc[8];
                std::snprintf(esc, sizeof(esc), "\\u%04x", c);
                out += esc;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

bool doubleDiverges(double guest, double host, double absTol = 1e-4, double relTol = 1e-3)
{
    if (std::isnan(guest) != std::isnan(host))
        return true;
    if (std::isinf(guest) != std::isinf(host))
        return true;
    if (std::isnan(guest) && std::isnan(host))
        return false;
    if (std::isinf(guest) && std::isinf(host))
        return std::signbit(guest) != std::signbit(host);
    const double diff = std::fabs(guest - host);
    const double scale = std::max(1.0, std::max(std::fabs(guest), std::fabs(host)));
    return diff > absTol && diff > relTol * scale;
}

bool floatDiverges(float guest, float host, float absTol = 1e-3f, float relTol = 1e-2f)
{
    if (std::isnan(guest) != std::isnan(host))
        return true;
    if (std::isinf(guest) != std::isinf(host))
        return true;
    if (std::isnan(guest) && std::isnan(host))
        return false;
    if (std::isinf(guest) && std::isinf(host))
        return std::signbit(guest) != std::signbit(host);
    const float diff = std::fabs(guest - host);
    const float scale = std::max(1.0f, std::max(std::fabs(guest), std::fabs(host)));
    return diff > absTol && diff > relTol * scale;
}

bool isBtlAddress(uint32_t addr)
{
    return addr >= 0x006C6D00u && addr < 0x00A00000u;
}

struct HookFrame
{
    uint32_t funcAddr = 0;
    const char *funcName = nullptr;
};

constexpr size_t kMaxHookStack = 16;
thread_local HookFrame t_hookStack[kMaxHookStack]{};
thread_local size_t t_hookDepth = 0;

struct HookScope
{
    bool pushed = false;
    HookScope(bool active, uint32_t funcAddr, const char *funcName)
    {
        if (active && t_hookDepth < kMaxHookStack)
        {
            t_hookStack[t_hookDepth++] = HookFrame{funcAddr, funcName};
            pushed = true;
        }
    }
    ~HookScope()
    {
        if (pushed && t_hookDepth > 0)
            --t_hookDepth;
    }
};

std::string formatActiveCallstack()
{
    if (t_hookDepth == 0)
        return {};
    std::string out;
    for (size_t i = 0; i < t_hookDepth; ++i)
    {
        if (i > 0)
            out += " -> ";
        if (t_hookStack[i].funcName && *t_hookStack[i].funcName)
        {
            out += t_hookStack[i].funcName;
        }
        else
        {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "0x%08X", t_hookStack[i].funcAddr);
            out += buf;
        }
    }
    return out;
}

bool didReturnNormally(const R5900Context *ctx, uint32_t expectedRa)
{
    return ctx && ctx->pc == expectedRa;
}

// ---------------------------------------------------------------------------
// Core & Math Hooks (Main ELF)
// ---------------------------------------------------------------------------

void hookRenderCamera_0010e430(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x0010E430u;
    const uint32_t renderCam = check ? getRegU32(ctx, 4) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x0010E430u, "FUN_0010e430");

    FUN_0010e430_0x10e430(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra))
        {
            dbg.countPreemptedSkip();
            return;
        }
        float vp[16]{};
        if (const uint8_t *p = getConstMemPtr(rdram, renderCam + 0xC0u))
            std::memcpy(vp, p, sizeof(vp));
        const bool bad = isBadMat4(vp) || isZeroMat4(vp);
        dbg.updateViewProjMatrix(vp, !bad);
        if (bad)
        {
            dbg.recordAnomaly(
                Category::Matrix, Severity::Critical, 0x0010E430u, ra, "FUN_0010e430(ViewProj)",
                "renderCam=0x%08X vp_bad=%d vp_zero=%d m0=(%.4g,%.4g,%.4g,%.4g) m3=(%.4g,%.4g,%.4g,%.4g)",
                renderCam, isBadMat4(vp) ? 1 : 0, isZeroMat4(vp) ? 1 : 0,
                vp[0], vp[1], vp[2], vp[3], vp[12], vp[13], vp[14], vp[15]);
        }
    }
}

void hookCameraLookAt_0019f990(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x0019F990u;
    HookScope scope(check, 0x0019F990u, "CameraLookAt");
    if (check)
    {
        const uint32_t a0 = getRegU32(ctx, 4);
        const uint32_t a1 = getRegU32(ctx, 5);
        const uint32_t a2 = getRegU32(ctx, 6);
        const uint32_t ra = getRegU32(ctx, 31);
        float pos[4]{}, tgt[4]{};
        if (const uint8_t *p = getConstMemPtr(rdram, a1))
            std::memcpy(pos, p, 16);
        if (const uint8_t *t = getConstMemPtr(rdram, a2))
            std::memcpy(tgt, t, 16);
        const float dx = tgt[0] - pos[0];
        const float dy = tgt[1] - pos[1];
        const float dz = tgt[2] - pos[2];
        const float d2 = dx * dx + dy * dy + dz * dz;

        CameraSnapshot snap;
        snap.camObjAddr = a0;
        snap.lookAtCallerRa = ra;
        std::memcpy(snap.pos, pos, sizeof(pos));
        std::memcpy(snap.tgt, tgt, sizeof(tgt));
        snap.distSq = d2;

        const bool badPos = isBadVec3(pos);
        const bool badTgt = isBadVec3(tgt);
        const bool badDist = isBadFloat(d2) || d2 < 1e-6f;
        if (badPos || badTgt || badDist)
        {
            snap.valid = false;
            snap.reason = badPos ? "bad_pos" : (badTgt ? "bad_tgt" : "degenerate_dist");
            dbg.recordAnomaly(
                Category::Camera, Severity::Critical, 0x0019F990u, ra, "FUN_0019f990(CameraLookAt)",
                "a0=0x%08X pos=(%.4g[0x%08X],%.4g,%.4g) tgt=(%.4g[0x%08X],%.4g,%.4g) d2=%.4g",
                a0, pos[0], floatBits(pos[0]), pos[1], pos[2],
                tgt[0], floatBits(tgt[0]), tgt[1], tgt[2], d2);
        }
        dbg.updateCameraSnapshot(snap);
    }
    FUN_0019f990_0x19f990(rdram, ctx, runtime);
}

void hookRotMatrixZ_00153170(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x00153170u;
    const uint32_t a0 = check ? getRegU32(ctx, 4) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    const float theta = check ? ctx->f[12] : 0.0f;
    HookScope scope(check, 0x00153170u, "sceVu0RotMatrixZ");

    FUN_00153170_0x153170(rdram, ctx, runtime);

    if (check && isBtlAddress(ra))
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        float m[16]{};
        if (const uint8_t *p = getConstMemPtr(rdram, a0))
            std::memcpy(m, p, 64);
        if (isBadFloat(theta, 1e6f) || isBadMat4(m))
        {
            dbg.recordAnomaly(
                Category::Matrix, Severity::Error, 0x00153170u, ra, "sceVu0RotMatrixZ",
                "theta=%.6g[0x%08X] m0=(%.4g,%.4g,%.4g,%.4g) m1=(%.4g,%.4g,%.4g,%.4g)",
                theta, floatBits(theta), m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        }
    }
}

void hookApplyMatrix_00152da8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x00152DA8u;
    const uint32_t a0 = check ? getRegU32(ctx, 4) : 0;
    const uint32_t a1 = check ? getRegU32(ctx, 5) : 0;
    const uint32_t a2 = check ? getRegU32(ctx, 6) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00152DA8u, "sceVu0ApplyMatrix");

    FUN_00152da8_0x152da8(rdram, ctx, runtime);

    if (check && isBtlAddress(ra))
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        float out[4]{}, in[4]{}, m[16]{};
        if (const uint8_t *p = getConstMemPtr(rdram, a0))
            std::memcpy(out, p, 16);
        if (isBadVec3(out))
        {
            if (const uint8_t *p = getConstMemPtr(rdram, a2))
                std::memcpy(in, p, 16);
            if (const uint8_t *p = getConstMemPtr(rdram, a1))
                std::memcpy(m, p, 64);
            dbg.recordAnomaly(
                Category::Matrix, Severity::Error, 0x00152DA8u, ra, "sceVu0ApplyMatrix",
                "in=(%.4g,%.4g,%.4g,%.4g) out=(%.4g[0x%08X],%.4g,%.4g) matBad=%d",
                in[0], in[1], in[2], in[3],
                out[0], floatBits(out[0]), out[1], out[2],
                isBadMat4(m) ? 1 : 0);
        }
    }
}

void hookAtan2_00170208(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00170208u;
    const uint64_t rawY = check ? GPR_U64(ctx, 4) : 0;
    const uint64_t rawX = check ? GPR_U64(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00170208u, "atan2");

    FUN_00170208_0x170208(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double y = 0.0, x = 0.0, guest = 0.0;
        std::memcpy(&y, &rawY, 8);
        std::memcpy(&x, &rawX, 8);
        std::memcpy(&guest, &rawRes, 8);
        const double host = std::atan2(y, x);
        const bool mismatch = doubleDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00170208u, ra, "atan2(double)",
                "y=%.6g[0x%016llX] x=%.6g[0x%016llX] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                y, static_cast<unsigned long long>(rawY),
                x, static_cast<unsigned long long>(rawX),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookAtan_0016ee78(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x0016EE78u;
    const uint64_t rawX = check ? GPR_U64(ctx, 4) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x0016EE78u, "atan");

    FUN_0016ee78_0x16ee78(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double x = 0.0, guest = 0.0;
        std::memcpy(&x, &rawX, 8);
        std::memcpy(&guest, &rawRes, 8);
        const double host = std::atan(x);
        const bool mismatch = doubleDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x0016EE78u, ra, "atan(double)",
                "x=%.6g[0x%016llX] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                x, static_cast<unsigned long long>(rawX),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookDivdf3_00172888(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00172888u;
    const uint64_t rawA = check ? GPR_U64(ctx, 4) : 0;
    const uint64_t rawB = check ? GPR_U64(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00172888u, "__divdf3");

    FUN_00172888_0x172888(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double a = 0.0, b = 0.0, guest = 0.0;
        std::memcpy(&a, &rawA, 8);
        std::memcpy(&b, &rawB, 8);
        std::memcpy(&guest, &rawRes, 8);
        const double host = a / b;
        const bool mismatch = doubleDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00172888u, ra, "__divdf3",
                "a=%.6g[0x%016llX] b=%.6g[0x%016llX] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                a, static_cast<unsigned long long>(rawA),
                b, static_cast<unsigned long long>(rawB),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookMuldf3_00172600(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00172600u;
    const uint64_t rawA = check ? GPR_U64(ctx, 4) : 0;
    const uint64_t rawB = check ? GPR_U64(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00172600u, "__muldf3");

    FUN_00172600_0x172600(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double a = 0.0, b = 0.0, guest = 0.0;
        std::memcpy(&a, &rawA, 8);
        std::memcpy(&b, &rawB, 8);
        std::memcpy(&guest, &rawRes, 8);
        const double host = a * b;
        const bool mismatch = doubleDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00172600u, ra, "__muldf3",
                "a=%.6g[0x%016llX] b=%.6g[0x%016llX] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                a, static_cast<unsigned long long>(rawA),
                b, static_cast<unsigned long long>(rawB),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookAdddf3_00172540(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00172540u;
    const uint64_t rawA = check ? GPR_U64(ctx, 4) : 0;
    const uint64_t rawB = check ? GPR_U64(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00172540u, "__adddf3");

    FUN_00172540_0x172540(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double a = 0.0, b = 0.0, guest = 0.0;
        std::memcpy(&a, &rawA, 8);
        std::memcpy(&b, &rawB, 8);
        std::memcpy(&guest, &rawRes, 8);
        const double host = a + b;
        const bool mismatch = doubleDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00172540u, ra, "__adddf3",
                "a=%.6g[0x%016llX] b=%.6g[0x%016llX] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                a, static_cast<unsigned long long>(rawA),
                b, static_cast<unsigned long long>(rawB),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookSubdf3_00172598(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00172598u;
    const uint64_t rawA = check ? GPR_U64(ctx, 4) : 0;
    const uint64_t rawB = check ? GPR_U64(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00172598u, "__subdf3");

    FUN_00172598_0x172598(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double a = 0.0, b = 0.0, guest = 0.0;
        std::memcpy(&a, &rawA, 8);
        std::memcpy(&b, &rawB, 8);
        std::memcpy(&guest, &rawRes, 8);
        const double host = a - b;
        const bool mismatch = doubleDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00172598u, ra, "__subdf3",
                "a=%.6g[0x%016llX] b=%.6g[0x%016llX] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                a, static_cast<unsigned long long>(rawA),
                b, static_cast<unsigned long long>(rawB),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookSinf_001700a8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x001700A8u;
    const float x = check ? ctx->f[12] : 0.0f;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x001700A8u, "sinf");

    FUN_001700a8_0x1700a8(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float guest = ctx->f[0];
        const float host = std::sin(x);
        const bool mismatch = floatDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Error, 0x001700A8u, ra, "sinf",
                "x=%.6g[0x%08X] -> guest=%.6g[0x%08X] host=%.6g[0x%08X]",
                x, floatBits(x), guest, floatBits(guest), host, floatBits(host));
        }
    }
}

void hookTanf_00170190(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00170190u;
    const float x = check ? ctx->f[12] : 0.0f;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00170190u, "tanf");

    FUN_00170190_0x170190(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float guest = ctx->f[0];
        const float host = std::tan(x);
        const bool mismatch = floatDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Error, 0x00170190u, ra, "tanf",
                "x=%.6g[0x%08X] -> guest=%.6g[0x%08X] host=%.6g[0x%08X]",
                x, floatBits(x), guest, floatBits(guest), host, floatBits(host));
        }
    }
}

void hookAtanf_0016faa8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x0016FAA8u;
    const float x = check ? ctx->f[12] : 0.0f;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x0016FAA8u, "atanf");

    FUN_0016faa8_0x16faa8(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float guest = ctx->f[0];
        const float host = std::atan(x);
        const bool mismatch = floatDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Error, 0x0016FAA8u, ra, "atanf",
                "x=%.6g[0x%08X] -> guest=%.6g[0x%08X] host=%.6g[0x%08X]",
                x, floatBits(x), guest, floatBits(guest), host, floatBits(host));
        }
    }
}

void hookAtan2f_00170280(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00170280u;
    const float y = check ? ctx->f[12] : 0.0f;
    const float x = check ? ctx->f[13] : 0.0f;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00170280u, "atan2f");

    FUN_00170280_0x170280(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float guest = ctx->f[0];
        const float host = std::atan2(y, x);
        const bool mismatch = floatDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Error, 0x00170280u, ra, "atan2f",
                "y=%.6g[0x%08X] x=%.6g[0x%08X] -> guest=%.6g[0x%08X] host=%.6g[0x%08X]",
                y, floatBits(y), x, floatBits(x),
                guest, floatBits(guest), host, floatBits(host));
        }
    }
}

void hookCosf_0016fd78(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x0016FD78u;
    const float x = check ? ctx->f[12] : 0.0f;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x0016FD78u, "cosf");

    FUN_0016fd78_0x16fd78(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float guest = ctx->f[0];
        const float host = std::cos(x);
        const bool mismatch = floatDiverges(guest, host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Error, 0x0016FD78u, ra, "cosf",
                "x=%.6g[0x%08X] -> guest=%.6g[0x%08X] host=%.6g[0x%08X]",
                x, floatBits(x), guest, floatBits(guest), host, floatBits(host));
        }
    }
}

void hookMuldi3_001702b0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x001702B0u;
    const uint64_t a = check ? GPR_U64(ctx, 4) : 0;
    const uint64_t b = check ? GPR_U64(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x001702B0u, "__muldi3");

    FUN_001702b0_0x1702b0(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t guest = GPR_U64(ctx, 2);
        const uint64_t host = a * b;
        const bool mismatch = (guest != host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x001702B0u, ra, "__muldi3",
                "a=0x%016llX b=0x%016llX -> guest=0x%016llX host=0x%016llX",
                static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                static_cast<unsigned long long>(guest), static_cast<unsigned long long>(host));
        }
    }
}

void hookDivdi3_00170328(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00170328u;
    const int64_t a = check ? static_cast<int64_t>(GPR_U64(ctx, 4)) : 0;
    const int64_t b = check ? static_cast<int64_t>(GPR_U64(ctx, 5)) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00170328u, "__divdi3");

    FUN_00170328_0x170328(rdram, ctx, runtime);

    if (check && b != 0)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const int64_t guest = static_cast<int64_t>(GPR_U64(ctx, 2));
        const int64_t host = a / b;
        const bool mismatch = (guest != host);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00170328u, ra, "__divdi3",
                "a=%lld[0x%016llX] b=%lld[0x%016llX] -> guest=%lld[0x%016llX] host=%lld[0x%016llX]",
                static_cast<long long>(a), static_cast<unsigned long long>(a),
                static_cast<long long>(b), static_cast<unsigned long long>(b),
                static_cast<long long>(guest), static_cast<unsigned long long>(guest),
                static_cast<long long>(host), static_cast<unsigned long long>(host));
        }
    }
}

void hookExtendsfdf2_00172108(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00172108u;
    const float f = check ? ctx->f[12] : 0.0f;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00172108u, "__extendsfdf2");

    FUN_00172108_0x172108(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const uint64_t rawRes = GPR_U64(ctx, 2);
        double guest = 0.0;
        std::memcpy(&guest, &rawRes, 8);
        const double host = static_cast<double>(f);
        const bool mismatch = doubleDiverges(guest, host, 1e-6, 1e-5);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00172108u, ra, "__extendsfdf2",
                "f=%.6g[0x%08X] -> guest=%.6g[0x%016llX] host=%.6g[0x%016llX]",
                f, floatBits(f),
                guest, static_cast<unsigned long long>(rawRes),
                host, static_cast<unsigned long long>(doubleBits(host)));
            if (dbg.isHostMathEnabled())
            {
                SET_GPR_U64(ctx, 2, doubleBits(host));
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookTruncdfsf2_00172cc0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && dbg.isMathCheckEnabled() &&
                       ctx->pc == 0x00172CC0u;
    const uint64_t rawD = check ? GPR_U64(ctx, 4) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00172CC0u, "__truncdfsf2");

    FUN_00172cc0_0x172cc0(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        double d = 0.0;
        std::memcpy(&d, &rawD, 8);
        const float guest = ctx->f[0];
        const float host = static_cast<float>(d);
        const bool mismatch = floatDiverges(guest, host, 1e-4f, 1e-3f);
        dbg.countMathCheck(mismatch);
        if (mismatch)
        {
            dbg.recordAnomaly(
                Category::Math, Severity::Critical, 0x00172CC0u, ra, "__truncdfsf2",
                "d=%.6g[0x%016llX] -> guest=%.6g[0x%08X] host=%.6g[0x%08X]",
                d, static_cast<unsigned long long>(rawD),
                guest, floatBits(guest), host, floatBits(host));
            if (dbg.isHostMathEnabled())
            {
                ctx->f[0] = host;
                dbg.countHostMathOverride();
            }
        }
    }
}

void hookDist2D_001814a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x001814A0u;
    const uint32_t p1Addr = check ? getRegU32(ctx, 4) : 0;
    const uint32_t p2Addr = check ? getRegU32(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x001814A0u, "dist2D_XY");

    FUN_001814a0_0x1814a0(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float d = ctx->f[0];
        if (isBadFloat(d))
        {
            float p1[4]{}, p2[4]{};
            if (const uint8_t *p = getConstMemPtr(rdram, p1Addr)) std::memcpy(p1, p, 16);
            if (const uint8_t *p = getConstMemPtr(rdram, p2Addr)) std::memcpy(p2, p, 16);
            dbg.recordAnomaly(
                Category::Collision, Severity::Critical, 0x001814A0u, ra, "dist2D_XY",
                "p1=(%.3g,%.3g,%.3g) p2=(%.3g,%.3g,%.3g) -> d=%.4g[0x%08X]",
                p1[0], p1[1], p1[2], p2[0], p2[1], p2[2], d, floatBits(d));
        }
    }
}

void hookDist3D_00181510(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x00181510u;
    const uint32_t p1Addr = check ? getRegU32(ctx, 4) : 0;
    const uint32_t p2Addr = check ? getRegU32(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00181510u, "dist3D_XYZ");

    FUN_00181510_0x181510(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        const float d = ctx->f[0];
        if (isBadFloat(d))
        {
            float p1[4]{}, p2[4]{};
            if (const uint8_t *p = getConstMemPtr(rdram, p1Addr)) std::memcpy(p1, p, 16);
            if (const uint8_t *p = getConstMemPtr(rdram, p2Addr)) std::memcpy(p2, p, 16);
            dbg.recordAnomaly(
                Category::Collision, Severity::Critical, 0x00181510u, ra, "dist3D_XYZ",
                "p1=(%.3g,%.3g,%.3g) p2=(%.3g,%.3g,%.3g) -> d=%.4g[0x%08X]",
                p1[0], p1[1], p1[2], p2[0], p2[1], p2[2], d, floatBits(d));
        }
    }
}

void hookQuatToMat_00181e80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x00181E80u;
    const uint32_t mAddr = check ? getRegU32(ctx, 4) : 0;
    const uint32_t qAddr = check ? getRegU32(ctx, 5) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00181E80u, "quatToMat");

    FUN_00181e80_0x181e80(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        float m[16]{};
        if (const uint8_t *p = getConstMemPtr(rdram, mAddr)) std::memcpy(m, p, 64);
        if (isBadMat4(m))
        {
            float q[4]{};
            if (const uint8_t *p = getConstMemPtr(rdram, qAddr)) std::memcpy(q, p, 16);
            dbg.recordAnomaly(
                Category::Matrix, Severity::Error, 0x00181E80u, ra, "quatToMat",
                "q=(%.4g,%.4g,%.4g,%.4g) -> m0=(%.4g,%.4g,%.4g)",
                q[0], q[1], q[2], q[3], m[0], m[1], m[2]);
        }
    }
}

void hookMatToQuat_00181fc0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && dbg.isBtlActive() && ctx->pc == 0x00181FC0u;
    const uint32_t qAddr = check ? getRegU32(ctx, 4) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x00181FC0u, "matToQuat");

    FUN_00181fc0_0x181fc0(rdram, ctx, runtime);

    if (check)
    {
        if (!didReturnNormally(ctx, ra)) { dbg.countPreemptedSkip(); return; }
        float q[4]{};
        if (const uint8_t *p = getConstMemPtr(rdram, qAddr)) std::memcpy(q, p, 16);
        if (isBadVec3(q) || isBadFloat(q[3]))
        {
            dbg.recordAnomaly(
                Category::Matrix, Severity::Error, 0x00181FC0u, ra, "matToQuat",
                "q=(%.4g[0x%08X],%.4g,%.4g,%.4g)",
                q[0], floatBits(q[0]), q[1], q[2], q[3]);
        }
    }
}

// ---------------------------------------------------------------------------
// BTL Overlay Camera Hooks
// ---------------------------------------------------------------------------
#ifdef EDO_HAS_OVL_BTL
void hookBtlCameraUpdate_006e95f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool isEntry = (ctx->pc == 0x006E95F0u);
    const uint32_t s2 = isEntry ? getRegU32(ctx, 4) : 0;
    const uint32_t ra = isEntry ? getRegU32(ctx, 31) : 0;

    // Count battleFrame 1:1 on the primary battle camera (the one holding P1/P2 pointers at +0x20/+0x24).
    bool isPrimaryCam = false;
    if (isEntry && s2 != 0u)
    {
        if (const uint8_t *p = getConstMemPtr(rdram, s2))
        {
            uint32_t p1 = 0, p2 = 0;
            std::memcpy(&p1, p + 0x20, 4);
            std::memcpy(&p2, p + 0x24, 4);
            isPrimaryCam = (p1 != 0u || p2 != 0u);
        }
    }
    if (isPrimaryCam)
    {
        dbg.onBattleFrame(runtime);
    }

    const bool check = isEntry && dbg.isEnabled();
    HookScope scope(check, 0x006E95F0u, "ovl_btl_cam_update");
    float beforePos[3]{}, beforeTgt[3]{};
    if (check)
    {
        if (const uint8_t *p = getConstMemPtr(rdram, s2))
        {
            std::memcpy(beforePos, p + 0x30, 12);
            std::memcpy(beforeTgt, p + 0x80, 12);
        }
    }

    ovl_btl_FUN_006e95f0_0x6e95f0(rdram, ctx, runtime);

    if (check)
    {
        if (const uint8_t *p = getConstMemPtr(rdram, s2))
        {
            CameraSnapshot snap;
            snap.camObjAddr = s2;
            snap.lookAtCallerRa = ra;
            std::memcpy(snap.pos, p + 0x30, 16);
            std::memcpy(snap.tgt, p + 0x80, 16);
            std::memcpy(snap.extra90, p + 0x90, 16);
            std::memcpy(snap.shake, p + 0x100, 16);
            const float dx = snap.tgt[0] - snap.pos[0];
            const float dy = snap.tgt[1] - snap.pos[1];
            const float dz = snap.tgt[2] - snap.pos[2];
            snap.distSq = dx * dx + dy * dy + dz * dz;

            const bool wasBad = isBadVec3(beforePos) || isBadVec3(beforeTgt);
            const bool nowBad = isBadVec3(snap.pos) || isBadVec3(snap.tgt) || isBadFloat(snap.distSq);
            snap.valid = !nowBad;
            if (nowBad)
                snap.reason = "corrupt_after_update";

            if (!wasBad && nowBad)
            {
                dbg.recordAnomaly(
                    Category::Camera, Severity::Critical, 0x006E95F0u, ra, "ovl_btl_cam_update",
                    "TRANSITION s2=0x%08X pos:(%.3f,%.3f,%.3f)->(%.4g[0x%08X],%.3f,%.3f) "
                    "tgt:(%.3f,%.3f,%.3f)->(%.4g[0x%08X],%.3f,%.3f)",
                    s2, beforePos[0], beforePos[1], beforePos[2],
                    snap.pos[0], floatBits(snap.pos[0]), snap.pos[1], snap.pos[2],
                    beforeTgt[0], beforeTgt[1], beforeTgt[2],
                    snap.tgt[0], floatBits(snap.tgt[0]), snap.tgt[1], snap.tgt[2]);
            }
            else if (dbg.isTraceCamera())
            {
                dbg.recordTrace(
                    Category::Camera, 0x006E95F0u, ra,
                    "pos=(%.2f,%.2f,%.2f) tgt=(%.2f,%.2f,%.2f) sh=(%.2f,%.2f,%.2f)",
                    snap.pos[0], snap.pos[1], snap.pos[2],
                    snap.tgt[0], snap.tgt[1], snap.tgt[2],
                    snap.shake[0], snap.shake[1], snap.shake[2]);
            }
            dbg.updateCameraSnapshot(snap);

            // Inspect P1 (s2+0x20) and P2 (s2+0x24) fighter structs every battle frame.
            uint32_t fighterPtrs[2]{};
            std::memcpy(&fighterPtrs[0], p + 0x20, 4);
            std::memcpy(&fighterPtrs[1], p + 0x24, 4);
            FighterSnapshot fighters[2]{};
            for (int i = 0; i < 2; ++i)
            {
                const uint32_t faddr = fighterPtrs[i];
                if (faddr == 0u)
                    continue;
                const uint8_t *fp = getConstMemPtr(rdram, faddr);
                if (!fp)
                    continue;
                fighters[i].present = true;
                fighters[i].addr = faddr;
                std::memcpy(&fighters[i].altPosFlag, fp + 0x9F0, 2);
                const uint32_t posOff = (fighters[i].altPosFlag == 0) ? 0x30u : 0x2C0u;
                std::memcpy(fighters[i].pos, fp + posOff, 16);
                std::memcpy(&fighters[i].scaleE4, fp + 0xE4, 4);
                std::memcpy(&fighters[i].scaleE8, fp + 0xE8, 4);
                std::memcpy(&fighters[i].scale2F0, fp + 0x2F0, 4);
            }
            if (fighters[0].present || fighters[1].present)
            {
                dbg.updateFightersSnapshot(s2, fighters);
                dbg.maybeAutoSnapshot(rdram);
            }
        }
    }
}

void hookBtlCameraShake_006e99f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &dbg = BattleDebugger::instance();
    const bool check = dbg.isEnabled() && ctx->pc == 0x006E99F0u;
    const uint32_t s0 = check ? getRegU32(ctx, 4) : 0;
    const uint32_t ra = check ? getRegU32(ctx, 31) : 0;
    HookScope scope(check, 0x006E99F0u, "ovl_btl_cam_apply_shake");
    float b30[3]{}, b80[3]{};
    if (check)
    {
        if (const uint8_t *p = getConstMemPtr(rdram, s0))
        {
            std::memcpy(b30, p + 0x30, 12);
            std::memcpy(b80, p + 0x80, 12);
        }
    }

    ovl_btl_FUN_006e99f0_0x6e99f0(rdram, ctx, runtime);

    if (check)
    {
        if (const uint8_t *p = getConstMemPtr(rdram, s0))
        {
            float a30[3]{}, a80[3]{}, sh[4]{};
            std::memcpy(a30, p + 0x30, 12);
            std::memcpy(a80, p + 0x80, 12);
            std::memcpy(sh, p + 0x100, 16);
            const bool wasBad = isBadVec3(b30) || isBadVec3(b80);
            const bool nowBad = isBadVec3(a30) || isBadVec3(a80);
            if (!wasBad && nowBad)
            {
                dbg.recordAnomaly(
                    Category::Camera, Severity::Critical, 0x006E99F0u, ra, "ovl_btl_cam_apply_shake",
                    "TRANSITION s0=0x%08X b30=(%.3f,%.3f,%.3f)->a30=(%.4g[0x%08X],%.3f,%.3f) "
                    "b80=(%.3f,%.3f,%.3f)->a80=(%.4g[0x%08X],%.3f,%.3f) sh=(%.4g,%.4g,%.4g,%.4g)",
                    s0, b30[0], b30[1], b30[2], a30[0], floatBits(a30[0]), a30[1], a30[2],
                    b80[0], b80[1], b80[2], a80[0], floatBits(a80[0]), a80[1], a80[2],
                    sh[0], sh[1], sh[2], sh[3]);
            }
        }
    }
}
#endif
} // namespace

BattleDebugger &BattleDebugger::instance()
{
    static BattleDebugger inst;
    return inst;
}

BattleDebugger::~BattleDebugger()
{
    if (m_autoDumpOnExit && !m_dumpPath.empty())
    {
        dumpReport(m_dumpPath);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_jsonlFile)
    {
        std::fclose(m_jsonlFile);
        m_jsonlFile = nullptr;
    }
}

void BattleDebugger::initFromEnv()
{
    const bool enabled = envFlagEnabled("EDO_BATTLE_DEBUG", false);
    m_enabled.store(enabled, std::memory_order_relaxed);
    m_breakOnAnomaly.store(envFlagEnabled("EDO_BATTLE_BREAK", false), std::memory_order_relaxed);
    m_mathCheckEnabled.store(envFlagEnabled("EDO_BATTLE_MATH_CHECK", true), std::memory_order_relaxed);
    m_hostMathEnabled.store(envFlagEnabled("EDO_BATTLE_HOST_MATH", false), std::memory_order_relaxed);
    m_traceCamera.store(envFlagEnabled("EDO_BATTLE_TRACE_CAMERA", false), std::memory_order_relaxed);
    m_traceFighters.store(envFlagEnabled("EDO_BATTLE_TRACE_FIGHTERS", false), std::memory_order_relaxed);
    m_overlay3dEnabled.store(envFlagEnabled("EDO_BATTLE_OVERLAY_3D", false), std::memory_order_relaxed);
    m_logStderr.store(envFlagEnabled("EDO_BATTLE_STDERR", true), std::memory_order_relaxed);
    m_stopAfterAnomalyFrames = envU64("EDO_BATTLE_STOP_AFTER", 0);
    m_maxBattleFrames = envU64("EDO_BATTLE_MAX_FRAMES", 0);
    m_snapshotFrame = envU64("EDO_BATTLE_SNAPSHOT_FRAME", 0);
    m_snapshotTaken.store(false, std::memory_order_relaxed);
    m_uiVisible = enabled && envFlagEnabled("EDO_BATTLE_UI", false);

    if (const char *snapEnv = std::getenv("EDO_BATTLE_SNAPSHOT"); snapEnv && *snapEnv)
    {
        m_snapshotPath = snapEnv;
    }
    else
    {
        m_snapshotPath = ".cache/battle-debug/snapshot.txt";
    }

    if (const char *shotEnv = std::getenv("EDO_BATTLE_SCREENSHOT_DIR"); shotEnv && *shotEnv)
    {
        m_screenshotDir = shotEnv;
    }
    else
    {
        m_screenshotDir.clear();
    }
    m_visualAnomalyShotTaken.store(false, std::memory_order_relaxed);

    m_watchRanges.clear();
    if (const char *watchEnv = std::getenv("EDO_BATTLE_WATCH_MEM"); watchEnv && *watchEnv)
    {
        const char *p = watchEnv;
        while (*p)
        {
            while (*p == ',' || *p == ' ' || *p == ';')
                ++p;
            if (!*p)
                break;
            char *end1 = nullptr;
            const unsigned long addr = std::strtoul(p, &end1, 0);
            if (end1 == p)
                break;
            uint32_t size = 0x40u;
            if (*end1 == ':')
            {
                char *end2 = nullptr;
                const unsigned long sz = std::strtoul(end1 + 1, &end2, 0);
                if (end2 > end1 + 1 && sz > 0)
                    size = static_cast<uint32_t>(std::min<unsigned long>(sz, 0x1000u));
                p = end2;
            }
            else
            {
                p = end1;
            }
            if (addr != 0)
                m_watchRanges.push_back(WatchRange{static_cast<uint32_t>(addr), size});
        }
    }

    if (const char *dumpEnv = std::getenv("EDO_BATTLE_DUMP"); dumpEnv && *dumpEnv)
    {
        m_dumpPath = dumpEnv;
        m_autoDumpOnExit = true;
    }
    else
    {
        m_dumpPath = ".cache/battle-debug/report.txt";
        m_autoDumpOnExit = false;
    }

    if (const char *jsonlEnv = std::getenv("EDO_BATTLE_JSONL"); jsonlEnv && *jsonlEnv)
    {
        m_jsonlPath = jsonlEnv;
        std::error_code ec;
        const std::filesystem::path jp(m_jsonlPath);
        if (jp.has_parent_path())
            std::filesystem::create_directories(jp.parent_path(), ec);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_jsonlFile)
            std::fclose(m_jsonlFile);
        m_jsonlFile = std::fopen(m_jsonlPath.c_str(), "w");
    }

    if (enabled)
    {
        std::fprintf(stderr,
                     "[battle-dbg] ativo (mathCheck=%d break=%d stopAfter=%llu maxFrames=%llu dump=%s jsonl=%s)\n",
                     static_cast<int>(m_mathCheckEnabled.load()),
                     static_cast<int>(m_breakOnAnomaly.load()),
                     static_cast<unsigned long long>(m_stopAfterAnomalyFrames),
                     static_cast<unsigned long long>(m_maxBattleFrames),
                     m_dumpPath.c_str(),
                     m_jsonlPath.empty() ? "(off)" : m_jsonlPath.c_str());
        std::fflush(stderr);
    }
}

void BattleDebugger::installCoreHooks(PS2Runtime &runtime)
{
    runtime.replaceFunction(0x0010E430u, &hookRenderCamera_0010e430);
    runtime.replaceFunction(0x0019F990u, &hookCameraLookAt_0019f990);
    runtime.replaceFunction(0x00153170u, &hookRotMatrixZ_00153170);
    runtime.replaceFunction(0x00152DA8u, &hookApplyMatrix_00152da8);
    runtime.replaceFunction(0x00170208u, &hookAtan2_00170208);
    runtime.replaceFunction(0x0016EE78u, &hookAtan_0016ee78);
    runtime.replaceFunction(0x00172540u, &hookAdddf3_00172540);
    runtime.replaceFunction(0x00172598u, &hookSubdf3_00172598);
    runtime.replaceFunction(0x00172888u, &hookDivdf3_00172888);
    runtime.replaceFunction(0x00172600u, &hookMuldf3_00172600);
    runtime.replaceFunction(0x001700A8u, &hookSinf_001700a8);
    runtime.replaceFunction(0x0016FD78u, &hookCosf_0016fd78);
    runtime.replaceFunction(0x00170190u, &hookTanf_00170190);
    runtime.replaceFunction(0x0016FAA8u, &hookAtanf_0016faa8);
    runtime.replaceFunction(0x00170280u, &hookAtan2f_00170280);
    runtime.replaceFunction(0x001702B0u, &hookMuldi3_001702b0);
    runtime.replaceFunction(0x00170328u, &hookDivdi3_00170328);
    runtime.replaceFunction(0x00172108u, &hookExtendsfdf2_00172108);
    runtime.replaceFunction(0x00172CC0u, &hookTruncdfsf2_00172cc0);
    runtime.replaceFunction(0x001814A0u, &hookDist2D_001814a0);
    runtime.replaceFunction(0x00181510u, &hookDist3D_00181510);
    runtime.replaceFunction(0x00181E80u, &hookQuatToMat_00181e80);
    runtime.replaceFunction(0x00181FC0u, &hookMatToQuat_00181fc0);
}

void BattleDebugger::onBtlOverlayActivated(PS2Runtime &runtime)
{
    m_btlActive.store(true, std::memory_order_relaxed);
    m_battleFrame.store(0, std::memory_order_relaxed);
    m_autoStopTriggered.store(false, std::memory_order_relaxed);
#ifdef EDO_HAS_OVL_BTL
    runtime.replaceFunction(0x006E95F0u, &hookBtlCameraUpdate_006e95f0);
    runtime.replaceFunction(0x006E99F0u, &hookBtlCameraShake_006e99f0);
#else
    (void)runtime;
#endif
    if (isEnabled())
    {
        recordTrace(Category::General, 0x006C6D00u, 0, "BTL overlay activated");
    }
}

void BattleDebugger::onBtlOverlayDeactivated(PS2Runtime & /*runtime*/)
{
    m_btlActive.store(false, std::memory_order_relaxed);
    if (isEnabled() && m_autoDumpOnExit && !m_dumpPath.empty())
    {
        dumpReport(m_dumpPath);
    }
}

void BattleDebugger::onBattleFrame(PS2Runtime *runtime)
{
    const uint64_t frame = m_battleFrame.fetch_add(1, std::memory_order_relaxed) + 1;

    if (!isEnabled())
        return;

    if (!m_autoStopTriggered.load(std::memory_order_relaxed))
    {
        bool shouldStop = false;
        const char *stopReason = nullptr;
        if (m_maxBattleFrames > 0 && frame >= m_maxBattleFrames)
        {
            shouldStop = true;
            stopReason = "max_frames";
        }
        else if (m_stopAfterAnomalyFrames > 0)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_firstAnomaly.has_value() &&
                frame >= m_firstAnomaly->battleFrame + m_stopAfterAnomalyFrames)
            {
                shouldStop = true;
                stopReason = "stop_after_anomaly";
            }
        }

        if (shouldStop && !m_autoStopTriggered.exchange(true, std::memory_order_relaxed))
        {
            if (!m_dumpPath.empty())
                dumpReport(m_dumpPath);
            if (runtime && !m_snapshotPath.empty())
                dumpMemorySnapshot(runtime->memory().getRDRAM(), m_snapshotPath, stopReason);
            if (!m_screenshotDir.empty())
                saveScreenshot("final");
            std::fprintf(stderr, "[battle-dbg] auto-stop (%s) no frame %llu\n",
                         stopReason, static_cast<unsigned long long>(frame));
            std::fflush(stderr);
            if (runtime)
                runtime->requestStop();
            return;
        }
    }

    while (m_paused.load(std::memory_order_relaxed))
    {
        if (runtime && runtime->isStopRequested())
            break;

        uint32_t steps = m_stepRequests.load(std::memory_order_relaxed);
        if (steps > 0)
        {
            if (m_stepRequests.compare_exchange_weak(steps, steps - 1, std::memory_order_relaxed))
                break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
}

void BattleDebugger::updateCameraSnapshot(const CameraSnapshot &snap)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_currentCam = snap;
    m_currentCam.battleFrame = m_battleFrame.load(std::memory_order_relaxed);
    if (snap.valid)
    {
        m_lastGoodCam = m_currentCam;
        m_hasLastGoodCam = true;
    }
}

void BattleDebugger::updateFightersSnapshot(uint32_t camCtxAddr, const FighterSnapshot fightersIn[2])
{
    const uint64_t frame = m_battleFrame.load(std::memory_order_relaxed);
    FighterSnapshot updated[2];
    bool anomalyBad[2]{false, false};
    bool anomalyOob[2]{false, false};
    bool anomalyTeleport[2]{false, false};
    float distP1P2 = 0.0f;
    bool distAnomaly = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (int i = 0; i < 2; ++i)
        {
            updated[i] = fightersIn[i];
            const FighterSnapshot &prev = m_actors.fighters[i];
            if (!updated[i].present)
                continue;

            const bool hadPrev = prev.present && prev.addr == updated[i].addr &&
                                 frame > m_actors.battleFrame && (frame - m_actors.battleFrame) <= 2 &&
                                 !isBadVec3(prev.pos);
            if (hadPrev)
                std::memcpy(updated[i].prevPos, prev.pos, sizeof(updated[i].prevPos));

            if (isBadVec3(updated[i].pos))
            {
                updated[i].valid = false;
                updated[i].reason = "nan_or_inf_pos";
                anomalyBad[i] = true;
            }
            else
            {
                const float x = updated[i].pos[0];
                const float y = updated[i].pos[1];
                const float z = updated[i].pos[2];
                if (std::fabs(x) > 5000.0f || std::fabs(y) > 5000.0f || z < -500.0f || z > 5000.0f)
                {
                    updated[i].valid = false;
                    updated[i].reason = "out_of_bounds";
                    anomalyOob[i] = true;
                }
                if (hadPrev)
                {
                    const float dx = x - prev.pos[0];
                    const float dy = y - prev.pos[1];
                    const float dz = z - prev.pos[2];
                    updated[i].deltaDist = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (updated[i].altPosFlag == 0 && prev.altPosFlag == 0 && updated[i].deltaDist > 250.0f)
                    {
                        anomalyTeleport[i] = true;
                    }
                }
            }
        }

        if (updated[0].present && updated[1].present && updated[0].valid && updated[1].valid)
        {
            const float dx = updated[1].pos[0] - updated[0].pos[0];
            const float dy = updated[1].pos[1] - updated[0].pos[1];
            const float dz = updated[1].pos[2] - updated[0].pos[2];
            distP1P2 = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (isBadFloat(distP1P2) || distP1P2 > 5000.0f)
                distAnomaly = true;
        }

        m_actors.battleFrame = frame;
        m_actors.camCtxAddr = camCtxAddr;
        m_actors.fighters[0] = updated[0];
        m_actors.fighters[1] = updated[1];
        m_actors.distP1P2 = distP1P2;
    }

    for (int i = 0; i < 2; ++i)
    {
        const uint32_t tagAddr = 0x006E95F0u + static_cast<uint32_t>(i);
        const char *label = (i == 0) ? "fighter_P1" : "fighter_P2";
        if (anomalyBad[i])
        {
            recordAnomaly(Category::Collision, Severity::Critical, tagAddr, updated[i].addr, label,
                          "pos=(%.4g[0x%08X],%.4g[0x%08X],%.4g[0x%08X]) alt=%d",
                          updated[i].pos[0], floatBits(updated[i].pos[0]),
                          updated[i].pos[1], floatBits(updated[i].pos[1]),
                          updated[i].pos[2], floatBits(updated[i].pos[2]),
                          static_cast<int>(updated[i].altPosFlag));
        }
        else if (anomalyOob[i])
        {
            recordAnomaly(Category::Collision, Severity::Error, tagAddr, updated[i].addr, label,
                          "OUT_OF_BOUNDS pos=(%.2f,%.2f,%.2f) alt=%d",
                          updated[i].pos[0], updated[i].pos[1], updated[i].pos[2],
                          static_cast<int>(updated[i].altPosFlag));
        }
        else if (anomalyTeleport[i])
        {
            recordAnomaly(Category::Collision, Severity::Warning, tagAddr, updated[i].addr, label,
                          "TELEPORT delta=%.2f prev=(%.2f,%.2f,%.2f)->pos=(%.2f,%.2f,%.2f)",
                          updated[i].deltaDist,
                          updated[i].prevPos[0], updated[i].prevPos[1], updated[i].prevPos[2],
                          updated[i].pos[0], updated[i].pos[1], updated[i].pos[2]);
        }
    }

    if (distAnomaly)
    {
        recordAnomaly(Category::Collision, Severity::Error, 0x006E95F2u, camCtxAddr, "fighter_separation",
                      "distP1P2=%.4g P1=(%.2f,%.2f,%.2f) P2=(%.2f,%.2f,%.2f)",
                      distP1P2,
                      updated[0].pos[0], updated[0].pos[1], updated[0].pos[2],
                      updated[1].pos[0], updated[1].pos[1], updated[1].pos[2]);
    }

    if (isTraceFighters() && (updated[0].present || updated[1].present))
    {
        recordTrace(Category::Collision, 0x006E95F0u, camCtxAddr,
                    "P1=(%.2f,%.2f,%.2f d=%.2f) P2=(%.2f,%.2f,%.2f d=%.2f) dist=%.2f",
                    updated[0].pos[0], updated[0].pos[1], updated[0].pos[2], updated[0].deltaDist,
                    updated[1].pos[0], updated[1].pos[1], updated[1].pos[2], updated[1].deltaDist,
                    distP1P2);
    }
}

void BattleDebugger::updateViewProjMatrix(const float vp[16], bool valid)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_actors.hasViewProj = valid;
    if (valid)
        std::memcpy(m_actors.viewProj, vp, sizeof(m_actors.viewProj));
}

void BattleDebugger::countMathCheck(bool mismatch)
{
    m_mathChecks.fetch_add(1, std::memory_order_relaxed);
    if (mismatch)
        m_mathMismatches.fetch_add(1, std::memory_order_relaxed);
}

void BattleDebugger::writeJsonlAnomalyLocked(const AnomalyEvent &ev, bool isFirst)
{
    if (!m_jsonlFile)
        return;
    std::fprintf(m_jsonlFile,
                 "{\"type\":\"anomaly\",\"seq\":%llu,\"frame\":%llu,\"cat\":\"%s\",\"sev\":\"%s\","
                 "\"fn\":\"0x%08X\",\"fn_name\":\"%s\",\"ra\":\"0x%08X\",\"count\":%u,"
                 "\"first\":%s,\"stack\":\"%s\",\"detail\":\"%s\"}\n",
                 static_cast<unsigned long long>(ev.seq),
                 static_cast<unsigned long long>(ev.battleFrame),
                 categoryName(ev.category),
                 severityName(ev.severity),
                 ev.funcAddr,
                 jsonEscape(ev.funcName).c_str(),
                 ev.callerRa,
                 ev.occurrences,
                 isFirst ? "true" : "false",
                 jsonEscape(ev.callstack).c_str(),
                 jsonEscape(ev.detail).c_str());
    std::fflush(m_jsonlFile);
}

void BattleDebugger::writeJsonlTraceLocked(const TraceEvent &ev)
{
    if (!m_jsonlFile)
        return;
    const auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::fprintf(m_jsonlFile,
                 "{\"type\":\"trace\",\"seq\":%llu,\"frame\":%llu,\"monotonic_ns\":%lld,\"cat\":\"%s\","
                 "\"fn\":\"0x%08X\",\"ra\":\"0x%08X\",\"summary\":\"%s\"}\n",
                 static_cast<unsigned long long>(ev.seq),
                 static_cast<unsigned long long>(ev.battleFrame),
                 static_cast<long long>(timestamp),
                 categoryName(ev.category),
                 ev.funcAddr,
                 ev.callerRa,
                 jsonEscape(ev.summary).c_str());
    std::fflush(m_jsonlFile);
}

void BattleDebugger::recordTrace(Category cat, uint32_t funcAddr, uint32_t callerRa, const char *fmt, ...)
{
    if (!isEnabled())
        return;

    va_list args;
    va_start(args, fmt);
    std::string msg = formatVarArgs(fmt, args);
    va_end(args);

    std::lock_guard<std::mutex> lock(m_mutex);
    TraceEvent ev;
    ev.seq = ++m_seq;
    ev.battleFrame = m_battleFrame.load(std::memory_order_relaxed);
    ev.category = cat;
    ev.funcAddr = funcAddr;
    ev.callerRa = callerRa;
    ev.summary = std::move(msg);

    writeJsonlTraceLocked(ev);

    if (m_traces.size() >= kMaxTraces)
        m_traces.pop_front();
    m_traces.push_back(std::move(ev));
}

void BattleDebugger::recordAnomaly(Category cat, Severity sev, uint32_t funcAddr, uint32_t callerRa,
                                   const char *funcName, const char *fmt, ...)
{
    if (!isEnabled())
        return;

    va_list args;
    va_start(args, fmt);
    std::string detail = formatVarArgs(fmt, args);
    va_end(args);

    const uint64_t frame = m_battleFrame.load(std::memory_order_relaxed);
    const std::string activeStack = formatActiveCallstack();
    m_totalAnomalies.fetch_add(1, std::memory_order_relaxed);

    bool shouldPrint = false;
    bool isFirst = false;
    uint32_t occurrences = 1;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint64_t key = makeDedupKey(cat, funcAddr, callerRa);
        auto it = m_dedupIndex.find(key);
        if (it != m_dedupIndex.end() && it->second < m_anomalies.size())
        {
            AnomalyEvent &existing = m_anomalies[it->second];
            existing.occurrences++;
            occurrences = existing.occurrences;
            if (occurrences <= 3 || (occurrences % 500) == 0)
            {
                shouldPrint = true;
            }
            if (occurrences <= 5)
            {
                AnomalyEvent copy = existing;
                copy.battleFrame = frame;
                copy.detail = detail;
                writeJsonlAnomalyLocked(copy, false);
            }
        }
        else
        {
            AnomalyEvent ev;
            ev.seq = ++m_seq;
            ev.battleFrame = frame;
            ev.category = cat;
            ev.severity = sev;
            ev.funcAddr = funcAddr;
            ev.callerRa = callerRa;
            ev.occurrences = 1;
            ev.funcName = funcName ? funcName : "";
            ev.detail = detail;
            ev.callstack = activeStack;

            if (!m_firstAnomaly.has_value())
            {
                m_firstAnomaly = ev;
                isFirst = true;
            }

            writeJsonlAnomalyLocked(ev, isFirst);

            if (m_anomalies.size() < kMaxAnomalies)
            {
                m_dedupIndex[key] = m_anomalies.size();
                m_anomalies.push_back(std::move(ev));
            }
            shouldPrint = true;
        }

        if (occurrences <= 2)
        {
            TraceEvent tr;
            tr.seq = ++m_seq;
            tr.battleFrame = frame;
            tr.category = cat;
            tr.funcAddr = funcAddr;
            tr.callerRa = callerRa;
            tr.summary = std::string("[") + severityName(sev) + "] " + (funcName ? funcName : "") + ": " + detail;
            if (m_traces.size() >= kMaxTraces)
                m_traces.pop_front();
            m_traces.push_back(std::move(tr));
        }
    }

    if (shouldPrint && m_logStderr.load(std::memory_order_relaxed))
    {
        std::fprintf(stderr,
                     "[battle-dbg:%s:%s] f=%llu fn=0x%08X(%s) ra=0x%08X #%u%s %s\n",
                     categoryName(cat),
                     severityName(sev),
                     static_cast<unsigned long long>(frame),
                     funcAddr,
                     funcName ? funcName : "?",
                     callerRa,
                     occurrences,
                     isFirst ? " [FIRST]" : "",
                     detail.c_str());
        std::fflush(stderr);
    }

    if (isFirst && m_autoDumpOnExit && !m_dumpPath.empty())
    {
        dumpReport(m_dumpPath);
    }

    if (!m_screenshotDir.empty())
    {
        if (isFirst)
        {
            saveScreenshot("first_anomaly");
        }
        else if ((cat == Category::Camera || cat == Category::Collision || cat == Category::Matrix) &&
                 !m_visualAnomalyShotTaken.exchange(true, std::memory_order_relaxed))
        {
            saveScreenshot("visual_anomaly");
        }
    }

    if (m_breakOnAnomaly.load(std::memory_order_relaxed) && sev >= Severity::Error)
    {
        m_paused.store(true, std::memory_order_relaxed);
    }
}

void BattleDebugger::clear()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_firstAnomaly.reset();
    m_anomalies.clear();
    m_dedupIndex.clear();
    m_traces.clear();
    m_totalAnomalies.store(0, std::memory_order_relaxed);
    m_mathChecks.store(0, std::memory_order_relaxed);
    m_mathMismatches.store(0, std::memory_order_relaxed);
    m_preemptedSkips.store(0, std::memory_order_relaxed);
    m_hostMathOverrides.store(0, std::memory_order_relaxed);
}

SnapshotForUi BattleDebugger::captureUiSnapshot() const
{
    SnapshotForUi out;
    out.enabled = m_enabled.load(std::memory_order_relaxed);
    out.btlActive = m_btlActive.load(std::memory_order_relaxed);
    out.mathCheckEnabled = m_mathCheckEnabled.load(std::memory_order_relaxed);
    out.hostMathEnabled = m_hostMathEnabled.load(std::memory_order_relaxed);
    out.breakOnAnomaly = m_breakOnAnomaly.load(std::memory_order_relaxed);
    out.paused = m_paused.load(std::memory_order_relaxed);
    out.battleFrame = m_battleFrame.load(std::memory_order_relaxed);
    out.totalAnomalies = m_totalAnomalies.load(std::memory_order_relaxed);
    out.mathChecks = m_mathChecks.load(std::memory_order_relaxed);
    out.mathMismatches = m_mathMismatches.load(std::memory_order_relaxed);
    out.preemptedSkips = m_preemptedSkips.load(std::memory_order_relaxed);
    out.hostMathOverrides = m_hostMathOverrides.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(m_mutex);
    out.currentCam = m_currentCam;
    out.lastGoodCam = m_lastGoodCam;
    out.hasLastGoodCam = m_hasLastGoodCam;
    out.actors = m_actors;
    out.overlay3dEnabled = m_overlay3dEnabled.load(std::memory_order_relaxed);
    out.firstAnomaly = m_firstAnomaly;
    out.anomalies.assign(m_anomalies.begin(), m_anomalies.end());
    out.traces.assign(m_traces.begin(), m_traces.end());
    return out;
}

bool BattleDebugger::dumpReport(const std::string &path) const
{
    if (path.empty())
        return false;

    const SnapshotForUi snap = captureUiSnapshot();
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path())
        std::filesystem::create_directories(p.parent_path(), ec);

    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f)
        return false;

    f << "=== Edo-Tensei Battle Debugger Report ===\n";
    f << "battleFrame=" << snap.battleFrame
      << " btlActive=" << (snap.btlActive ? 1 : 0)
      << " totalAnomalies=" << snap.totalAnomalies
      << " mathChecks=" << snap.mathChecks
      << " mathMismatches=" << snap.mathMismatches
      << " preemptedSkips=" << snap.preemptedSkips
      << " hostMathOverrides=" << snap.hostMathOverrides << "\n\n";

    if (snap.firstAnomaly.has_value())
    {
        const auto &a = *snap.firstAnomaly;
        char hdr[256];
        std::snprintf(hdr, sizeof(hdr),
                      "FIRST ANOMALY: [%s/%s] f=%llu fn=0x%08X(%s) ra=0x%08X\n",
                      categoryName(a.category), severityName(a.severity),
                      static_cast<unsigned long long>(a.battleFrame),
                      a.funcAddr, a.funcName.c_str(), a.callerRa);
        f << hdr << "  " << a.detail << "\n";
        if (!a.callstack.empty())
            f << "  stack: " << a.callstack << "\n";
        f << "\n";
    }
    else
    {
        f << "FIRST ANOMALY: none\n\n";
    }

    auto writeCam = [&](const char *label, const CameraSnapshot &c) {
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "%s (f=%llu obj=0x%08X valid=%d%s%s):\n"
                      "  pos=(%.4g [0x%08X], %.4g [0x%08X], %.4g [0x%08X])\n"
                      "  tgt=(%.4g [0x%08X], %.4g [0x%08X], %.4g [0x%08X])\n"
                      "  shake=(%.4g, %.4g, %.4g, %.4g) distSq=%.4g\n",
                      label, static_cast<unsigned long long>(c.battleFrame), c.camObjAddr,
                      c.valid ? 1 : 0, c.reason.empty() ? "" : " reason=", c.reason.c_str(),
                      c.pos[0], floatBits(c.pos[0]), c.pos[1], floatBits(c.pos[1]), c.pos[2], floatBits(c.pos[2]),
                      c.tgt[0], floatBits(c.tgt[0]), c.tgt[1], floatBits(c.tgt[1]), c.tgt[2], floatBits(c.tgt[2]),
                      c.shake[0], c.shake[1], c.shake[2], c.shake[3], c.distSq);
        f << buf;
    };

    writeCam("CURRENT CAMERA", snap.currentCam);
    if (snap.hasLastGoodCam)
        writeCam("LAST GOOD CAMERA", snap.lastGoodCam);
    f << "\n";

    f << "FIGHTERS (f=" << snap.actors.battleFrame
      << " distP1P2=" << snap.actors.distP1P2
      << " hasViewProj=" << (snap.actors.hasViewProj ? 1 : 0) << "):\n";
    for (int i = 0; i < 2; ++i)
    {
        const auto &ft = snap.actors.fighters[i];
        char buf[320];
        if (ft.present)
        {
            std::snprintf(buf, sizeof(buf),
                          "  P%d addr=0x%08X valid=%d%s%s pos=(%.3f, %.3f, %.3f) delta=%.2f alt=%d scale=(%.2f,%.2f,%.2f)\n",
                          i + 1, ft.addr, ft.valid ? 1 : 0,
                          ft.reason.empty() ? "" : " reason=", ft.reason.c_str(),
                          ft.pos[0], ft.pos[1], ft.pos[2], ft.deltaDist,
                          static_cast<int>(ft.altPosFlag),
                          ft.scaleE4, ft.scaleE8, ft.scale2F0);
        }
        else
        {
            std::snprintf(buf, sizeof(buf), "  P%d (not present)\n", i + 1);
        }
        f << buf;
    }
    f << "\n";

    f << "--- ANOMALIES (" << snap.anomalies.size() << " unique) ---\n";
    for (const auto &a : snap.anomalies)
    {
        char line[512];
        std::snprintf(line, sizeof(line),
                      "[#%llu f=%llu %s/%s x%u] fn=0x%08X(%s) ra=0x%08X | %s%s%s\n",
                      static_cast<unsigned long long>(a.seq),
                      static_cast<unsigned long long>(a.battleFrame),
                      categoryName(a.category), severityName(a.severity),
                      a.occurrences, a.funcAddr, a.funcName.c_str(), a.callerRa,
                      a.detail.c_str(),
                      a.callstack.empty() ? "" : " | stack=",
                      a.callstack.c_str());
        f << line;
    }

    f << "\n--- RECENT TRACE (" << snap.traces.size() << ") ---\n";
    for (const auto &t : snap.traces)
    {
        char line[512];
        std::snprintf(line, sizeof(line),
                      "[#%llu f=%llu %s] fn=0x%08X ra=0x%08X | %s\n",
                      static_cast<unsigned long long>(t.seq),
                      static_cast<unsigned long long>(t.battleFrame),
                      categoryName(t.category), t.funcAddr, t.callerRa,
                      t.summary.c_str());
        f << line;
    }

    return true;
}

void BattleDebugger::maybeAutoSnapshot(const uint8_t *rdram)
{
    if (!rdram || !isEnabled() || m_snapshotPath.empty())
        return;
    if (m_snapshotTaken.load(std::memory_order_relaxed))
        return;

    const uint64_t frame = m_battleFrame.load(std::memory_order_relaxed);
    const char *reason = nullptr;
    if (m_snapshotFrame > 0 && frame >= m_snapshotFrame)
    {
        reason = "target_frame";
    }
    else if (m_snapshotFrame == 0 && m_totalAnomalies.load(std::memory_order_relaxed) > 0)
    {
        reason = "first_anomaly_with_actors";
    }

    if (reason && !m_snapshotTaken.exchange(true, std::memory_order_relaxed))
    {
        dumpMemorySnapshot(rdram, m_snapshotPath, reason);
    }
}

bool BattleDebugger::dumpMemorySnapshot(const uint8_t *rdram, const std::string &path, const char *reason) const
{
    if (!rdram || path.empty())
        return false;

    const SnapshotForUi snap = captureUiSnapshot();
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path())
        std::filesystem::create_directories(p.parent_path(), ec);

    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f)
        return false;

    f << "=== Edo-Tensei Battle Memory Snapshot ===\n";
    f << "reason=" << (reason ? reason : "manual")
      << " battleFrame=" << snap.battleFrame
      << " camObj=0x" << std::hex << snap.actors.camCtxAddr
      << " P1=0x" << snap.actors.fighters[0].addr
      << " P2=0x" << snap.actors.fighters[1].addr << std::dec << "\n\n";

    auto dumpBlock = [&](const char *title, uint32_t baseAddr, uint32_t offset, uint32_t size) {
        if (baseAddr == 0 || size == 0)
            return;
        const uint32_t startAddr = baseAddr + offset;
        const uint8_t *mem = getConstMemPtr(rdram, startAddr);
        if (!mem)
            return;
        char hdr[160];
        std::snprintf(hdr, sizeof(hdr), "--- %s [0x%08X + 0x%X .. +0x%X] ---\n",
                      title, baseAddr, offset, offset + size);
        f << hdr;
        for (uint32_t off = 0; off + 16 <= size; off += 16)
        {
            uint32_t u[4]{};
            float fl[4]{};
            std::memcpy(u, mem + off, 16);
            std::memcpy(fl, mem + off, 16);
            const bool anyBad = isBadFloat(fl[0]) || isBadFloat(fl[1]) ||
                                isBadFloat(fl[2]) || isBadFloat(fl[3]);
            char line[256];
            std::snprintf(line, sizeof(line),
                          "  +0x%03X (0x%08X): %08X %08X %08X %08X | f=(%9.4g, %9.4g, %9.4g, %9.4g)%s\n",
                          offset + off, startAddr + off,
                          u[0], u[1], u[2], u[3],
                          fl[0], fl[1], fl[2], fl[3],
                          anyBad ? "  <<< BAD" : "");
            f << line;
        }
        f << "\n";
    };

    if (snap.actors.camCtxAddr)
        dumpBlock("CAMERA_OBJ", snap.actors.camCtxAddr, 0x00, 0x160);

    for (int i = 0; i < 2; ++i)
    {
        if (!snap.actors.fighters[i].present)
            continue;
        const char *tag = (i == 0) ? "FIGHTER_P1" : "FIGHTER_P2";
        const uint32_t addr = snap.actors.fighters[i].addr;
        dumpBlock(tag, addr, 0x000, 0x100);
        dumpBlock(tag, addr, 0x2C0, 0x040);
        dumpBlock(tag, addr, 0x9E0, 0x020);
    }

    for (size_t i = 0; i < m_watchRanges.size(); ++i)
    {
        char tag[32];
        std::snprintf(tag, sizeof(tag), "WATCH_%zu", i);
        dumpBlock(tag, m_watchRanges[i].addr, 0, m_watchRanges[i].size);
    }

    return true;
}

bool BattleDebugger::saveScreenshot(const char *tag) const
{
#ifdef EDO_HAS_PARALLEL_GS
    const std::string dir = m_screenshotDir.empty() ? ".cache/battle-debug/screenshots" : m_screenshotDir;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char fname[128];
    std::snprintf(fname, sizeof(fname), "%s_f%llu.ppm",
                  (tag && *tag) ? tag : "shot",
                  static_cast<unsigned long long>(m_battleFrame.load(std::memory_order_relaxed)));
    const std::string fullPath = (std::filesystem::path(dir) / fname).string();
    const bool ok = edo_parallel_gs::saveLatestFramePPM(fullPath.c_str());
    if (ok && m_logStderr.load(std::memory_order_relaxed))
    {
        std::fprintf(stderr, "[battle-dbg] screenshot salvo: %s\n", fullPath.c_str());
        std::fflush(stderr);
    }
    return ok;
#else
    (void)tag;
    return false;
#endif
}

void BattleDebugger::drawUi(PS2Runtime &runtime)
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    const bool drawOverlay = m_overlay3dEnabled.load(std::memory_order_relaxed);
    if (!m_uiVisible && !drawOverlay)
        return;

    const SnapshotForUi snap = captureUiSnapshot();

    if (drawOverlay && snap.btlActive && snap.actors.hasViewProj)
    {
        const float sw = static_cast<float>(GetScreenWidth());
        const float sh = static_cast<float>(GetScreenHeight());
        const float *vp = snap.actors.viewProj;
        auto project = [&](float x, float y, float z, ImVec2 &out) -> bool {
            const float cx = vp[0] * x + vp[4] * y + vp[8] * z + vp[12];
            const float cy = vp[1] * x + vp[5] * y + vp[9] * z + vp[13];
            const float cw = vp[3] * x + vp[7] * y + vp[11] * z + vp[15];
            if (cw <= 1e-4f || isBadFloat(cx) || isBadFloat(cy) || isBadFloat(cw))
                return false;
            const float nx = cx / cw;
            const float ny = cy / cw;
            if (nx < -2.0f || nx > 2.0f || ny < -2.0f || ny > 2.0f)
                return false;
            out.x = (nx * 0.5f + 0.5f) * sw;
            out.y = (ny * 0.5f + 0.5f) * sh;
            return true;
        };

        ImDrawList *dl = ImGui::GetForegroundDrawList();
        ImVec2 pScreen[2]{};
        bool pVis[2]{false, false};
        const ImU32 colors[2] = {IM_COL32(60, 220, 255, 230), IM_COL32(255, 165, 60, 230)};

        for (int i = 0; i < 2; ++i)
        {
            const auto &ft = snap.actors.fighters[i];
            if (!ft.present || !ft.valid)
                continue;
            if (project(ft.pos[0], ft.pos[1], ft.pos[2], pScreen[i]))
            {
                pVis[i] = true;
                dl->AddCircle(pScreen[i], 9.0f, colors[i], 16, 2.0f);
                ImVec2 head{};
                if (project(ft.pos[0], ft.pos[1], ft.pos[2] + 120.0f, head))
                {
                    dl->AddLine(pScreen[i], head, colors[i], 2.0f);
                    dl->AddCircleFilled(head, 4.0f, colors[i]);
                }
                char lbl[96];
                std::snprintf(lbl, sizeof(lbl), "P%d (%.0f,%.0f,%.0f) d=%.1f",
                              i + 1, ft.pos[0], ft.pos[1], ft.pos[2], ft.deltaDist);
                dl->AddText(ImVec2(pScreen[i].x + 12.0f, pScreen[i].y - 8.0f), colors[i], lbl);
            }
        }

        if (pVis[0] && pVis[1])
        {
            dl->AddLine(pScreen[0], pScreen[1], IM_COL32(255, 255, 255, 110), 1.0f);
            ImVec2 mid((pScreen[0].x + pScreen[1].x) * 0.5f, (pScreen[0].y + pScreen[1].y) * 0.5f);
            char dlbl[48];
            std::snprintf(dlbl, sizeof(dlbl), "dist=%.1f", snap.actors.distP1P2);
            dl->AddText(mid, IM_COL32(255, 255, 180, 220), dlbl);
        }

        if (snap.currentCam.valid)
        {
            ImVec2 tgt2d{};
            if (project(snap.currentCam.tgt[0], snap.currentCam.tgt[1], snap.currentCam.tgt[2], tgt2d))
            {
                const ImU32 ycol = IM_COL32(255, 240, 80, 220);
                dl->AddLine(ImVec2(tgt2d.x - 8, tgt2d.y), ImVec2(tgt2d.x + 8, tgt2d.y), ycol, 1.5f);
                dl->AddLine(ImVec2(tgt2d.x, tgt2d.y - 8), ImVec2(tgt2d.x, tgt2d.y + 8), ycol, 1.5f);
                dl->AddText(ImVec2(tgt2d.x + 10, tgt2d.y - 6), ycol, "CAM TGT");
            }
        }
    }

    if (!m_uiVisible)
        return;

    ImGui::SetNextWindowSize(ImVec2(820.0f, 560.0f), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Battle Debugger [F2]", &m_uiVisible))
    {
        bool enabled = snap.enabled;
        if (ImGui::Checkbox("Armed", &enabled))
            setEnabled(enabled);
        ImGui::SameLine();

        bool mathCheck = snap.mathCheckEnabled;
        if (ImGui::Checkbox("Math Diff", &mathCheck))
            setMathCheckEnabled(mathCheck);
        ImGui::SameLine();

        bool hostMath = snap.hostMathEnabled;
        if (ImGui::Checkbox("Host Math A/B", &hostMath))
            setHostMathEnabled(hostMath);
        ImGui::SameLine();

        bool breakAnom = snap.breakOnAnomaly;
        if (ImGui::Checkbox("Break on Anomaly", &breakAnom))
            setBreakOnAnomaly(breakAnom);
        ImGui::SameLine();

        bool traceCam = isTraceCamera();
        if (ImGui::Checkbox("Trace Cam", &traceCam))
            setTraceCamera(traceCam);
        ImGui::SameLine();

        bool traceFighters = isTraceFighters();
        if (ImGui::Checkbox("Trace P1/P2", &traceFighters))
            setTraceFighters(traceFighters);
        ImGui::SameLine();

        bool ovl3d = snap.overlay3dEnabled;
        if (ImGui::Checkbox("Overlay 3D", &ovl3d))
            setOverlay3dEnabled(ovl3d);

        ImGui::SameLine();
        if (snap.paused)
        {
            if (ImGui::Button("Resume"))
                setPaused(false);
            ImGui::SameLine();
            if (ImGui::Button("Step +1"))
                requestStepFrame();
        }
        else
        {
            if (ImGui::Button("Pause"))
                setPaused(true);
        }

        ImGui::SameLine();
        if (ImGui::Button("Clear"))
            clear();
        ImGui::SameLine();
        if (ImGui::Button("Dump Report"))
            dumpReport(m_dumpPath);
        ImGui::SameLine();
        if (ImGui::Button("Dump Snapshot"))
            dumpMemorySnapshot(runtime.memory().getRDRAM(), m_snapshotPath, "ui_button");
        ImGui::SameLine();
        if (ImGui::Button("Screenshot"))
            saveScreenshot("manual");

        ImGui::Separator();
        ImGui::Text("BTL: %s | Frame: %llu | Anomalies: %llu (%zu unique) | Math: %llu checks / %llu mismatches",
                    snap.btlActive ? "ACTIVE" : "inactive",
                    static_cast<unsigned long long>(snap.battleFrame),
                    static_cast<unsigned long long>(snap.totalAnomalies),
                    snap.anomalies.size(),
                    static_cast<unsigned long long>(snap.mathChecks),
                    static_cast<unsigned long long>(snap.mathMismatches));

        if (snap.firstAnomaly.has_value())
        {
            const auto &fa = *snap.firstAnomaly;
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
            ImGui::TextWrapped("FIRST ANOMALY [f=%llu %s/%s] fn=0x%08X(%s) ra=0x%08X: %s",
                               static_cast<unsigned long long>(fa.battleFrame),
                               categoryName(fa.category), severityName(fa.severity),
                               fa.funcAddr, fa.funcName.c_str(), fa.callerRa, fa.detail.c_str());
            ImGui::PopStyleColor();
        }

        ImGui::Separator();
        if (ImGui::BeginTabBar("battle-dbg-tabs"))
        {
            if (ImGui::BeginTabItem("Anomalies"))
            {
                static int catFilter = -1;
                if (ImGui::RadioButton("All", catFilter == -1)) catFilter = -1;
                ImGui::SameLine();
                if (ImGui::RadioButton("Camera", catFilter == 0)) catFilter = 0;
                ImGui::SameLine();
                if (ImGui::RadioButton("Math", catFilter == 1)) catFilter = 1;
                ImGui::SameLine();
                if (ImGui::RadioButton("Matrix", catFilter == 2)) catFilter = 2;
                ImGui::SameLine();
                if (ImGui::RadioButton("Collision", catFilter == 3)) catFilter = 3;

                if (ImGui::BeginTable("btl_anomalies", 7,
                                      ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY,
                                      ImVec2(0, 320)))
                {
                    ImGui::TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthFixed, 55.0f);
                    ImGui::TableSetupColumn("Cat", ImGuiTableColumnFlags_WidthFixed, 68.0f);
                    ImGui::TableSetupColumn("Sev", ImGuiTableColumnFlags_WidthFixed, 45.0f);
                    ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 48.0f);
                    ImGui::TableSetupColumn("Function", ImGuiTableColumnFlags_WidthFixed, 170.0f);
                    ImGui::TableSetupColumn("Caller $ra", ImGuiTableColumnFlags_WidthFixed, 82.0f);
                    ImGui::TableSetupColumn("Detail");
                    ImGui::TableHeadersRow();

                    for (const auto &a : snap.anomalies)
                    {
                        if (catFilter >= 0 && static_cast<int>(a.category) != catFilter)
                            continue;
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%llu", static_cast<unsigned long long>(a.battleFrame));
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextUnformatted(categoryName(a.category));
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted(severityName(a.severity));
                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%u", a.occurrences);
                        ImGui::TableSetColumnIndex(4);
                        ImGui::Text("0x%08X %s", a.funcAddr, a.funcName.c_str());
                        ImGui::TableSetColumnIndex(5);
                        ImGui::Text("0x%08X", a.callerRa);
                        ImGui::TableSetColumnIndex(6);
                        ImGui::TextUnformatted(a.detail.c_str());
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Camera"))
            {
                auto drawCam = [](const char *title, const CameraSnapshot &c) {
                    ImGui::Text("%s (f=%llu obj=0x%08X status=%s%s)",
                                title, static_cast<unsigned long long>(c.battleFrame),
                                c.camObjAddr, c.valid ? "OK" : "CORRUPT",
                                c.reason.empty() ? "" : (" [" + c.reason + "]").c_str());
                    ImGui::Text("  pos   = (%.4g [0x%08X], %.4g [0x%08X], %.4g [0x%08X])",
                                c.pos[0], floatBits(c.pos[0]),
                                c.pos[1], floatBits(c.pos[1]),
                                c.pos[2], floatBits(c.pos[2]));
                    ImGui::Text("  tgt   = (%.4g [0x%08X], %.4g [0x%08X], %.4g [0x%08X])",
                                c.tgt[0], floatBits(c.tgt[0]),
                                c.tgt[1], floatBits(c.tgt[1]),
                                c.tgt[2], floatBits(c.tgt[2]));
                    ImGui::Text("  shake = (%.4g, %.4g, %.4g, %.4g) | distSq = %.4g",
                                c.shake[0], c.shake[1], c.shake[2], c.shake[3], c.distSq);
                };
                drawCam("Current Camera", snap.currentCam);
                ImGui::Separator();
                if (snap.hasLastGoodCam)
                    drawCam("Last Good Camera", snap.lastGoodCam);
                else
                    ImGui::TextUnformatted("Last Good Camera: (none yet)");
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Fighters"))
            {
                ImGui::Text("Battle Frame: %llu | CamCtx: 0x%08X | Dist(P1,P2): %.2f | ViewProj: %s",
                            static_cast<unsigned long long>(snap.actors.battleFrame),
                            snap.actors.camCtxAddr,
                            snap.actors.distP1P2,
                            snap.actors.hasViewProj ? "OK" : "none/bad");
                ImGui::Separator();
                for (int i = 0; i < 2; ++i)
                {
                    const auto &ft = snap.actors.fighters[i];
                    if (!ft.present)
                    {
                        ImGui::Text("P%d: (not present)", i + 1);
                        continue;
                    }
                    ImGui::Text("P%d  addr=0x%08X  status=%s%s  altFlag=%d",
                                i + 1, ft.addr, ft.valid ? "OK" : "CORRUPT",
                                ft.reason.empty() ? "" : (" [" + ft.reason + "]").c_str(),
                                static_cast<int>(ft.altPosFlag));
                    ImGui::Text("  pos   = (%.3f [0x%08X], %.3f [0x%08X], %.3f [0x%08X])",
                                ft.pos[0], floatBits(ft.pos[0]),
                                ft.pos[1], floatBits(ft.pos[1]),
                                ft.pos[2], floatBits(ft.pos[2]));
                    ImGui::Text("  delta = %.3f / frame | scale=(%.3f, %.3f, %.3f)",
                                ft.deltaDist, ft.scaleE4, ft.scaleE8, ft.scale2F0);
                    ImGui::Separator();
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Trace"))
            {
                if (ImGui::BeginTable("btl_traces", 5,
                                      ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY,
                                      ImVec2(0, 320)))
                {
                    ImGui::TableSetupColumn("Seq", ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthFixed, 55.0f);
                    ImGui::TableSetupColumn("Cat", ImGuiTableColumnFlags_WidthFixed, 68.0f);
                    ImGui::TableSetupColumn("Fn / $ra", ImGuiTableColumnFlags_WidthFixed, 160.0f);
                    ImGui::TableSetupColumn("Summary");
                    ImGui::TableHeadersRow();

                    for (auto it = snap.traces.rbegin(); it != snap.traces.rend(); ++it)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%llu", static_cast<unsigned long long>(it->seq));
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%llu", static_cast<unsigned long long>(it->battleFrame));
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted(categoryName(it->category));
                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("0x%08X / 0x%08X", it->funcAddr, it->callerRa);
                        ImGui::TableSetColumnIndex(4);
                        ImGui::TextUnformatted(it->summary.c_str());
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }
    }
    ImGui::End();
#endif
}

} // namespace edo_debug

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
extern "C" bool ps2xDebugUiHasExtraOverlay()
{
    auto &dbg = edo_debug::BattleDebugger::instance();
    if (IsKeyPressed(KEY_F2))
    {
        dbg.toggleUiVisible();
        if (dbg.isUiVisible() && !dbg.isEnabled())
            dbg.setEnabled(true);
    }
    return dbg.isUiVisible() || dbg.isOverlay3dEnabled();
}

extern "C" void ps2xDebugUiDrawExtraOverlay(PS2Runtime &runtime)
{
    edo_debug::BattleDebugger::instance().drawUi(runtime);
}
#endif
