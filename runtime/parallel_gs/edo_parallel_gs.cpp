// Adaptador GIF pós-arbitragem -> paraLLEl-GS (modo shadow, etapa 3).
// Reaproveita as estratégias validadas no replay offline:
//  - upload IMAGE/nativo com bits % 64 != 0: fallback CPU sobre VRAM mapeada;
//  - leitura local->host: buffer residual de qwords + cauda sub-qword da VRAM
//    sincronizada (aqui apenas consumida/contada; quem serve o EE é o CPU);
//  - escrita direta e clear HLE: rotina CPU sobre VRAM mapeada após flush.
// Sinais SIGNAL/FINISH seguem gerados pelo frontend CPU; o sink não os duplica.
#include "edo_parallel_gs.h"
#include "ps2_runtime.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/ps2_memory.h"
#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

extern std::atomic<bool> g_edoDiagBattleActive;

namespace
{
constexpr uint32_t kVram = 4 * 1024 * 1024;

unsigned bitsPerPixel(unsigned psm)
{
    switch (psm)
    {
    case 0: case 0x30: return 32;
    case 1: case 0x31: return 24;
    case 2: case 0xa: case 0x32: case 0x3a: return 16;
    case 0x13: case 0x1b: return 8;
    case 0x14: case 0x24: case 0x2c: return 4;
    default: return 0;
    }
}

class ShadowSink final : public GSGifSink
{
public:
    ShadowSink(PS2Runtime &runtime, bool present) : m_runtime(runtime), m_present(present)
    {
        const char *syncEnv = std::getenv("EDO_GS_SYNC");
        m_asyncEnabled = !(syncEnv && *syncEnv && *syncEnv != '0');
        if (m_asyncEnabled)
        {
            m_frontBuf.reserve(4 * 1024 * 1024);
            m_backBuf.reserve(4 * 1024 * 1024);
            m_workerThread = std::thread([this]() { workerMain(); });
        }
    }

    ~ShadowSink()
    {
        if (m_workerThread.joinable())
        {
            {
                std::lock_guard<std::mutex> lk(m_qMutex);
                m_workerStop = true;
            }
            m_qCv.notify_all();
            m_workerThread.join();
        }
    }

    struct LatchPrivRegs
    {
        uint64_t smode1, pmode, smode2, dispfb1, display1, dispfb2, display2, bgcolor;
    };

    enum class QueueOp : uint8_t
    {
        GifPacket = 1,
        Register = 2,
        NativeUpload = 3,
        Clear = 4,
        DirectWrite = 5,
        Reset = 6,
        Latch = 7,
        LocalToHost = 8,
    };

    static constexpr size_t kMaxQueueBytes = 16 * 1024 * 1024;
    static constexpr uint32_t kMaxPendingLatches = 2;

    void appendRaw(const void *src, size_t n)
    {
        const size_t old = m_frontBuf.size();
        m_frontBuf.resize(old + n);
        std::memcpy(m_frontBuf.data() + old, src, n);
    }

    void drainQueue()
    {
        if (!m_asyncEnabled)
            return;
        std::unique_lock<std::mutex> lk(m_qMutex);
        m_qCv.notify_one();
        m_qDrainedCv.wait(lk, [this]() {
            return m_frontBuf.empty() && !m_workerBusy;
        });
    }

    void workerMain()
    {
        while (true)
        {
            {
                std::unique_lock<std::mutex> lk(m_qMutex);
                m_workerBusy = false;
                m_qDrainedCv.notify_all();
                m_qSpaceCv.notify_all();
                m_workerSleeping = true;
                m_qCv.wait(lk, [this]() {
                    return !m_frontBuf.empty() || m_workerStop;
                });
                m_workerSleeping = false;
                if (m_frontBuf.empty() && m_workerStop)
                    break;
                m_backBuf.swap(m_frontBuf);
                m_frontBuf.clear();
                m_workerBusy = true;
                m_qSpaceCv.notify_all();
            }

            const uint8_t *p = m_backBuf.data();
            const size_t total = m_backBuf.size();
            size_t pos = 0;
            while (pos < total)
            {
                const QueueOp op = static_cast<QueueOp>(p[pos++]);
                switch (op)
                {
                case QueueOp::GifPacket:
                {
                    uint32_t sz = 0;
                    std::memcpy(&sz, p + pos, 4);
                    pos += 4;
                    onGifPacketImpl(p + pos, sz);
                    pos += sz;
                    break;
                }
                case QueueOp::Register:
                {
                    const uint8_t regAddr = p[pos++];
                    uint64_t val = 0;
                    std::memcpy(&val, p + pos, 8);
                    pos += 8;
                    onRegisterImpl(regAddr, val);
                    break;
                }
                case QueueOp::NativeUpload:
                {
                    uint64_t regs[4];
                    uint32_t sz = 0;
                    std::memcpy(regs, p + pos, 32);
                    pos += 32;
                    std::memcpy(&sz, p + pos, 4);
                    pos += 4;
                    onNativeUploadImpl(regs[0], regs[1], regs[2], regs[3], p + pos, sz);
                    pos += sz;
                    break;
                }
                case QueueOp::Clear:
                {
                    uint32_t ctxIdx = 0, rgba = 0;
                    std::memcpy(&ctxIdx, p + pos, 4);
                    std::memcpy(&rgba, p + pos + 4, 4);
                    pos += 8;
                    onClearImpl(ctxIdx, rgba);
                    break;
                }
                case QueueOp::DirectWrite:
                {
                    uint32_t args[6];
                    std::memcpy(args, p + pos, 24);
                    pos += 24;
                    onDirectWriteImpl(args[0], args[1], args[2], args[3], args[4], args[5]);
                    break;
                }
                case QueueOp::Reset:
                {
                    onResetImpl();
                    break;
                }
                case QueueOp::Latch:
                {
                    LatchPrivRegs priv{};
                    std::memcpy(&priv, p + pos, sizeof(priv));
                    pos += sizeof(priv);
                    onLatchImpl(priv);
                    {
                        std::lock_guard<std::mutex> lk(m_qMutex);
                        if (m_pendingLatches > 0)
                            --m_pendingLatches;
                    }
                    m_qSpaceCv.notify_all();
                    break;
                }
                case QueueOp::LocalToHost:
                {
                    uint32_t maxBytes = 0;
                    std::memcpy(&maxBytes, p + pos, 4);
                    pos += 4;
                    onLocalToHostRequestImpl(maxBytes);
                    break;
                }
                }
            }
            m_backBuf.clear();
        }
    }

    bool ensureInit()
    {
        // Granite exige índice de thread registrado em toda thread que chama
        // Vulkan::Device/GSInterface. m_mutex serializa GameThread e a thread
        // de apresentação, então ambas compartilham o índice 0 com segurança.
        static thread_local bool s_threadRegistered = false;
        if (!s_threadRegistered)
        {
            Util::register_thread_index(0);
            s_threadRegistered = true;
        }
        if (m_ready)
            return true;
        if (m_failed)
            return false;
        m_context.set_num_thread_indices(1);
        if (!Vulkan::Context::init_loader(nullptr) ||
            !m_context.init_instance_and_device(nullptr, 0, nullptr, 0, 0))
        {
            std::fprintf(stderr, "[dra2-gs] Vulkan indisponível; sink GPU desligado\n");
            m_failed = true;
            return false;
        }
        m_device.set_context(m_context);
        m_device.init_frame_contexts(8);
        ParallelGS::GSOptions opts{};
        if (!m_gpu.init(&m_device, opts))
        {
            std::fprintf(stderr, "[dra2-gs] paraLLEl-GS sem requisitos; sink desligado\n");
            m_failed = true;
            return false;
        }
        const uint8_t *vram = m_runtime.memory().getGSVRAM();
        std::memcpy(m_gpu.map_vram_write(0, kVram), vram, kVram);
        m_gpu.end_vram_write(0, kVram);
        resetGpu();
        m_ready = true;
        std::fprintf(stderr, "[dra2-gs] sink paraLLEl-GS (shadow) ativo\n");
        return true;
    }

    void resetGpu()
    {
        m_gpu.reset_context_state();
        m_gpu.write_register(ParallelGS::RegisterAddr::PRMODECONT, uint64_t(1));
        for (unsigned i = 0; i < 2; i++)
        {
            m_gpu.write_register(ParallelGS::RegisterAddr(0x4c + i), uint64_t(10) << 16);
            m_gpu.write_register(ParallelGS::RegisterAddr(0x40 + i),
                                 (uint64_t(639) << 16) | (uint64_t(447) << 48));
        }
    }

    void cpuFallbackUpload(const uint64_t regs[4], const uint8_t *data, uint32_t size)
    {
        m_gpu.flush();
        auto *mapped = static_cast<uint8_t *>(m_gpu.map_vram_write(0, kVram));
        GSRegisters priv{};
        GS fallback;
        fallback.init(mapped, kVram, &priv);
        fallback.uploadImageNative(regs[0], regs[1], regs[2], regs[3], data, size);
        m_gpu.end_vram_write(0, kVram);
        m_stats.nativeFallbacks++;
    }

    void onGifPacket(const uint8_t *data, uint32_t sizeBytes) override
    {
        if (!m_asyncEnabled)
        {
            onGifPacketImpl(data, sizeBytes);
            return;
        }
        bool wake = false;
        {
            std::unique_lock<std::mutex> lk(m_qMutex);
            if (m_frontBuf.size() + 5 + sizeBytes > kMaxQueueBytes)
            {
                m_qCv.notify_one();
                m_qSpaceCv.wait(lk, [this, sizeBytes]() {
                    return m_frontBuf.size() + 5 + sizeBytes <= kMaxQueueBytes || m_frontBuf.empty() || m_workerStop;
                });
            }
            const uint8_t op = static_cast<uint8_t>(QueueOp::GifPacket);
            const size_t old = m_frontBuf.size();
            m_frontBuf.resize(old + 5 + sizeBytes);
            uint8_t *dst = m_frontBuf.data() + old;
            dst[0] = op;
            std::memcpy(dst + 1, &sizeBytes, 4);
            std::memcpy(dst + 5, data, sizeBytes);
            wake = m_workerSleeping && (m_frontBuf.size() >= 65536u);
        }
        if (wake)
            m_qCv.notify_one();
    }

    void onGifPacketImpl(const uint8_t *data, uint32_t sizeBytes)
    {
        const bool timeThis = m_profEnabled || (diagBattle());
        const auto t0 = timeThis ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (!ensureInit())
            return;
        // Mesma inspeção de tags do replay: IMAGE parcial vai pelo fallback.
        auto load64 = [&](size_t at) { uint64_t v; std::memcpy(&v, data + at, 8); return v; };
        uint64_t *regs = m_xferRegs;
        size_t segStart = 0, off = 0;
        bool routed = false;
        auto checkTrxDir = [&](uint64_t val, size_t atOff) -> bool {
            regs[3] = val;
            const uint32_t xdir = regs[3] & 3;
            const uint32_t spsm = (regs[0] >> 24) & 63;
            const uint32_t dpsm = (regs[0] >> 56) & 63;
            if ((xdir == 1 && !bitsPerPixel(spsm)) || (xdir == 2 && (!bitsPerPixel(spsm) || !bitsPerPixel(dpsm))))
            {
                static int badCount = 0;
                if (++badCount <= 10)
                {
                    std::fprintf(stderr,
                                 "[edo-gs] BAD TRXDIR #%d xdir=%u spsm=%u dpsm=%u bitblt=0x%llx trxpos=0x%llx trxreg=0x%llx pktSize=%u off=%zu\n",
                                 badCount, xdir, spsm, dpsm,
                                 (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2],
                                 sizeBytes, atOff);
                    const size_t dumpN = std::min<size_t>(sizeBytes, 64);
                    std::fprintf(stderr, "[edo-gs] pkt[0..%zu]:", dumpN);
                    for (size_t k = 0; k < dumpN; k += 4)
                    {
                        uint32_t w;
                        std::memcpy(&w, data + k, 4);
                        std::fprintf(stderr, " %08X", w);
                    }
                    std::fprintf(stderr, "\n");
                }
                return false;
            }
            return true;
        };
        while (off + 16 <= sizeBytes)
        {
            const uint64_t tagLo = load64(off), tagHi = load64(off + 8);
            const uint32_t nloop = tagLo & 0x7fff;
            const unsigned flg = (tagLo >> 58) & 3;
            uint32_t nreg = (tagLo >> 60) & 0xf;
            if (!nreg)
                nreg = 16;
            off += 16;
            if (flg == 0)
            {
                const uint64_t regMask = (nreg == 16u) ? ~0ull : ((1ull << (nreg * 4u)) - 1ull);
                const uint64_t adXor = (tagHi ^ 0xEEEEEEEEEEEEEEEEull) | ~regMask;
                const bool hasAd = (((adXor - 0x1111111111111111ull) & ~adXor & 0x8888888888888888ull) != 0ull);
                const size_t totalQwords = static_cast<size_t>(nloop) * nreg;
                if (!hasAd)
                {
                    const size_t payloadBytes = totalQwords * 16;
                    off += (payloadBytes <= sizeBytes - off) ? payloadBytes : ((sizeBytes - off) & ~size_t(15));
                }
                else if (nreg == 1)
                {
                    for (uint32_t i = 0; i < nloop && off + 16 <= sizeBytes; ++i, off += 16)
                    {
                        const uint64_t addr = load64(off + 8) & 0xff;
                        if (addr >= 0x50 && addr <= 0x52)
                            regs[addr - 0x50] = load64(off);
                        else if (addr == 0x53 && !checkTrxDir(load64(off), off))
                            return;
                        else if (addr == 0x22 && m_diagEnabled)
                            noteScanmsk(load64(off), data, sizeBytes, off, tagLo, tagHi);
                    }
                }
                else
                {
                    uint32_t adMask = 0;
                    for (uint32_t r = 0; r < nreg; ++r)
                        if (((tagHi >> (r * 4)) & 0xf) == 0x0e)
                            adMask |= (1u << r);
                    for (uint32_t loop = 0; loop < nloop && off + 16 <= sizeBytes; ++loop)
                    {
                        for (uint32_t r = 0; r < nreg && off + 16 <= sizeBytes; ++r, off += 16)
                        {
                            if ((adMask >> r) & 1u)
                            {
                                const uint64_t addr = load64(off + 8) & 0xff;
                                if (addr >= 0x50 && addr <= 0x52)
                                    regs[addr - 0x50] = load64(off);
                                else if (addr == 0x53 && !checkTrxDir(load64(off), off))
                                    return;
                                else if (addr == 0x22 && m_diagEnabled)
                                    noteScanmsk(load64(off), data, sizeBytes, off, tagLo, tagHi);
                            }
                        }
                    }
                }
            }
            else if (flg == 1)
            {
                const uint32_t count = nloop * nreg;
                for (uint32_t loop = 0; loop < nloop && off + 8 <= sizeBytes; ++loop)
                {
                    for (uint32_t r = 0; r < nreg && off + 8 <= sizeBytes; ++r, off += 8)
                    {
                        const uint32_t regId = (tagHi >> (r * 4)) & 0xf;
                        if (regId == 0x0e && off + 8 <= sizeBytes)
                        {
                            // REGLIST A+D is invalid on PS2, ignore
                        }
                    }
                }
                if (count & 1)
                    off += 8;
            }
            else
            {
                const size_t tagStart = off - 16;
                uint32_t imageBytes = nloop * 16;
                const bool truncatedImage = (off + imageBytes > sizeBytes);
                if (truncatedImage)
                {
                    imageBytes = (sizeBytes - off) & ~uint32_t(15);
                }
                const unsigned bpp = bitsPerPixel((regs[0] >> 56) & 63);
                const uint64_t bits = (regs[2] & 0xfff) * ((regs[2] >> 32) & 0xfff) * bpp;
                if ((regs[3] & 3) == 0 && bpp && bits % 64)
                {
                    routed = true;
                    if (tagStart > segStart)
                        m_gpu.gif_transfer(1, data + segStart, tagStart - segStart);
                    if (imageBytes > 0)
                        cpuFallbackUpload(regs, data + off, imageBytes);
                    segStart = off + imageBytes;
                }
                else if (truncatedImage)
                {
                    // ps2_vif1_interpreter envia o restante da imagem em um novo pacote
                    // com GIFTag IMAGE sintetico. Ajuste/omita o GIFTag truncado aqui
                    // para manter o stream continuo do paraLLEl-GS perfeitamente alinhado.
                    routed = true;
                    if (tagStart > segStart)
                        m_gpu.gif_transfer(1, data + segStart, tagStart - segStart);
                    if (imageBytes > 0)
                    {
                        uint64_t patchedTag[2] = {
                            (tagLo & ~uint64_t(0x7FFF)) | static_cast<uint64_t>(imageBytes / 16),
                            tagHi
                        };
                        m_gpu.gif_transfer(1, patchedTag, 16);
                        m_gpu.gif_transfer(1, data + off, imageBytes);
                    }
                    segStart = off + imageBytes;
                }
                off += imageBytes;
            }
        }
        if (!routed)
            m_gpu.gif_transfer(1, data, sizeBytes);
        else if (segStart < sizeBytes)
            m_gpu.gif_transfer(1, data + segStart, sizeBytes - segStart);
        m_stats.gifPackets++;
        if (timeThis)
            m_profGifNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
    }

    void onRegister(uint8_t regAddr, uint64_t value) override
    {
        if (!m_asyncEnabled)
        {
            onRegisterImpl(regAddr, value);
            return;
        }
        bool wake = false;
        {
            std::lock_guard<std::mutex> lk(m_qMutex);
            const uint8_t op = static_cast<uint8_t>(QueueOp::Register);
            const size_t old = m_frontBuf.size();
            m_frontBuf.resize(old + 10);
            uint8_t *dst = m_frontBuf.data() + old;
            dst[0] = op;
            dst[1] = regAddr;
            std::memcpy(dst + 2, &value, 8);
            wake = m_workerSleeping && (m_frontBuf.size() >= 65536u);
        }
        if (wake)
            m_qCv.notify_one();
    }

    void onRegisterImpl(uint8_t regAddr, uint64_t value)
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (!ensureInit())
            return;
        if (regAddr >= 0x50 && regAddr <= 0x53)
            m_xferRegs[regAddr - 0x50] = value;
        else if (regAddr == 0x22 && m_diagEnabled)
            noteScanmsk(value, nullptr, 0, 0, 0, 0);
        m_gpu.write_register(ParallelGS::RegisterAddr(regAddr), value);
        if (regAddr == 0x53 && (value & 3) == 1)
        {
            const unsigned bpp = bitsPerPixel((m_xferRegs[0] >> 24) & 63);
            m_fifoTotal = ((m_xferRegs[2] & 0xfff) * ((m_xferRegs[2] >> 32) & 0xfff) * bpp) / 8;
            m_fifoQwords = m_fifoTotal / 16;
            m_fifoResidual.clear();
            m_fifoTailLoaded = false;
            m_fifoOracleReady = false;
        }
    }

    void onNativeUpload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg,
                        uint64_t trxdir, const uint8_t *data, uint32_t sizeBytes) override
    {
        if (!m_asyncEnabled)
        {
            onNativeUploadImpl(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
            return;
        }
        {
            std::unique_lock<std::mutex> lk(m_qMutex);
            if (m_frontBuf.size() + 37 + sizeBytes > kMaxQueueBytes)
            {
                m_qCv.notify_one();
                m_qSpaceCv.wait(lk, [this, sizeBytes]() {
                    return m_frontBuf.size() + 37 + sizeBytes <= kMaxQueueBytes || m_frontBuf.empty() || m_workerStop;
                });
            }
            const uint8_t op = static_cast<uint8_t>(QueueOp::NativeUpload);
            const uint64_t regs[4] = {bitbltbuf, trxpos, trxreg, trxdir};
            const size_t old = m_frontBuf.size();
            m_frontBuf.resize(old + 37 + sizeBytes);
            uint8_t *dst = m_frontBuf.data() + old;
            dst[0] = op;
            std::memcpy(dst + 1, regs, 32);
            std::memcpy(dst + 33, &sizeBytes, 4);
            std::memcpy(dst + 37, data, sizeBytes);
        }
        m_qCv.notify_one();
    }

    void onNativeUploadImpl(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg,
                            uint64_t trxdir, const uint8_t *data, uint32_t sizeBytes)
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (!ensureInit())
            return;
        const uint64_t regs[4] = {bitbltbuf, trxpos, trxreg, trxdir};
        for (unsigned i = 0; i < 4; i++)
            m_gpu.write_register(ParallelGS::RegisterAddr(0x50 + i), regs[i]);
        const unsigned bpp = bitsPerPixel((bitbltbuf >> 56) & 63);
        const uint64_t bits = (trxreg & 0xfff) * ((trxreg >> 32) & 0xfff) * bpp;
        if ((trxdir & 3) == 0 && bpp && bits % 64)
        {
            cpuFallbackUpload(regs, data, sizeBytes);
            return;
        }
        for (size_t offset = 0; offset < sizeBytes;)
        {
            size_t n = std::min<size_t>(sizeBytes - offset, 32767 * 16);
            std::vector<uint64_t> packet(2 + ((n + 15) / 16) * 2, 0);
            packet[0] = ((n + 15) / 16) | (uint64_t(1) << 15) | (uint64_t(2) << 58);
            std::memcpy(packet.data() + 2, data + offset, n);
            m_gpu.gif_transfer(1, packet.data(), packet.size() * 8);
            offset += n;
        }
    }

    void onLocalToHostRequest(uint32_t maxBytes) override
    {
        if (!m_asyncEnabled)
        {
            onLocalToHostRequestImpl(maxBytes);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_qMutex);
            const uint8_t op = static_cast<uint8_t>(QueueOp::LocalToHost);
            appendRaw(&op, 1);
            appendRaw(&maxBytes, 4);
        }
        drainQueue();
    }

    void onLocalToHostRequestImpl(uint32_t maxBytes)
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (!ensureInit())
            return;
        // Consome do FIFO GPU apenas para manter o estado do candidato em
        // sincronia; os bytes entregues ao EE continuam vindo do backend CPU.
        uint32_t served = 0;
        std::vector<uint8_t> scratch(maxBytes);
        while (served < maxBytes)
        {
            if (m_fifoResidual.empty())
            {
                if (m_fifoQwords)
                {
                    m_fifoResidual.resize(16);
                    m_gpu.read_transfer_fifo(m_fifoResidual.data(), 1);
                    m_fifoQwords--;
                }
                else if (!m_fifoTailLoaded)
                {
                    m_fifoTailLoaded = true;
                    const uint32_t tail = m_fifoTotal % 16;
                    if (!tail)
                        break;
                    // Cauda sub-qword: o candidato só entrega qwords. Reconstrói
                    // do oráculo CPU sobre a VRAM GPU sincronizada (replay).
                    if (!m_fifoOracleReady)
                    {
                        m_gpu.flush();
                        const auto *vram = static_cast<const uint8_t *>(m_gpu.map_vram_read(0, kVram));
                        m_fifoOracleVram.assign(vram, vram + kVram);
                        GSTransferCommand cmd{};
                        cmd.bitbltbuf.sbp = m_xferRegs[0] & 0x3fff;
                        cmd.bitbltbuf.sbw = (m_xferRegs[0] >> 16) & 0x3f;
                        cmd.bitbltbuf.spsm = (m_xferRegs[0] >> 24) & 0x3f;
                        cmd.bitbltbuf.dbp = (m_xferRegs[0] >> 32) & 0x3fff;
                        cmd.bitbltbuf.dbw = (m_xferRegs[0] >> 48) & 0x3f;
                        cmd.bitbltbuf.dpsm = (m_xferRegs[0] >> 56) & 0x3f;
                        cmd.trxpos.ssax = m_xferRegs[1] & 0x7ff;
                        cmd.trxpos.ssay = (m_xferRegs[1] >> 16) & 0x7ff;
                        cmd.trxpos.dsax = (m_xferRegs[1] >> 32) & 0x7ff;
                        cmd.trxpos.dsay = (m_xferRegs[1] >> 48) & 0x7ff;
                        cmd.trxpos.dir = (m_xferRegs[1] >> 59) & 3;
                        cmd.trxreg.rrw = m_xferRegs[2] & 0xfff;
                        cmd.trxreg.rrh = (m_xferRegs[2] >> 32) & 0xfff;
                        cmd.direction = 1;
                        m_fifoOracle.Initialize(m_fifoOracleVram.data(), kVram);
                        m_fifoOracle.BeginTransfer(cmd);
                        m_fifoOracleReady = true;
                    }
                    m_fifoResidual.assign(tail, 0);
                    std::vector<uint8_t> drain(m_fifoTotal - tail);
                    for (uint32_t drained = 0; drained < drain.size();)
                    {
                        uint32_t n = m_fifoOracle.ConsumeLocalToHostBytes(
                            drain.data() + drained, drain.size() - drained);
                        if (!n)
                            break;
                        drained += n;
                    }
                    for (uint32_t got = 0; got < tail;)
                    {
                        uint32_t n = m_fifoOracle.ConsumeLocalToHostBytes(
                            m_fifoResidual.data() + got, tail - got);
                        if (!n)
                            break;
                        got += n;
                    }
                }
                else
                    break;
            }
            uint32_t n = std::min<uint32_t>(m_fifoResidual.size(), maxBytes - served);
            std::memcpy(scratch.data() + served, m_fifoResidual.data(), n);
            m_fifoResidual.erase(m_fifoResidual.begin(), m_fifoResidual.begin() + n);
            served += n;
        }
        m_stats.fifoRequests++;
        m_stats.fifoBytes += served;
    }

    void onClear(uint32_t contextIndex, uint32_t rgba) override
    {
        if (!m_asyncEnabled)
        {
            onClearImpl(contextIndex, rgba);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_qMutex);
            const uint8_t op = static_cast<uint8_t>(QueueOp::Clear);
            appendRaw(&op, 1);
            appendRaw(&contextIndex, 4);
            appendRaw(&rgba, 4);
        }
        m_qCv.notify_one();
    }

    void onClearImpl(uint32_t contextIndex, uint32_t rgba)
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (!ensureInit())
            return;
        auto &state = m_gpu.get_register_state().ctx[contextIndex != 0];
        uint64_t f = state.frame.bits, s = state.scissor.bits;
        GSContext c{};
        c.frame.fbp = f & 511;
        c.frame.fbw = (f >> 16) & 63;
        c.frame.psm = (f >> 24) & 63;
        c.frame.fbmsk = f >> 32;
        c.scissor.x0 = s & 2047;
        c.scissor.x1 = (s >> 16) & 2047;
        c.scissor.y0 = (s >> 32) & 2047;
        c.scissor.y1 = (s >> 48) & 2047;
        c.fba = state.fba.bits;
        m_gpu.flush();
        auto *mapped = static_cast<uint8_t *>(m_gpu.map_vram_write(0, kVram));
        GSCpuBackend clear;
        clear.Initialize(mapped, kVram);
        clear.ClearFramebuffer(c, rgba);
        m_gpu.end_vram_write(0, kVram);
    }

    void onDirectWrite(uint32_t psm, uint32_t base, uint32_t bw,
                       uint32_t x, uint32_t y, uint32_t value) override
    {
        if (!m_asyncEnabled)
        {
            onDirectWriteImpl(psm, base, bw, x, y, value);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_qMutex);
            const uint8_t op = static_cast<uint8_t>(QueueOp::DirectWrite);
            const uint32_t args[6] = {psm, base, bw, x, y, value};
            appendRaw(&op, 1);
            appendRaw(args, sizeof(args));
        }
        m_qCv.notify_one();
    }

    void onDirectWriteImpl(uint32_t psm, uint32_t base, uint32_t bw,
                           uint32_t x, uint32_t y, uint32_t value)
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (!ensureInit())
            return;
        m_gpu.flush();
        auto *mapped = static_cast<uint8_t *>(m_gpu.map_vram_write(0, kVram));
        GSCpuBackend writer;
        writer.Initialize(mapped, kVram);
        writer.WriteVram(psm, base, bw, x, y, value);
        m_gpu.end_vram_write(0, kVram);
    }

    void onReset() override
    {
        if (!m_asyncEnabled)
        {
            onResetImpl();
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_qMutex);
            const uint8_t op = static_cast<uint8_t>(QueueOp::Reset);
            appendRaw(&op, 1);
        }
        drainQueue();
    }

    void onResetImpl()
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        if (m_ready)
            resetGpu();
    }

    void onLatch() override
    {
        const GSRegisters &src = m_runtime.memory().gs();
        LatchPrivRegs priv{
            src.smode1, src.pmode, src.smode2, src.dispfb1,
            src.display1, src.dispfb2, src.display2, src.bgcolor};
        if (!m_asyncEnabled)
        {
            onLatchImpl(priv);
            return;
        }
        {
            std::unique_lock<std::mutex> lk(m_qMutex);
            if (m_pendingLatches >= kMaxPendingLatches)
            {
                m_qCv.notify_one();
                m_qSpaceCv.wait(lk, [this]() {
                    return m_pendingLatches < kMaxPendingLatches || m_workerStop;
                });
            }
            const uint8_t op = static_cast<uint8_t>(QueueOp::Latch);
            appendRaw(&op, 1);
            appendRaw(&priv, sizeof(priv));
            ++m_pendingLatches;
        }
        m_qCv.notify_one();
    }

    void onLatchImpl(const LatchPrivRegs &priv)
    {
        const bool timeLatch = diagBattle();
        const auto tl0 = timeLatch ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        bool submitted = false;
        size_t consumeSlot = kReadbackSlots;
        {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            if (!ensureInit())
                return;
            auto &p = m_gpu.get_priv_register_state();
            std::memcpy(&p.smode1, &priv.smode1, 8);
            std::memcpy(&p.pmode, &priv.pmode, 8);
            std::memcpy(&p.smode2, &priv.smode2, 8);
            std::memcpy(&p.dispfb1, &priv.dispfb1, 8);
            auto normalizeDisplay = [](uint64_t disp) -> uint64_t {
                const uint32_t dw = static_cast<uint32_t>((disp >> 32) & 0xFFFu) + 1u;
                const uint32_t magh = static_cast<uint32_t>((disp >> 23) & 0xFu);
                if (magh == 0u && dw >= 256u && dw <= 640u)
                {
                    // ps2_stubs::sceGsSetDefDispEnv grava MAGH=0 e DW=w-1; no hardware PS2
                    // real (FUN_0014f878), MAGH=(w+2559)/w - 1 e DW=w*(MAGH+1)-1 (ex: 512 -> MAGH=4, DW=2559).
                    const uint32_t scale = (dw + 2559u) / dw;
                    const uint64_t newMagh = static_cast<uint64_t>(scale - 1u) & 0xFu;
                    const uint64_t newDw = static_cast<uint64_t>(dw * scale - 1u) & 0xFFFu;
                    disp &= ~((0xFull << 23) | (0xFFFull << 32));
                    disp |= (newMagh << 23) | (newDw << 32);
                }
                return disp;
            };
            const uint64_t normDisp1 = normalizeDisplay(priv.display1);
            const uint64_t normDisp2 = normalizeDisplay(priv.display2);
            std::memcpy(&p.display1, &normDisp1, 8);
            std::memcpy(&p.dispfb2, &priv.dispfb2, 8);
            std::memcpy(&p.display2, &normDisp2, 8);
            std::memcpy(&p.bgcolor, &priv.bgcolor, 8);
            ParallelGS::VSyncInfo info{};
            info.phase = m_stats.latches & 1;
            info.dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            info.dst_stage = VK_PIPELINE_STAGE_2_COPY_BIT;
            info.dst_access = VK_ACCESS_2_TRANSFER_READ_BIT;
            info.force_progressive = true;
            info.anti_blur = true;
            info.adapt_to_internal_horizontal_resolution = true;
            // The scanout samples VRAM and requires pending GS work to be submitted.
            m_gpu.flush();
            auto scanout = m_gpu.vsync(info);
            if (m_diagEnabled && (m_stats.latches == 100 || m_stats.latches == 2800 || m_stats.latches == 3100 ||
                                  priv.smode2 != m_lastDiagSmode2 || priv.pmode != m_lastDiagPmode))
            {
                m_lastDiagSmode2 = priv.smode2;
                m_lastDiagPmode = priv.pmode;
                std::fprintf(stderr,
                             "[edo-diag:gs] latch=%llu smode1=0x%llx smode2=0x%llx pmode=0x%llx dispfb1=0x%llx disp1=0x%llx dispfb2=0x%llx disp2=0x%llx scanout=%ux%u(intW=%u,interlaced=%d) scanmskWrites=%llu lastScanmsk=0x%llx\n",
                             (unsigned long long)m_stats.latches,
                             (unsigned long long)priv.smode1, (unsigned long long)priv.smode2,
                             (unsigned long long)priv.pmode,
                             (unsigned long long)priv.dispfb1, (unsigned long long)priv.display1,
                             (unsigned long long)priv.dispfb2, (unsigned long long)priv.display2,
                             scanout.image ? scanout.image->get_width() : 0u,
                             scanout.image ? scanout.image->get_height() : 0u,
                             scanout.internal_width, scanout.interlaced ? 1 : 0,
                             (unsigned long long)m_diagScanmskWrites, (unsigned long long)m_diagLastScanmsk);
            }
            if (scanout.image)
            {
                if (++m_stats.scanoutImages == 1)
                    std::fprintf(stderr, "[dra2-gs] primeiro scanout %ux%u smode1=0x%llx\n",
                                 scanout.image->get_width(), scanout.image->get_height(),
                                 (unsigned long long)priv.smode1);
                if (m_present)
                {
                    submitted = enqueueReadbackUnlocked(scanout);
                    if (submitted)
                    {
                        const size_t prevSlot = (m_readbackWriteIdx + kReadbackSlots - 1) % kReadbackSlots;
                        const size_t olderSlot = m_readbackWriteIdx;
                        if (m_readbackRing[olderSlot].pending)
                            consumeSlot = olderSlot;
                        else if (m_stats.presentedFrames == 0 && m_readbackRing[prevSlot].pending)
                            consumeSlot = prevSlot;
                    }
                }
            }
            else
                m_stats.emptyScanouts++;
            m_stats.latches++;
            if (m_stats.latches % 300 == 0)
                std::fprintf(stderr,
                             "[dra2-gs] shadow latches=%llu gif=%llu nativeFallbacks=%llu fifoReq=%llu fifoBytes=%llu scanoutImages=%llu emptyScanouts=%llu presented=%llu readbackFailures=%llu\n",
                             (unsigned long long)m_stats.latches, (unsigned long long)m_stats.gifPackets,
                             (unsigned long long)m_stats.nativeFallbacks, (unsigned long long)m_stats.fifoRequests,
                             (unsigned long long)m_stats.fifoBytes,
                             (unsigned long long)m_stats.scanoutImages, (unsigned long long)m_stats.emptyScanouts,
                             (unsigned long long)m_stats.presentedFrames, (unsigned long long)m_stats.readbackFailures);
        }
        if (timeLatch)
            m_profLatchNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tl0).count(), std::memory_order_relaxed);
        // Espera da fence, downsample e publicação rodam fora de m_mutex para
        // não travar a GameThread durante o readback do scanout.
        if (consumeSlot < kReadbackSlots)
            finishReadback(consumeSlot);
    }

    struct ReadbackSlot
    {
        Vulkan::BufferHandle buffer;
        Vulkan::Fence fence;
        size_t bytes = 0;
        uint32_t width = 0, height = 0, internalWidth = 0;
        bool pending = false;
    };

    bool enqueueReadbackUnlocked(const ParallelGS::ScanoutResult &scanout)
    {
        const auto &image = *scanout.image;
        if (image.get_format() != VK_FORMAT_R8G8B8A8_UNORM)
        {
            m_stats.readbackFailures++;
            return false;
        }
        auto &slot = m_readbackRing[m_readbackWriteIdx];
        if (slot.pending && slot.fence)
        {
            slot.fence->wait();
            slot.fence.reset();
            slot.pending = false;
        }
        const uint32_t w = image.get_width(), h = image.get_height();
        const size_t bytes = static_cast<size_t>(w) * h * 4;
        if (!slot.buffer || slot.bytes != bytes)
        {
            Vulkan::BufferCreateInfo bufferInfo{};
            bufferInfo.size = bytes;
            bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            bufferInfo.domain = Vulkan::BufferDomain::CachedHost;
            slot.buffer = m_device.create_buffer(bufferInfo);
            slot.bytes = bytes;
            if (!slot.buffer)
            {
                m_stats.readbackFailures++;
                return false;
            }
        }
        auto cmd = m_device.request_command_buffer();
        cmd->copy_image_to_buffer(*slot.buffer, image, 0, {}, {w, h, 1}, 0, 0,
                                  {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
        cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        m_device.submit(cmd, &slot.fence);
        slot.width = w;
        slot.height = h;
        slot.internalWidth = scanout.internal_width;
        slot.pending = true;
        m_readbackWriteIdx = (m_readbackWriteIdx + 1) % kReadbackSlots;
        return true;
    }

    void finishReadback(size_t slotIdx)
    {
        const bool timeRb = diagBattle();
        const auto tr0 = timeRb ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        auto &slot = m_readbackRing[slotIdx];
        if (!slot.pending || !slot.buffer)
            return;
        if (slot.fence)
        {
            slot.fence->wait();
            slot.fence.reset();
        }
        const auto tr1 = timeRb ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (timeRb)
            m_profFenceNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(tr1 - tr0).count(), std::memory_order_relaxed);
        slot.pending = false;

        const auto *rgba = static_cast<const uint8_t *>(
            m_device.map_host_buffer(*slot.buffer, Vulkan::MEMORY_ACCESS_READ_BIT));
        if (!rgba)
        {
            m_stats.readbackFailures++;
            return;
        }
        const uint32_t w = slot.width, h = slot.height;
        const GSRegisters &priv = m_runtime.memory().gs();
        const uint64_t activeDisp = (priv.pmode & 1u) ? priv.display1 : priv.display2;
        const uint32_t dispDw = static_cast<uint32_t>((activeDisp >> 32) & 0xFFFu) + 1u;
        const uint32_t dispMagh = static_cast<uint32_t>((activeDisp >> 23) & 0xFu) + 1u;
        const uint32_t dispW = dispDw / dispMagh;
        uint32_t targetW = (slot.internalWidth && slot.internalWidth < w)
                               ? slot.internalWidth : w;
        const bool isFirst = (m_stats.presentedFrames == 0);
        uint64_t rgbSum = 0;
        uint32_t outW = w;
        if (w > 640u && dispW >= 256u && dispW <= 640u && dispMagh == 1u)
        {
            // Quando MAGH=0 (1x), o paraLLEl-GS renderiza os dispW pixels ativos
            // no canto esquerdo da imagem de scanout (ex: 512 de 2560) com padding preto a direita.
            m_presentScratch.resize(static_cast<size_t>(dispW) * h * 4);
            for (uint32_t y = 0; y < h; y++)
            {
                const uint8_t *src = rgba + static_cast<size_t>(y) * w * 4;
                uint8_t *dst = m_presentScratch.data() + static_cast<size_t>(y) * dispW * 4;
                for (uint32_t x = 0; x < dispW; x++)
                {
                    dst[x * 4 + 0] = src[x * 4 + 0];
                    dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 2];
                    dst[x * 4 + 3] = 0xff;
                }
            }
            outW = dispW;
        }
        else if (targetW < w && targetW && w % targetW == 0)
        {
            const uint32_t factor = w / targetW;
            m_presentScratch.resize(static_cast<size_t>(targetW) * h * 4);
            if (factor == 4)
            {
                for (uint32_t y = 0; y < h; y++)
                {
                    const uint8_t *src = rgba + static_cast<size_t>(y) * w * 4;
                    uint8_t *dst = m_presentScratch.data() + static_cast<size_t>(y) * targetW * 4;
                    for (uint32_t x = 0; x < targetW; x++)
                    {
                        const uint8_t *p = src + x * 16;
                        const uint8_t r = static_cast<uint8_t>((uint32_t(p[0]) + p[4] + p[8] + p[12]) >> 2);
                        const uint8_t g = static_cast<uint8_t>((uint32_t(p[1]) + p[5] + p[9] + p[13]) >> 2);
                        const uint8_t b = static_cast<uint8_t>((uint32_t(p[2]) + p[6] + p[10] + p[14]) >> 2);
                        dst[x * 4 + 0] = r;
                        dst[x * 4 + 1] = g;
                        dst[x * 4 + 2] = b;
                        dst[x * 4 + 3] = 0xff;
                    }
                }
            }
            else
            {
                for (uint32_t y = 0; y < h; y++)
                    for (uint32_t x = 0; x < targetW; x++)
                    {
                        uint32_t r = 0, g = 0, b = 0;
                        const uint8_t *p = rgba + (static_cast<size_t>(y) * w + x * factor) * 4;
                        for (uint32_t k = 0; k < factor; k++)
                        {
                            r += p[k * 4 + 0];
                            g += p[k * 4 + 1];
                            b += p[k * 4 + 2];
                        }
                        uint8_t *dst = m_presentScratch.data() + (static_cast<size_t>(y) * targetW + x) * 4;
                        dst[0] = static_cast<uint8_t>(r / factor);
                        dst[1] = static_cast<uint8_t>(g / factor);
                        dst[2] = static_cast<uint8_t>(b / factor);
                        dst[3] = 0xff;
                    }
            }
            outW = targetW;
        }
        else
        {
            m_presentScratch.resize(slot.bytes);
            for (size_t i = 0; i + 3 < slot.bytes; i += 4)
            {
                m_presentScratch[i + 0] = rgba[i + 0];
                m_presentScratch[i + 1] = rgba[i + 1];
                m_presentScratch[i + 2] = rgba[i + 2];
                m_presentScratch[i + 3] = 0xff;
            }
            outW = w;
        }
        m_device.unmap_host_buffer(*slot.buffer, Vulkan::MEMORY_ACCESS_READ_BIT);

        if (isFirst)
        {
            for (size_t i = 0; i + 3 < m_presentScratch.size(); i += 4)
                rgbSum += m_presentScratch[i] + m_presentScratch[i + 1] + m_presentScratch[i + 2];
            std::fprintf(stderr, "[dra2-gs] primeiro quadro GPU apresentado %ux%u (out=%ux%u) brilho médio=%llu\n",
                         w, h, outW, h,
                         (unsigned long long)(m_presentScratch.empty() ? 0
                            : rgbSum / (m_presentScratch.size() / 4 * 3)));
        }
        static const char *dumpPath = std::getenv("EDO_DUMP_FRAME");
        static const uint64_t dumpFrameNum = [] {
            const char *v = std::getenv("EDO_DUMP_FRAME_NUM");
            return (v && *v) ? std::strtoull(v, nullptr, 10) : 720ull;
        }();
        if (dumpPath && *dumpPath && m_stats.presentedFrames == dumpFrameNum)
        {
            if (FILE *fp = std::fopen(dumpPath, "wb"))
            {
                std::fprintf(fp, "P6\n%u %u\n255\n", outW, h);
                for (size_t i = 0; i + 3 < m_presentScratch.size(); i += 4)
                    std::fwrite(&m_presentScratch[i], 1, 3, fp);
                std::fclose(fp);
                std::fprintf(stderr, "[edo-gs] frame #%llu salvo em %s (%ux%u)\n",
                             (unsigned long long)m_stats.presentedFrames, dumpPath, outW, h);
            }
        }
        static const bool traceFrames = std::getenv("EDO_TRACE_SCANOUT") != nullptr;
        if (traceFrames)
        {
            // Hash the pixels published to the window, after downsampling.
            uint64_t hash = 14695981039346656037ull;
            for (size_t i = 0; i < m_presentScratch.size(); ++i)
            {
                hash ^= m_presentScratch[i];
                hash *= 1099511628211ull;
            }
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
            std::fprintf(stderr, "[dra2-scanout] us=%lld frame=%llu size=%ux%u hash=%016llx\n",
                         static_cast<long long>(us),
                         static_cast<unsigned long long>(m_stats.presentedFrames),
                         outW, h, static_cast<unsigned long long>(hash));
        }
        {
            std::lock_guard<std::mutex> plock(m_presentMutex);
            m_presentFrame.swap(m_presentScratch);
            m_presentWidth = outW;
            m_presentHeight = h;
        }
        if (timeRb)
            m_profCopyNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tr1).count(), std::memory_order_relaxed);
        m_stats.presentedFrames++;
        if (m_profEnabled || (diagBattle()))
        {
            static auto lastT = std::chrono::steady_clock::now();
            static uint64_t lastPres = 0, lastGif = 0;
            const auto now = std::chrono::steady_clock::now();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastT).count();
            if (ms >= 1000)
            {
                const uint64_t dp = m_stats.presentedFrames - lastPres;
                const uint64_t dg = m_stats.gifPackets - lastGif;
                const uint64_t gifNs = m_profGifNs.exchange(0, std::memory_order_relaxed);
                const uint64_t latchNs = m_profLatchNs.exchange(0, std::memory_order_relaxed);
                const uint64_t fenceNs = m_profFenceNs.exchange(0, std::memory_order_relaxed);
                const uint64_t copyNs = m_profCopyNs.exchange(0, std::memory_order_relaxed);
                std::fprintf(stderr, "[DEBUG-prof:gs] fps=%.1f gif/s=%llu gif_ms=%.1f latch_ms=%.1f fence_ms=%.1f copy_ms=%.1f total_pres=%llu total_gif=%llu\n",
                             dp * 1000.0 / ms, (unsigned long long)(dg * 1000 / ms),
                             gifNs / 1e6, latchNs / 1e6, fenceNs / 1e6, copyNs / 1e6,
                             (unsigned long long)m_stats.presentedFrames,
                             (unsigned long long)m_stats.gifPackets);
                lastT = now;
                lastPres = m_stats.presentedFrames;
                lastGif = m_stats.gifPackets;
            }
        }
    }

    bool skipCpuRaster() const override { return m_present; }

    bool saveLatestFramePPM(const char *path)
    {
        if (!path || !*path)
            return false;
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        {
            std::lock_guard<std::mutex> plock(m_presentMutex);
            if (m_presentFrame.empty() || m_presentWidth == 0 || m_presentHeight == 0)
                return false;
            rgba = m_presentFrame;
            w = m_presentWidth;
            h = m_presentHeight;
        }
        std::FILE *fp = std::fopen(path, "wb");
        if (!fp)
            return false;
        std::fprintf(fp, "P6\n%u %u\n255\n", w, h);
        for (size_t i = 0; i + 3 < rgba.size(); i += 4)
            std::fwrite(&rgba[i], 1, 3, fp);
        std::fclose(fp);
        return true;
    }

    bool copyPresentationFrame(std::vector<uint8_t> &outPixels, uint32_t &outWidth,
                               uint32_t &outHeight) override
    {
        std::lock_guard<std::mutex> plock(m_presentMutex);
        if (!m_present || m_presentFrame.empty() || !m_presentWidth || !m_presentHeight)
            return false;
        outPixels = m_presentFrame;
        outWidth = m_presentWidth;
        outHeight = m_presentHeight;
        return true;
    }

    struct Stats { uint64_t gifPackets = 0, nativeFallbacks = 0, fifoRequests = 0, fifoBytes = 0, latches = 0, scanoutImages = 0, emptyScanouts = 0, presentedFrames = 0, readbackFailures = 0; } m_stats;

private:
    static constexpr size_t kReadbackSlots = 2;
    PS2Runtime &m_runtime;
    bool m_present = false;
    std::mutex m_presentMutex;
    std::vector<uint8_t> m_presentFrame;
    std::vector<uint8_t> m_presentScratch;
    uint32_t m_presentWidth = 0, m_presentHeight = 0;
    ReadbackSlot m_readbackRing[kReadbackSlots];
    size_t m_readbackWriteIdx = 0;
    Vulkan::Context m_context;
    Vulkan::Device m_device;
    ParallelGS::GSInterface m_gpu;
    bool m_ready = false, m_failed = false;
    std::recursive_mutex m_mutex;
    uint64_t m_xferRegs[4] = {};
    uint32_t m_fifoTotal = 0, m_fifoQwords = 0;
    std::vector<uint8_t> m_fifoResidual;
    std::vector<uint8_t> m_fifoOracleVram;
    GSCpuBackend m_fifoOracle;
    bool m_fifoOracleReady = false;
    bool m_fifoTailLoaded = false;
    bool m_profEnabled = [] { const char *v = std::getenv("EDO_PROF_MATCH"); return v && *v && *v != '0'; }();
    bool m_diagEnabled = [] { const char *v = std::getenv("EDO_DIAG_GS"); return v && *v && *v != '0'; }();
    bool diagBattle() const { return m_diagEnabled && g_edoDiagBattleActive.load(std::memory_order_relaxed); }
    std::atomic<uint64_t> m_profGifNs{0};
    std::atomic<uint64_t> m_profLatchNs{0};
    std::atomic<uint64_t> m_profFenceNs{0};
    std::atomic<uint64_t> m_profCopyNs{0};
    uint64_t m_lastDiagSmode2 = ~0ull, m_lastDiagPmode = ~0ull;
    uint64_t m_diagScanmskWrites = 0, m_diagLastScanmsk = 0;
    bool m_asyncEnabled = true;
    std::mutex m_qMutex;
    std::condition_variable m_qCv;
    std::condition_variable m_qSpaceCv;
    std::condition_variable m_qDrainedCv;
    std::vector<uint8_t> m_frontBuf;
    std::vector<uint8_t> m_backBuf;
    bool m_workerStop = false;
    bool m_workerSleeping = false;
    bool m_workerBusy = false;
    uint32_t m_pendingLatches = 0;
    std::thread m_workerThread;
    void noteScanmsk(uint64_t v, const uint8_t *data, uint32_t sizeBytes, size_t atOff, uint64_t tagLo, uint64_t tagHi)
    {
        ++m_diagScanmskWrites;
        m_diagLastScanmsk = v;
        if (m_diagScanmskWrites <= 16)
        {
            std::fprintf(stderr, "[edo-diag:scanmsk] #%llu val=0x%llx latch=%llu pktSize=%u off=%zu tagLo=0x%llx tagHi=0x%llx\n",
                         (unsigned long long)m_diagScanmskWrites, (unsigned long long)v,
                         (unsigned long long)m_stats.latches, sizeBytes, atOff,
                         (unsigned long long)tagLo, (unsigned long long)tagHi);
            if (data && sizeBytes > 0)
            {
                const size_t n = std::min<size_t>(sizeBytes, 128);
                std::fprintf(stderr, "[edo-diag:scanmsk] pkt[0..%zu]:", n);
                for (size_t k = 0; k < n; k += 4)
                {
                    uint32_t w;
                    std::memcpy(&w, data + k, 4);
                    std::fprintf(stderr, " %08X", w);
                }
                std::fprintf(stderr, "\n");
            }
        }
    }
};
ShadowSink *g_sink = nullptr;
} // namespace

namespace edo_parallel_gs
{
bool installIfRequested(PS2Runtime &runtime)
{
    const char *backend = std::getenv("EDO_GS_BACKEND");
    const bool present = backend && !std::strcmp(backend, "gpu-present");
    if (!present && (!backend || std::strcmp(backend, "gpu-shadow")))
        return false;
    static ShadowSink sink(runtime, present);
    g_sink = &sink;
    runtime.gs().setGifSink(&sink);
    std::fprintf(stderr, "[dra2-gs] EDO_GS_BACKEND=%s: sink instalado\n", backend);
    return true;
}

bool saveLatestFramePPM(const char *path)
{
    return g_sink ? g_sink->saveLatestFramePPM(path) : false;
}
} // namespace edo_parallel_gs
