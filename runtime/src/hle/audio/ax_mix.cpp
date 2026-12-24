#if defined(__PPC__)
extern "C" long xsdk_thread_move(unsigned int hardware_thread);
#endif
#include "ax_dsp.h"
#include "xenon/xenon_fx.h"
XN_FX(fx_801A39C0);

std::atomic<uint64_t> g_axFxWaitNs{0};   // the game waiting for it
std::atomic<uint64_t> g_axFxNs{0};   // the reverb, on the worker
static bool g_fxInline = false;   // zfxinline.txt: on the game thread

#include "ax_internal.h"

#include "abi_bridge.h"
#include "audio_backend.h"
#include "ax_mix_kernels.h"
#include "isa/big_endian.h"
#include "memory.h"
#include "ppc_runtime.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <utility>

#include <atomic>
#include <chrono>

#if defined(__PPC__)
// the SDK's reverb (fx_801A39C0, AXFXReverbHi's callback) in native code: the same
// single-precision operations in the same order (the build has -ffp-contract=off), on host
// pointers instead of a guest load/store per access. Guest memory and the Xenon are both
// big-endian, so the state and the delay lines are read in place. False: the guest's code
// runs instead (a bus send or return in use, or anything that doesn't resolve). zfxnative0.txt: off.
namespace NativeReverb {
inline int32_t Fctiwz(float v) {
    const double d = v;
    if (d != d || d <= -2147483649.0) return INT32_MIN;
    if (d >= 2147483648.0) return INT32_MAX;
    return static_cast<int32_t>(d);
}
inline float* Line(uint32_t addr, uint32_t len) {
    if (len == 0) return nullptr;
    return reinterpret_cast<float*>(Memory::GetPointer(addr, static_cast<size_t>(len) * 4));
}
bool Run(uint32_t st, int32_t* io0, int32_t* io1, int32_t* io2) {
    static const bool on = [] { FILE* f = std::fopen("game:/zfxnative0.txt", "rb"); if (f) { std::fclose(f); return false; } return true; }();
    if (!on) return false;
    uint8_t* const s = Memory::GetPointer(st, 328);
    const uint8_t* const k = Memory::GetPointer(0x8042E21Cu, 16);
    if (!s || !k) return false;
    auto U = [s](uint32_t o) -> uint32_t& { return *reinterpret_cast<uint32_t*>(s + o); };
    auto F = [s](uint32_t o) -> float& { return *reinterpret_cast<float*>(s + o); };
    if (U(268) != 0) { U(268) &= ~2u; return true; }
    if (U(312) != 0 || U(316) != 0) return false;
    const float K3 = *reinterpret_cast<const float*>(k), K0 = *reinterpret_cast<const float*>(k + 4),
                K1 = *reinterpret_cast<const float*>(k + 8), K2 = *reinterpret_cast<const float*>(k + 12);
    const uint32_t eLen = U(24), pLen = U(60);
    const uint32_t cLen[3] = {U(116), U(120), U(124)}, aLen[2] = {U(184), U(188)};
    uint32_t e0 = U(12), e1 = U(16), e2 = U(20), pi = U(56), ci[3] = {U(104), U(108), U(112)}, ai[2] = {U(176), U(180)};
    if (e0 >= eLen || e1 >= eLen || e2 >= eLen || (pLen && pi >= pLen)) return false;
    for (int j = 0; j < 3; ++j) if (ci[j] >= cLen[j]) return false;
    for (int j = 0; j < 2; ++j) if (ai[j] >= aLen[j]) return false;
    float *early[3], *pre[3] = {}, *comb[3][3], *ap1[3], *ap2[3], *ap3[3];
    uint32_t a3i[3], a3Len[3];
    for (uint32_t ch = 0; ch < 3; ++ch) {
        if (!(early[ch] = Line(U(0 + 4 * ch), eLen))) return false;
        if (pLen && !(pre[ch] = Line(U(44 + 4 * ch), pLen))) return false;
        for (uint32_t j = 0; j < 3; ++j) if (!(comb[ch][j] = Line(U(68 + 12 * ch + 4 * j), cLen[j]))) return false;
        if (!(ap1[ch] = Line(U(152 + 8 * ch), aLen[0])) || !(ap2[ch] = Line(U(156 + 8 * ch), aLen[1]))) return false;
        a3Len[ch] = U(224 + 4 * ch); a3i[ch] = U(212 + 4 * ch);
        if (a3i[ch] >= a3Len[ch] || !(ap3[ch] = Line(U(200 + 4 * ch), a3Len[ch]))) return false;
    }
    const float f1 = F(264), f4 = K0 - f1, f5 = K1 * F(308), f6 = K2 * F(300), f3 = F(248);
    const float c32 = F(32), c36 = F(36), c40 = F(40), cc[3] = {F(140), F(144), F(148)};
    const float outScale = F(320);
    float lp[3] = {F(252), F(256), F(260)};
    int32_t* const io[3] = {io0, io1, io2};
    for (uint32_t i = 0; i < 96; ++i) {
        float t[3];
        for (uint32_t ch = 0; ch < 3; ++ch) {
            const float x = static_cast<float>(io[ch][i]);
            float* const e = early[ch];
            const float ea = c32 * e[e0], eb = c36 * e[e1], ec = e[e2];
            e[e2] = x;
            float er = ea + eb;
            er = c40 * ec + er;
            float in;
            if (pLen) { in = pre[ch][pi]; pre[ch][pi] = x; } else in = x;
            float sum = K3;
            for (uint32_t j = 0; j < 3; ++j) {
                float* const c = comb[ch][j];
                const float v = c[ci[j]];
                const float fb = v * cc[j];
                sum = sum + v;
                c[ci[j]] = in + fb;
            }
            float v = ap1[ch][ai[0]];
            float w = v * f3; w = sum + w; ap1[ch][ai[0]] = w; w = w * f3;
            float y = v - w;
            v = ap2[ch][ai[1]];
            w = v * f3; w = y + w; ap2[ch][ai[1]] = w; w = w * f3;
            y = v - w;
            const float l1 = f1 * lp[ch], l2 = f4 * y;
            const float l = l2 + l1;
            lp[ch] = l;
            v = ap3[ch][a3i[ch]];
            w = v * f3; w = l + w; ap3[ch][a3i[ch]] = w; w = w * f3;
            if (++a3i[ch] >= a3Len[ch]) a3i[ch] = 0;
            const float o = v - w;
            const float om = o * f5;
            t[ch] = om + er;
        }
        const float s12 = t[1] + t[2], s02 = t[0] + t[2], s01 = t[0] + t[1];
        const float m12 = s12 * f6, m02 = s02 * f6, m01 = s01 * f6;
        const float L = t[0] + m12, R = t[1] + m02, Sv = t[2] + m01;
        io[0][i] = Fctiwz(L * outScale);
        io[1][i] = Fctiwz(R * outScale);
        io[2][i] = Fctiwz(Sv * outScale);
        if (++e0 >= eLen) e0 = 0;
        if (++e1 >= eLen) e1 = 0;
        if (++e2 >= eLen) e2 = 0;
        if (pLen && ++pi >= pLen) pi = 0;
        for (uint32_t j = 0; j < 3; ++j) if (++ci[j] >= cLen[j]) ci[j] = 0;
        for (uint32_t j = 0; j < 2; ++j) if (++ai[j] >= aLen[j]) ai[j] = 0;
    }
    U(12) = e0; U(16) = e1; U(20) = e2; U(56) = pi;
    U(104) = ci[0]; U(108) = ci[1]; U(112) = ci[2]; U(176) = ai[0]; U(180) = ai[1];
    for (uint32_t ch = 0; ch < 3; ++ch) { U(212 + 4 * ch) = a3i[ch]; F(252 + 4 * ch) = lp[ch]; }
    return true;
}
// The self-check's snapshot: the state, the three blocks and every delay line Run touches.
struct Snap { std::vector<std::pair<uint8_t*, std::vector<uint8_t>>> parts; };
inline void Keep(Snap& sn, uint8_t* p, size_t n) { if (p && n) sn.parts.emplace_back(p, std::vector<uint8_t>(p, p + n)); }
inline bool Save(uint32_t st, int32_t* const io[3], Snap& sn) {
    uint8_t* const s = Memory::GetPointer(st, 328);
    if (!s) return false;
    auto U = [s](uint32_t o) { return *reinterpret_cast<uint32_t*>(s + o); };
    Keep(sn, s, 328);
    for (int c = 0; c < 3; ++c) Keep(sn, reinterpret_cast<uint8_t*>(io[c]), 96 * 4);
    for (uint32_t ch = 0; ch < 3; ++ch) {
        Keep(sn, reinterpret_cast<uint8_t*>(Line(U(0 + 4 * ch), U(24))), U(24) * 4);
        Keep(sn, reinterpret_cast<uint8_t*>(Line(U(44 + 4 * ch), U(60))), U(60) * 4);
        for (uint32_t j = 0; j < 3; ++j) Keep(sn, reinterpret_cast<uint8_t*>(Line(U(68 + 12 * ch + 4 * j), U(116 + 4 * j))), U(116 + 4 * j) * 4);
        Keep(sn, reinterpret_cast<uint8_t*>(Line(U(152 + 8 * ch), U(184))), U(184) * 4);
        Keep(sn, reinterpret_cast<uint8_t*>(Line(U(156 + 8 * ch), U(188))), U(188) * 4);
        Keep(sn, reinterpret_cast<uint8_t*>(Line(U(200 + 4 * ch), U(224 + 4 * ch))), U(224 + 4 * ch) * 4);
    }
    return true;
}
inline void Restore(const Snap& sn) { for (const auto& part : sn.parts) std::memcpy(part.first, part.second.data(), part.second.size()); }
}  // namespace NativeReverb
#endif

std::atomic<uint64_t> g_axJoinWaitNs{0};
std::atomic<uint64_t> g_axMixNs{0};
std::atomic<uint64_t> g_axVoices{0};
std::atomic<uint64_t> g_axOutNs{0};
std::atomic<uint64_t> g_axAuxNs{0};
// Nanoseconds for the mix's own timers: the time base on the Xbox 360 (50 MHz), not a clock call per voice.
inline uint64_t AxNowNs() {
#if defined(__PPC__)
    uint32_t tb;
    asm volatile("mftb %0" : "=r"(tb));
    return static_cast<uint64_t>(tb) * 20u;
#else
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
inline uint64_t AxSinceNs(uint64_t t0) {
#if defined(__PPC__)
    return (static_cast<uint32_t>(AxNowNs() / 20u) - static_cast<uint32_t>(t0 / 20u)) * 20ull;
#else
    return AxNowNs() - t0;
#endif
}
struct AxScopeTimer {
    std::atomic<uint64_t>& sink; uint64_t t0 = AxNowNs();
    explicit AxScopeTimer(std::atomic<uint64_t>& s_) : sink(s_) {}
    ~AxScopeTimer() { sink.fetch_add(AxSinceNs(t0), std::memory_order_relaxed); }
};
std::atomic<uint64_t> g_axVoiceNs{0};
std::atomic<uint64_t> g_axResNs{0};
std::atomic<uint64_t> g_axPbNs{0};
namespace AxDspHle {
namespace {

std::filesystem::path FindDspCoefficientRom() {
    if (const auto executableDirectory = RuntimeConfigFile::ExecutableDirectory()) {
        const auto adjacent = *executableDirectory / "dsp_coef.bin";
        if (std::filesystem::is_regular_file(adjacent)) {
            return adjacent;
        }
    }

    for (auto base = std::filesystem::current_path(); !base.empty();) {
        const auto sourceTreeAsset = base / "runtime" / "assets" / "dsp" / "dsp_coef.bin";
        if (std::filesystem::is_regular_file(sourceTreeAsset)) {
            return sourceTreeAsset;
        }
        const auto parent = base.parent_path();
        if (parent == base) {
            break;
        }
        base = parent;
    }

    throw std::runtime_error("Missing bundled Wii DSP coefficient ROM (dsp_coef.bin)");
}

class AXWii {
public:
    AXWii() {
        m_lastMainVolume = 0x8000;
        m_lastAuxVolumes.fill(0x8000);
    }

    ~AXWii() { ShutdownMixWorker(); }

    void Initialize() {
        if (FILE* f = std::fopen("game:/zfxinline.txt", "rb")) { std::fclose(f); g_fxInline = true; }
        // Every entry point that resets or reconfigures mix state joins the
        // worker first: the mix owns those members outright while it runs.
        JoinMix();
        RefreshMixMemoryMap();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mixWorkerEnabled = RuntimeConfigFile::AudioMixWorkerEnabled(true);
#if defined(__PPC__)
        if (FILE* f = std::fopen("game:\mixinline.txt", "rb")) { std::fclose(f); m_mixWorkerEnabled = false; }
#endif
        MarkDspInitialized();
        ResetDspTaskGlobals();
        m_mailState = MailState::WaitingForCmdListSize;
        m_cmdListSize = 0;
        m_toDspBusy = false;
        m_cpuMails.clear();
        m_compressorPos = 0;
        m_deferredResumeCallbacks = 0;
        // Both layouts are re-derived from the ucode CRC by ConfigureFromTask;
        // until one arrives, the PB layout is detected per parameter block and
        // the command layout is probed per command list.
        m_pbLayout = PBLayout::Unknown;
        m_commandLayout = AXCommandLayout::Auto;
        m_ucodeCrc = 0;
        m_auxOutCount = 0;
        m_auxInCount = 0;
        m_deferredAux = false;
        LoadResamplingCoefficients();
        PushMail(kDspInit);
    }

    void Stop() {
        JoinMix();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mailState = MailState::WaitingForCmdListSize;
        m_cmdListSize = 0;
        m_toDspBusy = false;
        m_cpuMails.clear();
        m_lastCpuMail = 0;
        m_compressorPos = 0;
        m_deferredResumeCallbacks = 0;
        m_ucodeCrc = 0;
    }

    void ConfigureFromTask(uint32_t taskPtr) {
        // ConfigureFromTaskLocked rewrites the ucode CRC and the PB/command
        // layouts, all of which the mix reads.
        JoinMix();
        std::lock_guard<std::mutex> lock(m_mutex);
        ConfigureFromTaskLocked(taskPtr);
    }

    static void Pause() {
#if defined(__PPC__)
        asm volatile("or 31,31,31");   // db16cyc: the core's other thread runs
#endif
    }
    bool MixBusy() const { return m_mixThread.joinable() && m_mixActive.load(std::memory_order_acquire); }
    void JoinMix() {
        if (m_mixThread.joinable() && m_mixActive.load(std::memory_order_acquire)) {
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 20000 && m_mixActive.load(std::memory_order_acquire); ++i) Pause();
            if (m_mixActive.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> lock(m_mixMutex);
                m_mixIdle.wait(lock, [this] { return !m_mixActive.load(std::memory_order_acquire); });
            }
            g_axJoinWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
        }
        PublishAuxOutputs();
    }

    // The reverb: the three buffers and its state, for the worker. False: run it here.
    struct FxJob { uint32_t buffers[3], state; };
    static constexpr uint32_t kFxLag = 12, kFxBytes = kAxSamplesPerFrame * 4;   // 36 ms (6 made the game wait up to 4 ms on busy frames)
    static constexpr uint32_t kFxStack = 0xE00F8000u, kFxScratch = 0xE00F9000u;   // in the mapped room past the locked cache
    struct FxBlock { uint32_t seq = 0; bool used = false; alignas(16) uint8_t data[3][kAxSamplesPerFrame * 4]; };
    struct FxLine { uint32_t state = 0; uint32_t calls = 0; FxBlock block[kFxLag]; };   // one reverb's last blocks
    bool DeferFx(const CpuContext* ctx, const FxJob& job) {
        if (!m_mixWorkerEnabled || !m_mixThread.joinable() || std::this_thread::get_id() == m_mixThread.get_id()) return false;
        if (!m_fxUsable || std::this_thread::get_id() == m_fxThread.get_id()) return false;   // its own call: the work itself
        for (const uint32_t b : job.buffers) if (!Memory::Contains(b, kFxBytes)) return false;
        if (!m_fxThread.joinable()) {
            m_fxUsable = Memory::Contains(kFxScratch, 3 * kFxBytes) && Memory::Contains(kFxStack - 0x1000, 0x1100);
            if (!m_fxUsable) return false;
            m_fxCtx = *ctx;                                   // r2 and r13; the rest is never read
            try { m_fxThread = std::thread([this] { FxWorkerMain(); }); }
            catch (const std::system_error&) { m_fxUsable = false; return false; }
        }
        FxLine* line = nullptr;
        for (FxLine& l : m_fxLines) if (l.state == job.state) line = &l;
        if (line == nullptr) {
            for (FxLine& l : m_fxLines) if (l.state == 0 && line == nullptr) line = &l;
            if (line == nullptr) { JoinFx(); line = &m_fxLines[m_fxNext++ % m_fxLines.size()]; }
            line->state = job.state;
            line->calls = 0;
            for (FxBlock& b : line->block) b.used = false;
        }
        // The oldest block's place takes this one, once its result has been handed out.
        FxBlock& b = line->block[line->calls++ % kFxLag];
        if (b.used) WaitFx(b.seq);
        for (uint32_t i = 0; i < 3; ++i) {
            uint8_t* const g = Memory::GetPointer(job.buffers[i], kFxBytes);
            alignas(16) uint8_t in[kAxSamplesPerFrame * 4];
            std::memcpy(in, g, kFxBytes);
            if (b.used) std::memcpy(g, b.data[i], kFxBytes); else std::memset(g, 0, kFxBytes);
            std::memcpy(b.data[i], in, kFxBytes);
        }
        b.used = true;
        b.seq = m_fxPosted.load(std::memory_order_relaxed) + 1;
        m_fxQueue[b.seq % m_fxQueue.size()] = FxItem{&b, job.state};
        {
            std::lock_guard<std::mutex> lock(m_fxMutex);
            m_fxPosted.store(b.seq, std::memory_order_release);
        }
        m_fxWake.notify_one();
        return true;
    }
    void WaitFx(uint32_t seq) {
        if (static_cast<int32_t>(m_fxDone.load(std::memory_order_acquire) - seq) >= 0) return;
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lock(m_fxMutex);
        m_fxIdle.wait(lock, [this, seq] { return static_cast<int32_t>(m_fxDone.load(std::memory_order_acquire) - seq) >= 0; });
        g_axFxWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    }
    // Before the game changes or frees a reverb. (What it has already worked out is still handed out.)
    void JoinFx() {
        if (!m_fxThread.joinable() || std::this_thread::get_id() == m_fxThread.get_id()) return;
        WaitFx(m_fxPosted.load(std::memory_order_relaxed));
    }

    void ShutdownMixWorker() {
        if (m_fxThread.joinable()) {
            { std::lock_guard<std::mutex> lock(m_fxMutex); m_fxStop = true; }
            m_fxWake.notify_all();
            m_fxThread.join();
        }
        if (!m_mixThread.joinable()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mixMutex);
            m_mixStop = true;
        }
        m_mixWake.notify_all();
        m_mixThread.join();
    }

    void SetMixWorkerEnabled(bool enabled) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mixWorkerEnabled = enabled;
    }

    void SendMail(uint32_t mail) {
        std::lock_guard<std::mutex> lock(m_mutex);
        HandleMail(mail);
        m_toDspBusy = false;
    }

    void QueueResumeCallback() {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_deferredResumeCallbacks;
    }

    void ServiceDeferredCallbacks() {
        while (true) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_deferredResumeCallbacks == 0) {
                    return;
                }
                --m_deferredResumeCallbacks;
            }
            InvokeAxTaskCallback(0x2cu, false);
        }
    }

    uint32_t CheckMailToDSP() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_toDspBusy ? 1u : 0u;
    }

    uint32_t CheckMailFromDSP() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cpuMails.empty() ? 0u : 1u;
    }

    uint32_t ReadMailFromDSP() {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cpuMails.empty()) {
            return m_lastCpuMail & 0x7fffffffu;
        }
        m_lastCpuMail = m_cpuMails.front();
        m_cpuMails.pop_front();
        return m_lastCpuMail;
    }

private:
    // What DispatchCommandList has to know about a command list before it is
    // allowed to leave the guest thread.
    struct CommandListScan {
        uint32_t outputCommands = 0;
        uint32_t auxInputCount = 0;
        // Three blocks per MIX_AUX* (x3) plus four per UPL_AUX* (x2) = 17.
        std::array<uint32_t, 24> auxInputAddrs{};
    };

    struct AuxBlock {
        uint32_t addr = 0;
        std::array<int32_t, kAxSamplesPerFrame> data{};
    };

    enum Cmd : uint16_t {
        CMD_SETUP = 0x00,
        CMD_ADD_TO_LR = 0x01,
        CMD_SUB_TO_LR = 0x02,
        CMD_ADD_SUB_TO_LR = 0x03,
        CMD_PROCESS = 0x04,
        CMD_MIX_AUXA = 0x05,
        CMD_MIX_AUXB = 0x06,
        CMD_MIX_AUXC = 0x07,
        CMD_UPL_AUXA_MIX_LRSC = 0x08,
        CMD_UPL_AUXB_MIX_LRSC = 0x09,
        CMD_COMPRESSOR = 0x0a,
        CMD_OUTPUT = 0x0b,
        CMD_OUTPUT_DPL2 = 0x0c,
        CMD_WM_OUTPUT = 0x0d,
        CMD_END = 0x0e,
    };


    static constexpr uint16_t kCmdSetPbAddressOld = 0x04;

    struct DecodedCommand {
        Cmd cmd = CMD_SETUP;
        bool setsPbAddress = false;
    };

    static DecodedCommand DecodeCommand(uint16_t raw, AXCommandLayout layout) {
        if (layout != AXCommandLayout::Old) {
            return {static_cast<Cmd>(raw), false};
        }
        if (raw == kCmdSetPbAddressOld) {
            return {CMD_SETUP, true};
        }
        return {static_cast<Cmd>(raw > kCmdSetPbAddressOld ? raw - 1u : raw), false};
    }

    // The old layout runs the PB chain the previous SET_PB_ADDRESS stashed, and
    // ProcessPBList applies the old per-millisecond PB update walk for it.
    static bool UsesStashedPbAddress(AXCommandLayout layout) {
        return layout == AXCommandLayout::Old;
    }

    // Only the plain New encoding puts a volume halfword in front of OUTPUT's
    // two addresses; Old and NewNoOutputVolume both imply 0x8000.
    static bool OutputCarriesVolume(AXCommandLayout layout) {
        return layout != AXCommandLayout::Old && layout != AXCommandLayout::NewNoOutputVolume;
    }

    void PushMail(uint32_t mail) {
        m_cpuMails.push_back(mail);
    }

    void HandleMail(uint32_t mail) {
        switch (m_mailState) {
        case MailState::WaitingForCmdListSize:
            if ((mail & kMailCmdListMask) == kMailCmdList) {
                m_cmdListSize = mail & 0xffffu;
                m_mailState = MailState::WaitingForCmdListAddress;
            } else if ((mail & 0xffff0000u) == kTaskMailToDsp) {
                HandleTaskMail(mail);
            }
            break;
        case MailState::WaitingForCmdListAddress:
            // The previous mix owns m_cmdList, the mix buses and the PB chain
            // until it finishes. In practice this join is free
            JoinMix();
            CopyCmdList(mail, m_cmdListSize);
            DispatchCommandList();
            m_cmdListSize = 0;
            //  yield mail and the deferred resume callback are still raised synchronously at mail time,
            PushMail(kDspYield);
            ++m_deferredResumeCallbacks;
            m_mailState = MailState::WaitingForNextTask;
            break;
        case MailState::WaitingForNextTask:
            if ((mail & kMailCmdListMask) == kMailCmdList) {
                m_cmdListSize = mail & 0xffffu;
                m_mailState = MailState::WaitingForCmdListAddress;
            } else {
                HandleTaskMail(mail);
            }
            break;
        }
    }

    void HandleTaskMail(uint32_t mail) {
        switch (mail) {
        case kMailResume:
            PushMail(kDspResume);
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        case kMailNewUCode:
        case kMailContinue:
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        case kMailReset:
            PushMail(kDspDone);
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        default:
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        }
    }

    void CopyCmdList(uint32_t addr, uint32_t sizeWords) {
        if (sizeWords > m_cmdList.size()) {
            // Truncating a command list drops whole commands
            if (!m_loggedCmdListTruncated.exchange(true, std::memory_order_relaxed)) {
                RT_LOGF(RT_TAG_AUDIO,
                             "command list of %u words exceeds the %zu-word buffer; truncating\n",
                             sizeWords, m_cmdList.size());
                std::fflush(stderr);
            }
            sizeWords = static_cast<uint32_t>(m_cmdList.size());
        }
        for (uint32_t i = 0; i < sizeWords; ++i) {
            m_cmdList[i] = Memory::Read16(addr + i * 2);
        }
    }

    // Everything that must be observed at mail time happens here, before the mix leaves the
    // guest thread: the DSP sync mails OUTPUT commands raise (so the mail sequence doesn't
    // depend on where the mix runs)
    void DispatchCommandList() {
        AXCommandLayout layout = m_commandLayout;
        if (layout == AXCommandLayout::Auto) {
            const bool validNew = ScanCommandList(AXCommandLayout::New, nullptr);
            const bool validNewNoOutputVolume = ScanCommandList(AXCommandLayout::NewNoOutputVolume, nullptr);
            const bool validOld = ScanCommandList(AXCommandLayout::Old, nullptr);
            layout = validNew ? AXCommandLayout::New :
                     (validNewNoOutputVolume ? AXCommandLayout::NewNoOutputVolume :
                      (validOld ? AXCommandLayout::Old : AXCommandLayout::New));
        }

        CommandListScan scan{};
        ScanCommandList(layout, &scan);
        for (uint32_t i = 0; i < scan.outputCommands; ++i) {
            PushMail(kDspSync);
        }

        const bool deferred = m_mixWorkerEnabled && EnsureMixWorker();
        m_deferredAux = deferred;
        m_auxInCount = 0;
        if (deferred) {
            for (uint32_t i = 0; i < scan.auxInputCount && m_auxInCount < m_auxIn.size(); ++i) {
                AuxBlock& block = m_auxIn[m_auxInCount++];
                block.addr = scan.auxInputAddrs[i];
                ReadGuestS32Buffer(block.addr, block.data.data(), kAxSamplesPerFrame);
            }
        }

        m_mixLayout = layout;
        m_mixCmdListSize = m_cmdListSize;
        if (deferred) {
            m_mixActive.store(true, std::memory_order_relaxed);
            m_mixPending.store(true, std::memory_order_seq_cst);
            if (m_mixAsleep.load(std::memory_order_seq_cst)) {
                { std::lock_guard<std::mutex> lock(m_mixMutex); }
                m_mixWake.notify_one();
            }
            return;
        }

        ExecuteCommandList(m_mixLayout, m_mixCmdListSize);
    }

    bool CanReadWords(uint32_t idx, uint32_t count) const {
        return idx <= m_cmdListSize && count <= m_cmdListSize - idx;
    }

    // Walks the command list for a candidate layout
    bool ScanCommandList(AXCommandLayout layout, CommandListScan* scan) const {
        uint32_t idx = 0;
        bool end = false;
        auto addAuxInput = [&](uint32_t addr, uint32_t blocks) {
            if (!scan) {
                return;
            }
            for (uint32_t block = 0; block < blocks; ++block) {
                if (scan->auxInputCount >= scan->auxInputAddrs.size()) {
                    return;
                }
                scan->auxInputAddrs[scan->auxInputCount++] =
                    addr + block * kAxSamplesPerFrame * static_cast<uint32_t>(sizeof(int32_t));
            }
        };
        auto wordAddress = [&](uint32_t base) {
            return Hilo(m_cmdList[base], m_cmdList[base + 1]);
        };

        while (!end) {
            if (!CanReadWords(idx, 1)) {
                return false;
            }
            const uint16_t cmd = m_cmdList[idx++];
            const uint32_t operandBase = idx;
            auto skip = [&](uint32_t words) {
                if (!CanReadWords(idx, words)) {
                    return false;
                }
                idx += words;
                return true;
            };

            const DecodedCommand decoded = DecodeCommand(cmd, layout);
            if (decoded.setsPbAddress) {
                if (!skip(2)) return false;
                continue;
            }

            switch (decoded.cmd) {
            case CMD_SETUP:
            case CMD_ADD_TO_LR:
            case CMD_SUB_TO_LR:
            case CMD_ADD_SUB_TO_LR:
                if (!skip(2)) return false;
                break;
            case CMD_PROCESS:
                if (!UsesStashedPbAddress(layout) && !skip(2)) return false;
                break;
            case CMD_MIX_AUXA:
            case CMD_MIX_AUXB:
            case CMD_MIX_AUXC:
                if (!skip(5)) return false;
                // volume, write address, read address; the mix reads three
                // consecutive 96-word blocks from the read address.
                addAuxInput(wordAddress(operandBase + 3), 3);
                break;
            case CMD_UPL_AUXA_MIX_LRSC:
            case CMD_UPL_AUXB_MIX_LRSC:
                if (!skip(13)) return false;
                // volume then six addresses; [2..5] are read back.
                for (uint32_t slot = 2; slot < 6; ++slot) {
                    addAuxInput(wordAddress(operandBase + 1 + slot * 2), 1);
                }
                break;
            case CMD_COMPRESSOR:
                if (!skip(4)) return false;
                break;
            case CMD_OUTPUT:
            case CMD_OUTPUT_DPL2:
                if (!skip(OutputCarriesVolume(layout) ? 5 : 4)) return false;
                if (scan) ++scan->outputCommands;
                break;
            case CMD_WM_OUTPUT:
                if (!skip(8)) return false;
                break;
            case CMD_END:
                end = true;
                break;
            default:
                return false;
            }
        }
        return idx <= m_cmdListSize;
    }

    void ExecuteCommandList(AXCommandLayout layout, uint32_t cmdListSize) {
        uint32_t idx = 0;
        uint32_t oldPbAddr = 0;
        const bool newFilter = m_ucodeCrc != 0 ? UCodeUsesNewFilter(m_ucodeCrc) : layout != AXCommandLayout::Old;
        bool end = false;
        m_auxOutCount = 0;
        while (!end && idx < cmdListSize) {
            const uint16_t cmd = m_cmdList[idx++];
            uint16_t volume = 0;
            uint16_t frames = 0;
            uint32_t addr = 0;
            uint32_t addr2 = 0;
            const DecodedCommand decoded = DecodeCommand(cmd, layout);
            if (decoded.setsPbAddress) {
                oldPbAddr = ReadAddress(idx);
                continue;
            }

            switch (decoded.cmd) {
            case CMD_SETUP:
                addr = ReadAddress(idx);
                SetupProcessing(addr);
                break;
            case CMD_ADD_TO_LR:
            case CMD_SUB_TO_LR:
                addr = ReadAddress(idx);
                AddToLR(addr, decoded.cmd == CMD_SUB_TO_LR);
                break;
            case CMD_ADD_SUB_TO_LR:
                addr = ReadAddress(idx);
                AddSubToLR(addr);
                break;
            case CMD_PROCESS:
                if (UsesStashedPbAddress(layout)) {
                    ProcessPBList(oldPbAddr, newFilter, true);
                } else {
                    addr = ReadAddress(idx);
                    ProcessPBList(addr, newFilter, false);
                }
                break;
            case CMD_MIX_AUXA:
            case CMD_MIX_AUXB:
            case CMD_MIX_AUXC:
                volume = m_cmdList[idx++];
                addr = ReadAddress(idx);
                addr2 = ReadAddress(idx);
                MixAUXSamples(decoded.cmd - CMD_MIX_AUXA, addr, addr2, volume);
                break;
            case CMD_UPL_AUXA_MIX_LRSC:
            case CMD_UPL_AUXB_MIX_LRSC: {
                volume = m_cmdList[idx++];
                std::array<uint32_t, 6> addresses{};
                for (uint32_t& out : addresses) {
                    out = ReadAddress(idx);
                }
                UploadAUXMixLRSC(decoded.cmd == CMD_UPL_AUXB_MIX_LRSC ? 1 : 0, addresses.data(), volume);
                break;
            }
            case CMD_COMPRESSOR:
                volume = m_cmdList[idx++];
                frames = m_cmdList[idx++];
                addr = ReadAddress(idx);
                RunCompressor(volume, frames, addr);
                break;
            case CMD_OUTPUT:
            case CMD_OUTPUT_DPL2:
                volume = OutputCarriesVolume(layout) ? m_cmdList[idx++] : 0x8000u;
                addr = ReadAddress(idx);
                addr2 = ReadAddress(idx);
                OutputSamples(addr2, addr, volume, decoded.cmd == CMD_OUTPUT_DPL2);
                break;
            case CMD_WM_OUTPUT: {
                std::array<uint32_t, 4> addresses{};
                for (uint32_t& out : addresses) {
                    out = ReadAddress(idx);
                }
                OutputWMSamples(addresses.data());
                break;
            }
            case CMD_END:
                end = true;
                break;
            default:
                ReportUnknownCommand(cmd, idx - 1);
                end = true;
                break;
            }
        }
    }

    void ReportUnknownCommand(uint16_t cmd, uint32_t word) {
        if (m_loggedUnknownCommand.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        RT_LOGF(RT_TAG_AUDIO,
                     "unknown AX command 0x%04X at word %u; abandoning the command list\n",
                     cmd, word);
        std::fflush(stderr);
    }

    uint32_t ReadAddress(uint32_t& idx) const {
        const uint16_t hi = m_cmdList[idx++];
        const uint16_t lo = m_cmdList[idx++];
        return Hilo(hi, lo);
    }

    // Head-of-frame pointer for every bus, in AxBus order. This is the only
    // place the 20 buses are enumerated.
    AXBuffers MixBuffers() {
        AXBuffers buffers{};
        for (size_t i = 0; i < kAxRegularBusCount; ++i) {
            buffers[i] = m_bus[i].data();
        }
        for (size_t i = 0; i < kAxWiimoteBusCount; ++i) {
            buffers[kAxRegularBusCount + i] = m_wmBus[i].data();
        }
        return buffers;
    }

    void SetupProcessing(uint32_t initAddr) {
        const AXBuffers buffers = MixBuffers();
        for (size_t i = 0; i < buffers.size(); ++i) {
            const uint32_t value = (MixRead16(initAddr + static_cast<uint32_t>(i * 6)) << 16) |
                                   MixRead16(initAddr + static_cast<uint32_t>(i * 6 + 2));
            const int16_t delta = static_cast<int16_t>(MixRead16(initAddr + static_cast<uint32_t>(i * 6 + 4)));
            const int count = (i < kAxRegularBusCount ? 32 : 6) * 3;
            if (value == 0) {
                std::fill(buffers[i], buffers[i] + count, 0);
            } else {
                const int32_t start = static_cast<int32_t>(value);
                for (int j = 0; j < count; ++j) {
                    buffers[i][j] = start + j * delta;
                }
            }
        }
    }

    void AddToLR(uint32_t addr, bool neg) {
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            int32_t value = static_cast<int32_t>(MixRead32(addr + i * 4));
            if (neg) {
                value = -value;
            }
            m_bus[kBusMainL][i] += value;
            m_bus[kBusMainR][i] += value;
        }
    }

    void AddSubToLR(uint32_t addr) {
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            m_bus[kBusMainL][i] += static_cast<int32_t>(MixRead32(addr + i * 4));
        }
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            m_bus[kBusMainR][i] -= static_cast<int32_t>(MixRead32(addr + (kAxSamplesPerFrame + i) * 4));
        }
    }

    static AXMixControl ConvertMixerControl(uint32_t mixerControl) {
        uint32_t ret = 0;
        if (mixerControl & 0x00000001) ret |= MIX_MAIN_L;
        if (mixerControl & 0x00000002) ret |= MIX_MAIN_R;
        if (mixerControl & 0x00000004) ret |= MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_L_RAMP | MIX_MAIN_R_RAMP;
        if (mixerControl & 0x00000008) ret |= MIX_MAIN_S;
        if (mixerControl & 0x00000010) ret |= MIX_MAIN_S | MIX_MAIN_S_RAMP;
        if (mixerControl & 0x00010000) ret |= MIX_AUXA_L;
        if (mixerControl & 0x00020000) ret |= MIX_AUXA_R;
        if (mixerControl & 0x00040000) ret |= MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_L_RAMP | MIX_AUXA_R_RAMP;
        if (mixerControl & 0x00080000) ret |= MIX_AUXA_S;
        if (mixerControl & 0x00100000) ret |= MIX_AUXA_S | MIX_AUXA_S_RAMP;
        if (mixerControl & 0x00200000) ret |= MIX_AUXB_L;
        if (mixerControl & 0x00400000) ret |= MIX_AUXB_R;
        if (mixerControl & 0x00800000) ret |= MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_L_RAMP | MIX_AUXB_R_RAMP;
        if (mixerControl & 0x01000000) ret |= MIX_AUXB_S;
        if (mixerControl & 0x02000000) ret |= MIX_AUXB_S | MIX_AUXB_S_RAMP;
        if (mixerControl & 0x04000000) ret |= MIX_AUXC_L;
        if (mixerControl & 0x08000000) ret |= MIX_AUXC_R;
        if (mixerControl & 0x10000000) ret |= MIX_AUXC_L | MIX_AUXC_R | MIX_AUXC_L_RAMP | MIX_AUXC_R_RAMP;
        if (mixerControl & 0x20000000) ret |= MIX_AUXC_S;
        if (mixerControl & 0x40000000) ret |= MIX_AUXC_S | MIX_AUXC_S_RAMP;
        return static_cast<AXMixControl>(ret);
    }

    static void GenerateVolumeRamp(uint16_t* output, uint16_t from, uint16_t to, size_t count) {
        float current = static_cast<float>(from);
        const float delta = (static_cast<float>(to) - static_cast<float>(from)) / static_cast<float>(count);
        for (size_t i = 0; i < count; ++i) {
            current += delta;
            output[i] = static_cast<uint16_t>(current);
        }
    }

    // One voice: false when it is idle with nothing to update (the caller just moves on).
    bool VoiceNeedsWork(uint32_t pbAddr, bool oldAxLayout) {
        if (m_pbLayout == PBLayout::Unknown || MixRead16(pbAddr + static_cast<uint32_t>(offsetof(AXPBWii, running))) == 1) {
            return true;
        }
        if (oldAxLayout) {
            for (uint32_t k = 0; k < 3; ++k)
                if (MixRead16(pbAddr + static_cast<uint32_t>(offsetof(AXPBWii, updates) + k * 2)) != 0) return true;
        }
        return false;
    }
    uint32_t NextPB(uint32_t pbAddr) {
        return Hilo(MixRead16(pbAddr + static_cast<uint32_t>(offsetof(AXPBWii, next_pb_hi))),
                    MixRead16(pbAddr + static_cast<uint32_t>(offsetof(AXPBWii, next_pb_lo))));
    }
    // pbskip: a voice not running, nothing waiting to update it, moves on without a read or write-back.
    uint32_t ProcessOnePB(uint32_t pbAddr, bool newFilter, bool oldAxLayout, const AXBuffers& base) {
        AXPBWii pb{};
        { AxScopeTimer t(g_axPbNs); ReadPB(pbAddr, pb); }
        AXBuffers buffers = base;
        const AXMixControl control = ConvertMixerControl(Hilo(pb.mixer_control_hi, pb.mixer_control_lo));
        if (oldAxLayout && (pb.updates.num_updates[0] | pb.updates.num_updates[1] | pb.updates.num_updates[2]) != 0) {
            const auto updates = LoadPBUpdates(pb);
            for (uint32_t ms = 0; ms < 3; ++ms) {
                ApplyPBUpdatesForMs(pb, updates, ms);
                ProcessVoice(pb, buffers, 32, control, BaseCoefficients(), newFilter);
                AdvanceBuffers(buffers, 32, 6);
            }
        } else {
            ProcessVoice(pb, buffers, kAxSamplesPerFrame, control, BaseCoefficients(), newFilter);
        }
        { AxScopeTimer t(g_axPbNs); WritePB(pbAddr, pb); }
        return Hilo(pb.next_pb_hi, pb.next_pb_lo);
    }

    // a busy frame (the intro: ~32 voices a block) kept the mix worker ~7 ms a frame
    // and the game waited on it. Voices are independent and the buses are plain integer sums,
    // so a helper on hardware thread 3 mixes every other voice into its own buses, added in
    // after: the same result. zvoice1.txt: one thread, as before.
    static bool VoiceSplitOn() {
#if defined(__PPC__)
        static const bool on = [] { FILE* f = std::fopen("game:/zvoice1.txt", "rb"); if (f) { std::fclose(f); return false; } return true; }();
        return on;
#else
        return false;
#endif
    }
    void VoiceHelperMain() {
        t_onMixWorker = true;
#if defined(__PPC__)
        { unsigned hw = 4; if (FILE* f = std::fopen("game:/zvhw.txt", "rb")) { if (std::fscanf(f, "%u", &hw) != 1 || hw > 5) hw = 4; std::fclose(f); } xsdk_thread_move(hw); }
#endif
        uint32_t seen = 0;
        for (;;) {
            for (int i = 0; i < 4000 && m_vGo.load(std::memory_order_acquire) == seen; ++i) Pause();
            if (m_vGo.load(std::memory_order_acquire) == seen) {
                std::unique_lock<std::mutex> lock(m_vMutex);
                m_vWake.wait(lock, [this, seen] { return m_vGo.load(std::memory_order_acquire) != seen; });
            }
            seen = m_vGo.load(std::memory_order_acquire);
            for (auto& b : m_vBus) b.fill(0);
            for (auto& b : m_vWm) b.fill(0);
            AXBuffers mine{};
            for (size_t i = 0; i < kAxRegularBusCount; ++i) mine[i] = m_vBus[i].data();
            for (size_t i = 0; i < kAxWiimoteBusCount; ++i) mine[kAxRegularBusCount + i] = m_vWm[i].data();
            for (uint32_t i = 1; i < m_vCount; i += 2) ProcessOnePB(m_vList[i], m_vNewFilter, m_vOld, mine);
            m_vDone.store(seen, std::memory_order_release);
        }
    }
    void ProcessPBList(uint32_t pbAddr, bool newFilter, bool oldAxLayout) {
        if (VoiceSplitOn() && t_onMixWorker && m_pbLayout != PBLayout::Unknown && !m_vFailed) {
            uint32_t n = 0, guard = 0;
            while (pbAddr && guard++ < 256) {
                if (VoiceNeedsWork(pbAddr, oldAxLayout)) m_vList[n++] = pbAddr;
                pbAddr = NextPB(pbAddr);
            }
            const AXBuffers base = MixBuffers();
            if (n >= 8) {
                if (!m_vStarted) {
                    m_vStarted = true;
                    try { std::thread([this] { VoiceHelperMain(); }).detach(); }
                    catch (const std::system_error&) { m_vFailed = true; }
                }
            }
            if (n < 8 || m_vFailed) {
                for (uint32_t i = 0; i < n; ++i) ProcessOnePB(m_vList[i], newFilter, oldAxLayout, base);
                return;
            }
            // every 256th split list also runs on one thread from the same start and the two are
            // compared (buses and voices); one difference turns the split off for the session.
            static uint32_t lists = 0, checks = 0;
            const bool check = ++lists % 256 == 1;
            constexpr uint32_t kPbBytes = 0x200;
            std::vector<uint8_t> pbBefore, pbSplit;
            decltype(m_bus) busBefore{};
            decltype(m_wmBus) wmBefore{};
            if (check) {
                pbBefore.resize(n * kPbBytes);
                for (uint32_t i = 0; i < n; ++i) {
                    const uint8_t* h = MixResolveRange(m_vList[i], kPbBytes);
                    if (!h) { pbBefore.clear(); break; }
                    std::memcpy(&pbBefore[i * kPbBytes], h, kPbBytes);
                }
                busBefore = m_bus;
                wmBefore = m_wmBus;
            }
            m_vCount = n;
            m_vNewFilter = newFilter;
            m_vOld = oldAxLayout;
            const uint32_t ticket = m_vGo.load(std::memory_order_relaxed) + 1;
            { std::lock_guard<std::mutex> lock(m_vMutex); m_vGo.store(ticket, std::memory_order_release); }
            m_vWake.notify_one();
            for (uint32_t i = 0; i < n; i += 2) ProcessOnePB(m_vList[i], newFilter, oldAxLayout, base);
            while (m_vDone.load(std::memory_order_acquire) != ticket) Pause();
            for (size_t b = 0; b < kAxRegularBusCount; ++b)
                for (size_t j = 0; j < kAxSamplesPerFrame; ++j) m_bus[b][j] += m_vBus[b][j];
            for (size_t b = 0; b < kAxWiimoteBusCount; ++b)
                for (size_t j = 0; j < kAxWiimoteSamplesPerFrame; ++j) m_wmBus[b][j] += m_vWm[b][j];
            if (check && !pbBefore.empty()) {
                const auto busSplit = m_bus;
                const auto wmSplit = m_wmBus;
                pbSplit.resize(n * kPbBytes);
                for (uint32_t i = 0; i < n; ++i) std::memcpy(&pbSplit[i * kPbBytes], MixResolveRange(m_vList[i], kPbBytes), kPbBytes);
                for (uint32_t i = 0; i < n; ++i) std::memcpy(MixResolveRange(m_vList[i], kPbBytes), &pbBefore[i * kPbBytes], kPbBytes);
                m_bus = busBefore;
                m_wmBus = wmBefore;
                for (uint32_t i = 0; i < n; ++i) ProcessOnePB(m_vList[i], newFilter, oldAxLayout, base);
                uint32_t bad = 0, where = 0;
                for (size_t b = 0; b < kAxRegularBusCount; ++b)
                    for (size_t j = 0; j < kAxSamplesPerFrame; ++j) if (m_bus[b][j] != busSplit[b][j]) { if (!bad) where = 0x1000u * b + j; ++bad; }
                for (size_t b = 0; b < kAxWiimoteBusCount; ++b)
                    for (size_t j = 0; j < kAxWiimoteSamplesPerFrame; ++j) if (m_wmBus[b][j] != wmSplit[b][j]) { if (!bad) where = 0x100000u + 0x1000u * b + j; ++bad; }
                for (uint32_t i = 0; i < n * kPbBytes; ++i) {
                    const uint8_t* h = MixResolveRange(m_vList[i / kPbBytes], kPbBytes);
                    if (h[i % kPbBytes] != pbSplit[i]) { if (!bad) where = 0x80000000u + i; ++bad; }
                }
                ++checks;
                if (bad) {
                    m_vFailed = true;
                    RT_LOGF(RT_TAG_AUDIO, "voice split: %u differences from one thread (first at %X, %u voices, check %u); off\n", bad, where, n, checks);
                } else if (checks == 1 || checks % 50 == 0) {
                    RT_LOGF(RT_TAG_AUDIO, "voice split: %u checks identical to one thread\n", checks);
                }
            }
            return;
        }
        uint32_t guard = 0;
        const AXBuffers base = MixBuffers();
        while (pbAddr && guard++ < 256) {
            if (!VoiceNeedsWork(pbAddr, oldAxLayout)) {
                pbAddr = NextPB(pbAddr);
                continue;
            }
            pbAddr = ProcessOnePB(pbAddr, newFilter, oldAxLayout, base);
        }
    }

    // Four consecutive 0x200-halfword polyphase banks; only the voice resample selects a
    // bank (VoiceCoefficients). Wiimote downsample always uses bank 0 at its fixed ratio.
    const int16_t* BaseCoefficients() const {
        return m_hasCoeffs ? m_coeffs.data() : nullptr;
    }

    // Mirrors GetInputSamples' coeffs += pb.coef_select * 0x200, but bounds-checked since
    // coef_select is a guest halfword; a corrupt PB degrades to linear interpolation instead
    // of an out-of-bounds read.
    static const int16_t* VoiceCoefficients(const int16_t* base, uint16_t coefSelect) {
        if (base == nullptr) {
            return nullptr;
        }
        const uint32_t offset = static_cast<uint32_t>(coefSelect) * 0x200u;
        if (offset + 0x200u > kResamplingCoefficientCount) {
            return nullptr;
        }
        return base + offset;
    }

    void LoadResamplingCoefficients() {
        if (m_triedLoadCoeffs) {
            return;
        }
        m_triedLoadCoeffs = true;

#if defined(__PPC__)
        // in the .xex. A new install has no dsp_coef.bin beside it, and the game closed here.
        static const uint8_t bytes[kResamplingCoefficientCount * 2] = {
#include "dsp_coef_embedded.inc"
        };
#else
        const auto path = FindDspCoefficientRom();
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream || stream.tellg() != static_cast<std::streamoff>(m_coeffs.size() * 2)) {
            throw std::runtime_error("Bundled Wii DSP coefficient ROM has an invalid size: " +
                                     RuntimeConfigFile::PathToUtf8(path));
        }
        stream.seekg(0);
        std::array<uint8_t, kResamplingCoefficientCount * 2> bytes{};
        if (!stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
            throw std::runtime_error("Failed to read bundled Wii DSP coefficient ROM: " +
                                     RuntimeConfigFile::PathToUtf8(path));
        }
#endif
        for (size_t i = 0; i < m_coeffs.size(); ++i) {
            const uint16_t word = static_cast<uint16_t>(bytes[i * 2]) << 8 |
                                  static_cast<uint16_t>(bytes[i * 2 + 1]);
            m_coeffs[i] = static_cast<int16_t>(word);
        }
        m_hasCoeffs = true;
    }

    static std::array<PBUpdate, 32> LoadPBUpdates(const AXPBWii& pb) {
        std::array<PBUpdate, 32> updates{};
        const uint32_t addr = Hilo(pb.updates.data_hi, pb.updates.data_lo);
        if (addr == 0) {
            return updates;
        }
        for (size_t i = 0; i < updates.size(); ++i) {
            updates[i].pb_offset = MixRead16(addr + static_cast<uint32_t>(i * sizeof(PBUpdate)));
            updates[i].new_value = MixRead16(addr + static_cast<uint32_t>(i * sizeof(PBUpdate) + sizeof(uint16_t)));
        }
        return updates;
    }

    void ApplyPBUpdatesForMs(AXPBWii& pb, const std::array<PBUpdate, 32>& updates, uint32_t ms) {
        uint32_t start = 0;
        for (uint32_t i = 0; i < ms; ++i) {
            start += pb.updates.num_updates[i];
        }
        const uint32_t count = pb.updates.num_updates[ms];
        uint16_t* words = reinterpret_cast<uint16_t*>(&pb);
        constexpr uint32_t wordCount = sizeof(AXPBWii) / sizeof(uint16_t);
        for (uint32_t i = start; i < start + count && i < updates.size(); ++i) {
            if (updates[i].pb_offset >= wordCount) {
                continue;
            }
            words[updates[i].pb_offset] = updates[i].new_value;
        }
    }

    static void AdvanceBuffers(AXBuffers& buffers, uint32_t regular, uint32_t wiimote) {
        for (size_t i = 0; i < kAxRegularBusCount; ++i) {
            buffers[i] += regular;
        }
        for (size_t i = kAxRegularBusCount; i < buffers.size(); ++i) {
            buffers[i] += wiimote;
        }
    }

    // Both directions take their offsets in the same order - guest side first,
    // then host side - so a mirrored read/write pair reads the same way round.
    static void CopyGuestToStruct(uint32_t addr, size_t guestOffset, char* dst, size_t structOffset,
                                  size_t byteCount) {
        if (const uint8_t* guest =
                MixResolveRange(addr + static_cast<uint32_t>(guestOffset), byteCount)) {
#if defined(__PPC__)
            std::memcpy(dst + structOffset, guest, byteCount);   // big-endian both ways
            return;
#endif
            for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
                uint16_t value = 0;
                std::memcpy(&value, guest + i, sizeof(value));
                *reinterpret_cast<uint16_t*>(dst + structOffset + i) = MemoryInline::MaybeByteSwap<uint16_t>(value);
            }
            return;
        }
        for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
            *reinterpret_cast<uint16_t*>(dst + structOffset + i) =
                MixRead16(addr + static_cast<uint32_t>(guestOffset + i));
        }
    }

    static void CopyStructToGuest(uint32_t addr, size_t guestOffset, const char* src, size_t structOffset,
                                  size_t byteCount) {
        if (uint8_t* guest =
                MixResolveRange(addr + static_cast<uint32_t>(guestOffset), byteCount)) {
#if defined(__PPC__)
            std::memcpy(guest, src + structOffset, byteCount);
            return;
#endif
            for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
                BigEndian::Write16(
                    guest + i, *reinterpret_cast<const uint16_t*>(src + structOffset + i));
            }
            return;
        }
        for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
            MixWrite16(addr + static_cast<uint32_t>(guestOffset + i),
                       *reinterpret_cast<const uint16_t*>(src + structOffset + i));
        }
    }

    // One run of halfwords that is present in both the guest parameter block and
    // AXPBWii, possibly at different offsets because the guest layout omits a
    // field this struct carries.
    struct PBSegment {
        size_t guestOffset;
        size_t structOffset;
        size_t byteCount;
    };

    // The segmentation is a property of the ucode's PB layout, not of the
    // direction of travel, so reads and writes share this one table. Returns the
    // number of segments written into `out`.
    static size_t PBSegmentsForLayout(PBLayout layout, std::array<PBSegment, 3>& out) {
        constexpr size_t pbBytes = sizeof(AXPBWii);
        constexpr size_t updatesBegin = offsetof(AXPBWii, updates);
        constexpr size_t updatesEnd = offsetof(AXPBWii, updates) + sizeof(PBUpdatesWii);
        constexpr size_t gapBegin = offsetof(AXPBWii, hpf) + sizeof(PBHighPassFilter);
        constexpr size_t gapEnd = offsetof(AXPBWii, biquad) + sizeof(PBBiquadFilter);

        switch (layout) {
        case PBLayout::SkipBiquadGapOnly:
            out[0] = {0, 0, gapBegin};
            out[1] = {gapBegin, gapEnd, pbBytes - gapEnd};
            return 2;
        case PBLayout::SkipUpdatesAndBiquadGap:
            out[0] = {0, 0, updatesBegin};
            out[1] = {updatesBegin, updatesEnd, gapBegin - updatesEnd};
            out[2] = {gapBegin, gapEnd, pbBytes - gapEnd};
            return 3;
        case PBLayout::SkipUpdatesOnly:
        case PBLayout::Unknown:
        default:
            // Unknown means detection has not settled yet. ReadPB deliberately
            // falls back to the SkipUpdatesOnly shape so it has something to
            // score candidates against; WritePBWithLayout refuses instead,
            // because guessing a segmentation on the way back out would corrupt
            // the guest's parameter block.
            out[0] = {0, 0, updatesBegin};
            out[1] = {updatesBegin, updatesEnd, pbBytes - updatesEnd};
            return 2;
        }
    }

    static void ReadPBWithLayout(uint32_t addr, AXPBWii& pb, PBLayout layout) {
        std::memset(&pb, 0, sizeof(pb));
        char* dst = reinterpret_cast<char*>(&pb);
        std::array<PBSegment, 3> segments{};
        const size_t count = PBSegmentsForLayout(layout, segments);
        for (size_t i = 0; i < count; ++i) {
            CopyGuestToStruct(addr, segments[i].guestOffset, dst, segments[i].structOffset,
                              segments[i].byteCount);
        }
    }

    static void WritePBWithLayout(uint32_t addr, const AXPBWii& pb, PBLayout layout) {
        if (layout == PBLayout::Unknown) {
            // See PBSegmentsForLayout: no segmentation is known to be correct,
            // so nothing is written back. WritePB refuses earlier for the same
            // reason; this is the guard that makes it safe on its own.
            return;
        }
        const char* src = reinterpret_cast<const char*>(&pb);
        std::array<PBSegment, 3> segments{};
        const size_t count = PBSegmentsForLayout(layout, segments);
        for (size_t i = 0; i < count; ++i) {
            CopyStructToGuest(addr, segments[i].guestOffset, src, segments[i].structOffset,
                              segments[i].byteCount);
        }
    }

    static bool LooksLikeMainRamPointer(uint32_t addr) {
        return addr == 0 || MixContains(addr, sizeof(uint16_t) * 8);
    }

    static bool LooksLikeAxSampleFormat(uint16_t format) {
        return format == 0 || format == 0x19 || format == 0x0a;
    }

    static int ScorePBLayout(uint32_t addr, const AXPBWii& pb) {
        int score = 0;
        const uint32_t next = Hilo(pb.next_pb_hi, pb.next_pb_lo);
        const uint32_t self = Hilo(pb.this_pb_hi, pb.this_pb_lo);
        const uint32_t ratio = Hilo(pb.src.ratio_hi, pb.src.ratio_lo);
        const uint32_t loop = Hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo);
        const uint32_t end = Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo);
        const uint32_t current = Hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo);

        score += LooksLikeMainRamPointer(next) ? 8 : -16;
        score += self == addr ? 12 : (LooksLikeMainRamPointer(self) ? 2 : -8);
        score += pb.running <= 1 ? 8 : -16;
        score += pb.running == 1 ? 16 : 0;
        score += pb.is_stream <= 1 ? 3 : -4;
        score += pb.src_type <= 2 ? 8 : -10;
        score += LooksLikeAxSampleFormat(pb.audio_addr.sample_format) ? 14 : -12;
        score += ratio > 0 && ratio <= 0x00040000u ? 12 : (pb.running == 1 ? -12 : 0);
        score += (loop & 0xfc000000u) == 0 ? 5 : -5;
        score += (end & 0xfc000000u) == 0 ? 5 : -5;
        score += (current & 0xc0000000u) == 0 || (current & 0xc0000000u) == 0x80000000u ? 5 : -5;
        score += end >= loop ? 4 : -4;
        return score;
    }

    PBLayout DetectPBLayout(uint32_t addr) {
        struct Candidate {
            PBLayout layout;
            AXPBWii pb;
            int score;
        };
        std::array<Candidate, 3> candidates{{
            {PBLayout::SkipUpdatesOnly, {}, 0},
            {PBLayout::SkipUpdatesAndBiquadGap, {}, 0},
            {PBLayout::SkipBiquadGapOnly, {}, 0},
        }};
        Candidate* best = nullptr;
        for (Candidate& candidate : candidates) {
            ReadPBWithLayout(addr, candidate.pb, candidate.layout);
            candidate.score = ScorePBLayout(addr, candidate.pb);
            if (candidate.pb.running == 1 && (!best || candidate.score > best->score)) {
                best = &candidate;
            }
        }
        if (!best || best->score < 40) {
            return PBLayout::Unknown;
        }
        return best->layout;
    }

    void ReadPB(uint32_t addr, AXPBWii& pb) {
        PBLayout layout = m_pbLayout;
        if (layout == PBLayout::Unknown) {
            layout = DetectPBLayout(addr);
            if (layout != PBLayout::Unknown) {
                m_pbLayout = layout;
            } else {
                layout = PBLayout::SkipUpdatesOnly;
            }
        }
        ReadPBWithLayout(addr, pb, layout);
    }

    void ConfigureFromTaskLocked(uint32_t taskPtr) {
        if (taskPtr == 0) {
            return;
        }

        const uint32_t iramAddr = ReadGuestU32OrZero(taskPtr + 0x0cu);
        const uint32_t iramLength = ReadGuestU32OrZero(taskPtr + 0x10u);
        const uint32_t crc = HashEctorGuest(iramAddr, iramLength);
        if (crc == 0) {
            return;
        }

        m_ucodeCrc = crc;
        const PBLayout derivedPBLayout = PBLayoutForUCode(crc);
        if (derivedPBLayout != PBLayout::Unknown) {
            m_pbLayout = derivedPBLayout;
        }
        m_commandLayout = CommandLayoutForUCode(crc);
    }

    // PB write-back goes straight into guest memory even from the worker, deliberately:
    // the CPU's only PB chain access is __AXServiceVPB, reached from __AXSyncPBs before
    // the mail that starts a mix (and after the previous mix was joined), so guest and mix
    // never touch a PB concurrently. Shadowing it would only risk a stale-snapshot clobber.
    void WritePB(uint32_t addr, const AXPBWii& pb) const {
        if (m_pbLayout == PBLayout::Unknown) {
            return;
        }
        WritePBWithLayout(addr, pb, m_pbLayout);
    }

    void RunCompressor(uint16_t threshold, uint16_t releaseFrames, uint32_t tableAddr) {
        bool triggered = false;
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            const int64_t left = m_bus[kBusMainL][i];
            const int64_t right = m_bus[kBusMainR][i];
            if ((left < 0 ? -left : left) > threshold || (right < 0 ? -right : right) > threshold) {
                triggered = true;
                break;
            }
        }

        constexpr uint32_t kAttackEntryCount = 11;
        const uint32_t frameByteSize = kAxSamplesPerFrame * sizeof(uint16_t);
        uint32_t tableOffset = 0;
        if (triggered) {
            tableOffset = m_compressorPos * frameByteSize;
            m_compressorPos = releaseFrames;
        } else if (m_compressorPos != 0) {
            --m_compressorPos;
            tableOffset = (kAttackEntryCount + m_compressorPos) * frameByteSize;
        } else {
            return;
        }

        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            const uint16_t coef = MixRead16(tableAddr + tableOffset + i * sizeof(uint16_t));
            m_bus[kBusMainL][i] =
                static_cast<int>((static_cast<int64_t>(m_bus[kBusMainL][i]) * coef) >> 15);
            m_bus[kBusMainR][i] =
                static_cast<int>((static_cast<int64_t>(m_bus[kBusMainR][i]) * coef) >> 15);
        }
    }

    void ProcessVoice(AXPBWii& pb, const AXBuffers& buffers, uint32_t count, AXMixControl control,
                      const int16_t* coeffs, bool newFilter) {
        if (pb.running != 1) {
            return;
        }
        struct VoiceTimer {
            uint64_t t0 = AxNowNs();
            ~VoiceTimer() {
                g_axVoices.fetch_add(1, std::memory_order_relaxed);
                g_axVoiceNs.fetch_add(AxSinceNs(t0), std::memory_order_relaxed);
            }
        } voiceTimer;
        Accelerator accel;
        accel.Setup(&pb);
        std::array<int16_t, kAxSamplesPerFrame> samples{};
        { AxScopeTimer t(g_axResNs); Resample(accel, pb, samples.data(), count, coeffs); }
        // Same wrapping 16-bit ramp as MixAdd, minus the accumulate. The two's
        // complement wrap of the int16 envelope is bit-identical to the uint16
        // wrap the kernel performs, so the value stored back is unchanged.
        pb.vol_env.cur_volume = static_cast<int16_t>(AxMixKernels::ScaleRamp(
            samples.data(), count, static_cast<uint16_t>(pb.vol_env.cur_volume),
            static_cast<uint16_t>(pb.vol_env.cur_volume_delta)));
        if (pb.lpf.on) {
            LowPassFilter(samples.data(), count, pb.lpf);
        }
        if (newFilter && pb.biquad.on) {
            BiquadFilter(samples.data(), count, pb.biquad);
        }

        auto mix = [&](uint32_t bit, uint32_t rampBit, int* out, VolumeData& vd, int16_t& dpop) {
            if ((control & bit) == 0) {
                return;
            }
            MixAdd(out, samples.data(), count, vd, dpop, (control & rampBit) != 0);
        };
        mix(MIX_MAIN_L, MIX_MAIN_L_RAMP, buffers[kBusMainL], pb.mixer.main_left, pb.dpop.main_left);
        mix(MIX_MAIN_R, MIX_MAIN_R_RAMP, buffers[kBusMainR], pb.mixer.main_right, pb.dpop.main_right);
        mix(MIX_MAIN_S, MIX_MAIN_S_RAMP, buffers[kBusMainS], pb.mixer.main_surround, pb.dpop.main_surround);
        mix(MIX_AUXA_L, MIX_AUXA_L_RAMP, buffers[kBusAuxAL], pb.mixer.auxA_left, pb.dpop.auxA_left);
        mix(MIX_AUXA_R, MIX_AUXA_R_RAMP, buffers[kBusAuxAR], pb.mixer.auxA_right, pb.dpop.auxA_right);
        mix(MIX_AUXA_S, MIX_AUXA_S_RAMP, buffers[kBusAuxAS], pb.mixer.auxA_surround, pb.dpop.auxA_surround);
        mix(MIX_AUXB_L, MIX_AUXB_L_RAMP, buffers[kBusAuxBL], pb.mixer.auxB_left, pb.dpop.auxB_left);
        mix(MIX_AUXB_R, MIX_AUXB_R_RAMP, buffers[kBusAuxBR], pb.mixer.auxB_right, pb.dpop.auxB_right);
        mix(MIX_AUXB_S, MIX_AUXB_S_RAMP, buffers[kBusAuxBS], pb.mixer.auxB_surround, pb.dpop.auxB_surround);
        mix(MIX_AUXC_L, MIX_AUXC_L_RAMP, buffers[kBusAuxCL], pb.mixer.auxC_left, pb.dpop.auxC_left);
        mix(MIX_AUXC_R, MIX_AUXC_R_RAMP, buffers[kBusAuxCR], pb.mixer.auxC_right, pb.dpop.auxC_right);
        mix(MIX_AUXC_S, MIX_AUXC_S_RAMP, buffers[kBusAuxCS], pb.mixer.auxC_surround, pb.dpop.auxC_surround);

        if (pb.remote) {
            if (newFilter && pb.remote_iir.on) {
                if (pb.remote_iir.on == 2) {
                    BiquadFilter(samples.data(), count, pb.remote_iir.biquad);
                } else {
                    LowPassFilter(samples.data(), count, pb.remote_iir.lpf);
                }
            }

            const uint32_t wmCount = count == kAxSamplesPerFrame ? 18u : 6u;
            std::array<int16_t, 18> wmSamples{};
            pb.remote_src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
                [&samples, count](uint32_t index) {
                    return samples[std::min<uint32_t>(index, count - 1)];
                },
                wmSamples.data(), wmCount, pb.remote_src.last_samples, pb.remote_src.cur_addr_frac,
                0x00055555u, 0, coeffs));

            auto mixRemote = [&](uint32_t channel, int* out, VolumeData& vd, int16_t& dpop) {
                const uint16_t mode = static_cast<uint16_t>((pb.remote_mixer_control >> (channel * 2)) & 3u);
                if (mode == 0) {
                    return;
                }
                MixAdd(out, wmSamples.data(), wmCount, vd, dpop, (mode & 2u) != 0);
            };
            mixRemote(0, buffers[kBusWm0Main], pb.remote_mixer.main0, pb.remote_dpop.main0);
            mixRemote(1, buffers[kBusWm0Aux], pb.remote_mixer.aux0, pb.remote_dpop.aux0);
            mixRemote(2, buffers[kBusWm1Main], pb.remote_mixer.main1, pb.remote_dpop.main1);
            mixRemote(3, buffers[kBusWm1Aux], pb.remote_mixer.aux1, pb.remote_dpop.aux1);
            mixRemote(4, buffers[kBusWm2Main], pb.remote_mixer.main2, pb.remote_dpop.main2);
            mixRemote(5, buffers[kBusWm2Aux], pb.remote_mixer.aux2, pb.remote_dpop.aux2);
            mixRemote(6, buffers[kBusWm3Main], pb.remote_mixer.main3, pb.remote_dpop.main3);
            mixRemote(7, buffers[kBusWm3Aux], pb.remote_mixer.aux3, pb.remote_dpop.aux3);
        }
    }

    template <typename Reader>
    static uint32_t ResampleAudio(Reader&& readSample, int16_t* out, uint32_t count, int16_t* lastSamples,
                                  uint32_t pos, uint32_t ratio, uint16_t srcType,
                                  const int16_t* coeffs = nullptr) {
        if (coeffs && srcType == 0) {
            std::array<int16_t, 4> temp{};
            std::memcpy(temp.data(), lastSamples, sizeof(int16_t) * 4);
            uint32_t idx = 4;
            uint32_t readSamples = 0;
            for (uint32_t i = 0; i < count; ++i) {
                pos += ratio;
                while (pos >= 0x10000u) {
                    temp[idx++ & 3] = readSample(readSamples++);
                    pos -= 0x10000u;
                }

                const uint16_t fracIndex = static_cast<uint16_t>(((pos & 0xffffu) >> 9) << 2);
                const int16_t* c = coeffs + fracIndex;
                const int64_t t0 = temp[idx++ & 3];
                const int64_t t1 = temp[idx++ & 3];
                const int64_t t2 = temp[idx++ & 3];
                const int64_t t3 = temp[idx++ & 3];
                out[i] = ClampS16((t0 * c[0] + t1 * c[1] + t2 * c[2] + t3 * c[3]) >> 15);
            }
            lastSamples[3] = temp[--idx & 3];
            lastSamples[2] = temp[--idx & 3];
            lastSamples[1] = temp[--idx & 3];
            lastSamples[0] = temp[--idx & 3];
            return pos & 0xffffu;
        }

        // SRCTYPE_POLYPHASE (0) without a table and SRCTYPE_LINEAR (1) both degrade to
        // LINEAR; anything else (SRCTYPE_NEAREST or undefined) reads the accelerator 1:1
        // and ignores the ratio, matching DSPHLE's ResampleAudio branch order.
        if (srcType != 0 && srcType != 1) {
            for (uint32_t i = 0; i < count; ++i) {
                out[i] = readSample(i);
            }
            if (count >= 4) {
                std::memcpy(lastSamples, out + count - 4, sizeof(int16_t) * 4);
            }
            return pos;
        }

        std::array<int16_t, 4> temp{};
        std::memcpy(temp.data(), lastSamples, sizeof(int16_t) * 4);
        uint32_t idx = 4;
        uint32_t readSamples = 0;
        for (uint32_t i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000u) {
                temp[idx++ & 3] = readSample(readSamples++);
                pos -= 0x10000u;
            }
            const uint16_t frac = pos & 0xffffu;
            if (frac == 0) {
                out[i] = temp[idx++ & 3];
                idx += 3;
            } else {
                const int32_t s0 = temp[idx++ & 3];
                const int32_t s1 = temp[idx++ & 3];
                idx += 2;
                out[i] = static_cast<int16_t>((s0 * static_cast<uint16_t>(-frac) + s1 * frac) >> 16);
            }
        }
        lastSamples[3] = temp[--idx & 3];
        lastSamples[2] = temp[--idx & 3];
        lastSamples[1] = temp[--idx & 3];
        lastSamples[0] = temp[--idx & 3];
        return pos & 0xffffu;
    }

    // `coeffs` is the DROM base; the bank is selected here, per voice, exactly
    // where GetInputSamples selects it.
    // Resample's work for one voice in a single pass, the accelerator's and the converter's state in locals: on the
    // Xenon, Accelerator::ReadSample's stores to the PB after every sample and the converter's 4-sample ring in memory
    // each came straight back as loads (load-hit-store, ~40 cycles each), ~350 cycles a sample. The same arithmetic
    // as Accelerator::ReadSample and ResampleAudio; false for the converter types it doesn't cover.
    static bool ResampleFast(AXPBWii& pb, int16_t* out, uint32_t count, const int16_t* drom) {
        const uint16_t srcType = pb.src_type;
        const int16_t* const coeffs = VoiceCoefficients(drom, pb.coef_select);
        const bool poly = coeffs && srcType == 0;
        if (!poly && srcType != 0 && srcType != 1) {
            return false;
        }
        const uint32_t start = Hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo) & 0x3fffffffu;
        const uint32_t end = Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo) & 0x3fffffffu;
        uint32_t cur = Hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo) & 0xbfffffffu;
        const uint32_t format = pb.audio_addr.sample_format;
        const uint32_t size = format & 3u, decode = (format >> 2) & 3u;
        const uint32_t gainScale = (format >> 4) & 3u;
        const uint32_t gainShift = gainScale == 1 ? 0 : (gainScale == 2 ? 16 : 11);
        const int32_t gain = static_cast<int16_t>(pb.adpcm.gain);
        const bool looping = pb.audio_addr.looping != 0;
        const bool stream = pb.is_stream == 1;
        uint32_t ps = pb.adpcm.pred_scale & 0x7f;
        int32_t yn1 = pb.adpcm.yn1, yn2 = pb.adpcm.yn2;
        int32_t c1 = pb.adpcm.coefs[((ps >> 4) & 7) * 2], c2 = pb.adpcm.coefs[((ps >> 4) & 7) * 2 + 1];
        bool stopped = false, read = false;
        AramWindow win{};
        auto byteAt = [&win](uint32_t a) __attribute__((always_inline)) -> uint32_t {
            if (a - win.begin < win.end - win.begin) {
                return win.host[a - win.begin];
            }
            if (ResolveAramWindow(a, win)) {
                return win.host[a - win.begin];
            }
            return ReadAramByteSlow(a);
        };
        auto next = [&]() __attribute__((always_inline)) -> int32_t {
            if (stopped) {
                return 0;
            }
            read = true;
            uint32_t raw;
            if (size == 0) {
                const uint32_t b = byteAt(cur >> 1);
                raw = (cur & 1) ? (b & 0xf) : (b >> 4);
            } else if (size == 1) {
                raw = byteAt(cur);
            } else if (size == 2) {
                raw = (byteAt(cur * 2) << 8) | byteAt(cur * 2 + 1);
            } else {
                raw = 0;
            }
            int32_t value;
            uint32_t step = 2;
            if (decode == 0) {
                raw &= 0xf;
                const int32_t nibble = raw >= 8 ? static_cast<int32_t>(raw) - 16 : static_cast<int32_t>(raw);
                const int32_t decoded = (1 << (ps & 0xf)) * nibble + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
                value = decoded < -0x7fff ? -0x7fff : (decoded > 0x7fff ? 0x7fff : decoded);
                yn2 = yn1;
                yn1 = value;
                ++cur;
                if ((end & 0xf) == 0 && cur == end) {
                    cur = start + 1;
                } else if ((end & 0xf) == 1 && cur == end - 1) {
                    cur = start;
                } else if ((cur & 15) == 0) {
                    ps = byteAt((cur & ~15u) >> 1) & 0x7f;
                    c1 = pb.adpcm.coefs[((ps >> 4) & 7) * 2];
                    c2 = pb.adpcm.coefs[((ps >> 4) & 7) * 2 + 1];
                    cur += 2;
                    step += 2;
                }
            } else {
                const int32_t pcm = static_cast<int16_t>(raw);
                value = static_cast<int16_t>(((gain * pcm) >> gainShift) + ((c1 * yn1) >> gainShift) +
                                             ((c2 * yn2) >> gainShift));
                yn2 = yn1;
                yn1 = value;
                if (decode != 1) {
                    ++cur;
                }
            }
            if (cur == end + step - 1) {
                cur = start;
                stopped = true;
                if (looping) {
                    ps = pb.adpcm_loop_info.pred_scale & 0x7f;
                    c1 = pb.adpcm.coefs[((ps >> 4) & 7) * 2];
                    c2 = pb.adpcm.coefs[((ps >> 4) & 7) * 2 + 1];
                    if (!stream) {
                        yn1 = static_cast<int16_t>(pb.adpcm_loop_info.yn1);
                        yn2 = static_cast<int16_t>(pb.adpcm_loop_info.yn2);
                    }
                    stopped = false;
                } else {
                    pb.running = 0;
                }
            }
            cur &= 0xbfffffffu;
            return value;
        };
        // The converter's last four input samples, oldest first.
        int32_t s0 = pb.src.last_samples[0], s1 = pb.src.last_samples[1], s2 = pb.src.last_samples[2],
                s3 = pb.src.last_samples[3];
        uint32_t pos = pb.src.cur_addr_frac;
        const uint32_t ratio = Hilo(pb.src.ratio_hi, pb.src.ratio_lo);
        for (uint32_t i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000u) {
                const int32_t v = next();
                s0 = s1;
                s1 = s2;
                s2 = s3;
                s3 = v;
                pos -= 0x10000u;
            }
            if (poly) {
                const int16_t* c = coeffs + ((((pos & 0xffffu) >> 9) << 2) & 0xffffu);
                const int64_t acc = static_cast<int64_t>(s0) * c[0] + static_cast<int64_t>(s1) * c[1] +
                                    static_cast<int64_t>(s2) * c[2] + static_cast<int64_t>(s3) * c[3];
                const int64_t r = acc >> 15;
                out[i] = static_cast<int16_t>(r < -0x8000 ? -0x8000 : (r > 0x7fff ? 0x7fff : r));
            } else {
                const uint32_t frac = pos & 0xffffu;
                if (frac == 0) {
                    out[i] = static_cast<int16_t>(s0);
                } else {
                    out[i] = static_cast<int16_t>((s0 * static_cast<int32_t>(static_cast<uint16_t>(-frac)) +
                                                   s1 * static_cast<int32_t>(frac)) >> 16);
                }
            }
        }
        pb.src.last_samples[0] = static_cast<int16_t>(s0);
        pb.src.last_samples[1] = static_cast<int16_t>(s1);
        pb.src.last_samples[2] = static_cast<int16_t>(s2);
        pb.src.last_samples[3] = static_cast<int16_t>(s3);
        pb.src.cur_addr_frac = static_cast<uint16_t>(pos & 0xffffu);
        if (read) {
            pb.audio_addr.cur_addr_hi = static_cast<uint16_t>(cur >> 16);
            pb.audio_addr.cur_addr_lo = static_cast<uint16_t>(cur);
            pb.adpcm.yn1 = static_cast<int16_t>(yn1);
            pb.adpcm.yn2 = static_cast<int16_t>(yn2);
            pb.adpcm.pred_scale = static_cast<uint16_t>(ps);
        }
        return true;
    }

    static void Resample(Accelerator& accel, AXPBWii& pb, int16_t* out, uint32_t count,
                         const int16_t* coeffs) {
        if (ResampleFast(pb, out, count, coeffs)) {
            return;
        }
        pb.src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
            [&accel](uint32_t) {
                return accel.ReadSample();
            },
            out, count, pb.src.last_samples, pb.src.cur_addr_frac,
            Hilo(pb.src.ratio_hi, pb.src.ratio_lo), pb.src_type,
            VoiceCoefficients(coeffs, pb.coef_select)));
    }

    static void MixAdd(int* out, const int16_t* input, uint32_t count, VolumeData& vd, int16_t& dpop, bool ramp) {
        // int16 x uint16 always fits in int32, so the 64-bit clamp the generic
        // helper performs is unnecessary here.
        const uint16_t delta = ramp ? vd.volume_delta : 0;
        vd.volume = AxMixKernels::MixAddRamp(out, input, count, vd.volume, delta, dpop);
    }

    static void LowPassFilter(int16_t* samples, uint32_t count, PBLowPassFilter& filter) {
        for (uint32_t i = 0; i < count; ++i) {
            filter.yn1 = samples[i] = ClampS16((filter.a0 * static_cast<int32_t>(samples[i]) +
                                                filter.b0 * static_cast<int32_t>(filter.yn1)) >> 15);
        }
    }

    static void BiquadFilter(int16_t* samples, uint32_t count, PBBiquadFilter& filter) {
        for (uint32_t i = 0; i < count; ++i) {
            const int16_t xn0 = samples[i];
            int64_t value = 0;
            value += filter.b0 * static_cast<int32_t>(xn0);
            value += filter.b1 * static_cast<int32_t>(filter.xn1);
            value += filter.b2 * static_cast<int32_t>(filter.xn2);
            value += filter.a1 * static_cast<int32_t>(filter.yn1);
            value += filter.a2 * static_cast<int32_t>(filter.yn2);
            value <<= 2;
            value += (value & 0x10000) ? 0x8000 : 0x7fff;
            const int16_t yn0 = ClampS16(value >> 16);
            filter.xn2 = filter.xn1;
            filter.yn2 = filter.yn1;
            filter.xn1 = xn0;
            filter.yn1 = yn0;
            samples[i] = yn0;
        }
    }

    void MixAUXSamples(uint32_t auxId, uint32_t writeAddr, uint32_t readAddr, uint16_t volume) {
        AxScopeTimer scopeTimer(g_axAuxNs);
        std::array<uint16_t, kAxSamplesPerFrame> ramp{};
        GenerateVolumeRamp(ramp.data(), m_lastAuxVolumes[auxId], volume, ramp.size());
        m_lastAuxVolumes[auxId] = volume;
        std::array<int*, 3> src{};
        if (auxId == 0) src = {m_bus[kBusAuxAL].data(), m_bus[kBusAuxAR].data(), m_bus[kBusAuxAS].data()};
        if (auxId == 1) src = {m_bus[kBusAuxBL].data(), m_bus[kBusAuxBR].data(), m_bus[kBusAuxBS].data()};
        if (auxId == 2) src = {m_bus[kBusAuxCL].data(), m_bus[kBusAuxCR].data(), m_bus[kBusAuxCS].data()};
        if (writeAddr) {
            for (int* buffer : src) {
                WriteAuxOutBuffer(writeAddr, buffer, kAxSamplesPerFrame);
                writeAddr += kAxSamplesPerFrame * sizeof(int32_t);
            }
        }
        std::array<int*, 3> dst = {m_bus[kBusMainL].data(), m_bus[kBusMainR].data(), m_bus[kBusMainS].data()};
        std::array<int, kAxSamplesPerFrame> aux{};
        for (int* buffer : dst) {
            ReadAuxInBuffer(readAddr, aux.data(), kAxSamplesPerFrame);
            readAddr += kAxSamplesPerFrame * sizeof(int32_t);
            AxMixKernels::MixAccumRamp32(buffer, aux.data(), ramp.data(), kAxSamplesPerFrame);
        }
    }

    void UploadAUXMixLRSC(int auxId, uint32_t* addresses, uint16_t volume) {
        AxScopeTimer scopeTimer(g_axAuxNs);
        int* auxLeft = auxId ? m_bus[kBusAuxBL].data() : m_bus[kBusAuxAL].data();
        int* auxRight = auxId ? m_bus[kBusAuxBR].data() : m_bus[kBusAuxAR].data();
        int* auxSurround = auxId ? m_bus[kBusAuxBS].data() : m_bus[kBusAuxAS].data();
        int* auxCBuffer = auxId ? m_bus[kBusAuxCS].data() : m_bus[kBusAuxCR].data();
        WriteAuxOutBuffer(addresses[0], auxLeft, kAxSamplesPerFrame);
        WriteAuxOutBuffer(addresses[0] + kAxSamplesPerFrame * sizeof(int32_t), auxRight, kAxSamplesPerFrame);
        WriteAuxOutBuffer(addresses[0] + 2 * kAxSamplesPerFrame * sizeof(int32_t), auxSurround, kAxSamplesPerFrame);
        WriteAuxOutBuffer(addresses[1], auxCBuffer, kAxSamplesPerFrame);
        std::array<uint16_t, kAxSamplesPerFrame> ramp{};
        GenerateVolumeRamp(ramp.data(), m_lastAuxVolumes[auxId], volume, ramp.size());
        m_lastAuxVolumes[auxId] = volume;
        std::array<int*, 4> mixDest = {m_bus[kBusMainL].data(), m_bus[kBusMainR].data(),
                                       m_bus[kBusMainS].data(), m_bus[kBusAuxCL].data()};
        std::array<int, kAxSamplesPerFrame> temp{};
        for (uint32_t i = 0; i < mixDest.size(); ++i) {
            ReadAuxInBuffer(addresses[2 + i], temp.data(), kAxSamplesPerFrame);
            AxMixKernels::MixAccumRamp32(mixDest[i], temp.data(), ramp.data(),
                                         kAxSamplesPerFrame);
        }
    }

    void OutputSamples(uint32_t lrAddr, uint32_t surroundAddr, uint16_t volume, bool uploadAuxC) {
        AxScopeTimer scopeTimer(g_axOutNs);
        std::array<uint16_t, kAxSamplesPerFrame> ramp{};
        GenerateVolumeRamp(ramp.data(), m_lastMainVolume, volume, ramp.size());
        m_lastMainVolume = volume;
        WriteGuestS32Buffer(surroundAddr, m_bus[kBusMainS].data(), kAxSamplesPerFrame);
        if (uploadAuxC) {
            WriteGuestS32Buffer(surroundAddr + kAxSamplesPerFrame * sizeof(int32_t),
                                m_bus[kBusAuxCL].data(), kAxSamplesPerFrame);
        }
        std::array<int16_t, kAxSamplesPerFrame * 2> pcm{};
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            const int16_t left = ClampS16((static_cast<int64_t>(m_bus[kBusMainL][i]) * ramp[i]) >> 15);
            const int16_t right = ClampS16((static_cast<int64_t>(m_bus[kBusMainR][i]) * ramp[i]) >> 15);
            // OUTPUT is destructive on the DSP: the main buses are left holding the ramped,
            // clamped result (not the wide accumulator) so any mixing after it sees that value.
            m_bus[kBusMainL][i] = left;
            m_bus[kBusMainR][i] = right;
            pcm[i * 2] = right;
            pcm[i * 2 + 1] = left;
        }
        // The AI frame (contiguous right/left interleaved) lands in guest memory directly
        // even from the worker: its only reader, PushAudioBlock, runs after Audio_HLE_Tick
        // has joined the worker, so the guest never observes a half-written frame.
        if (uint8_t* host = MixResolveRange(lrAddr, pcm.size() * sizeof(int16_t))) {
            for (size_t i = 0; i < pcm.size(); ++i) {
                BigEndian::Write16(host + i * sizeof(uint16_t), static_cast<uint16_t>(pcm[i]));
            }
        } else {
            for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
                MixWrite16(lrAddr + i * 4, static_cast<uint16_t>(pcm[i * 2]));
                MixWrite16(lrAddr + i * 4 + 2, static_cast<uint16_t>(pcm[i * 2 + 1]));
            }
        }
    }

    void OutputWMSamples(uint32_t* addresses) {
        const AXBuffers all = MixBuffers();
        const std::array<int*, 4> buffers = {all[kBusWm0Main], all[kBusWm1Main], all[kBusWm2Main],
                                             all[kBusWm3Main]};
        for (uint32_t i = 0; i < buffers.size(); ++i) {
            for (uint32_t j = 0; j < kAxWiimoteSamplesPerFrame; ++j) {
                MixWrite16(addresses[i] + j * 2, static_cast<uint16_t>(ClampS16(buffers[i][j])));
            }
        }
    }

    // Aux OUT/IN stay off guest memory during a deferred mix, since __AXProcessAux reads a mix
    // result inside the same __AXOutNewFrame that produced it: OUT shadows to a host buffer
    // JoinMix publishes one AX frame later (a 3 ms older reverb tap, not a dry-signal change),
    // and IN snapshots at mail time to match a synchronous mix. Reads check this frame's shadow
    // first, so a same-buffer write/read still behaves like a synchronous read-back.
    void WriteAuxOutBuffer(uint32_t addr, const int* src, uint32_t count) {
        if (!m_deferredAux) {
            WriteGuestS32Buffer(addr, src, count);
            return;
        }
        if (addr == 0) {
            return;
        }
        if (m_auxOutCount >= m_auxOut.size()) {
            ReportAuxShadowOverflow();
            return;
        }
        AuxBlock& block = m_auxOut[m_auxOutCount++];
        block.addr = addr;
        std::memcpy(block.data.data(), src, count * sizeof(int32_t));
    }

    void ReadAuxInBuffer(uint32_t addr, int* dst, uint32_t count) {
        if (m_deferredAux) {
            for (uint32_t i = m_auxOutCount; i-- > 0;) {
                if (m_auxOut[i].addr == addr) {
                    std::memcpy(dst, m_auxOut[i].data.data(), count * sizeof(int32_t));
                    return;
                }
            }
            for (uint32_t i = 0; i < m_auxInCount; ++i) {
                if (m_auxIn[i].addr == addr) {
                    std::memcpy(dst, m_auxIn[i].data.data(), count * sizeof(int32_t));
                    return;
                }
            }
        }
        ReadGuestS32Buffer(addr, dst, count);
    }

    // Guest thread only, with the worker joined.
    void PublishAuxOutputs() {
        for (uint32_t i = 0; i < m_auxOutCount; ++i) {
            WriteGuestS32Buffer(m_auxOut[i].addr, m_auxOut[i].data.data(), kAxSamplesPerFrame);
        }
        // Publish exactly once: __AXProcessAux may process the aux buffer in
        // place, so replaying the shadow at the next join would overwrite the
        // reverb result the guest just computed.
        m_auxOutCount = 0;
    }

    void ReportAuxShadowOverflow() {
        if (m_loggedAuxShadowOverflow.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        RT_LOGF(RT_TAG_AUDIO, "aux-out shadow overflow; dropped an aux upload\n");
        std::fflush(stderr);
    }

    bool EnsureMixWorker() {
        if (m_mixThread.joinable()) {
            return true;
        }
        if (g_mixMem1.load(std::memory_order_relaxed) == nullptr) {
            return false;
        }
        RT_LOGF(RT_TAG_AUDIO, "starting the AX/DSP mix worker thread\n");
        std::fflush(stderr);
        m_mixStop = false;
        m_mixPending = false;
        m_mixActive = false;
        try {
            m_mixThread = std::thread([this] { MixWorkerMain(); });
        } catch (const std::system_error&) {
            RT_LOGF(RT_TAG_AUDIO, "failed to start the mix worker; mixing inline\n");
            std::fflush(stderr);
            return false;
        }
        return true;
    }

    void MixWorkerMain() {
        t_onMixWorker = true;
#if defined(__PPC__)
        // Xbox 360: off the game thread's hardware thread (a new thread starts on its creator's), onto the second core.
        xsdk_thread_move(2);
#endif
        for (;;) {
            // The blocks come in runs: the next one is likely on its way.
            for (int i = 0; i < 6000 && !m_mixPending.load(std::memory_order_acquire); ++i) Pause();
            if (!m_mixPending.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> lock(m_mixMutex);
                m_mixAsleep.store(true, std::memory_order_seq_cst);
                m_mixWake.wait(lock, [this] { return m_mixStop || m_mixPending.load(std::memory_order_seq_cst); });
                m_mixAsleep.store(false, std::memory_order_seq_cst);
                if (!m_mixPending.load(std::memory_order_acquire)) {
                    return;
                }
            }
            m_mixPending.store(false, std::memory_order_relaxed);

            const auto mixT0 = std::chrono::steady_clock::now();
            try {
                ExecuteCommandList(m_mixLayout, m_mixCmdListSize);
            } catch (const std::exception& error) {
                ReportMixWorkerFailure(error.what());
            } catch (...) {
                ReportMixWorkerFailure("unknown exception");
            }

            g_axMixNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - mixT0).count()), std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(m_mixMutex);
                m_mixActive.store(false, std::memory_order_release);
            }
            m_mixIdle.notify_all();
        }
    }

    void ReportMixWorkerFailure(const char* what) {
        if (m_loggedMixWorkerFailure.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        RT_LOGF(RT_TAG_AUDIO, "worker aborted a command list: %s\n", what);
        std::fflush(stderr);
    }

    void FxWorkerMain() {
#if defined(__PPC__)
        // on 3 the reverb (~12 ms a frame) halved the mix's core (2), and the game
        // waited on the mix. Core 0 is lightly used: hardware thread 1. zfx3.txt: back on 3.
        { unsigned hw = 3; if (FILE* f = std::fopen("game:/zfxhw.txt", "rb")) { if (std::fscanf(f, "%u", &hw) != 1 || hw > 5) hw = 3; std::fclose(f); } xsdk_thread_move(hw); }
#endif
        uint32_t done = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(m_fxMutex);
                m_fxWake.wait(lock, [this, done] { return m_fxStop || m_fxPosted.load(std::memory_order_acquire) != done; });
                if (m_fxStop) return;
            }
            const FxItem item = m_fxQueue[(done + 1) % m_fxQueue.size()];
            const auto fxT0 = std::chrono::steady_clock::now();
            for (uint32_t i = 0; i < 3; ++i) {
                std::memcpy(Memory::GetPointer(kFxScratch + i * kFxBytes, kFxBytes), item.block->data[i], kFxBytes);
                Memory::Write32(kFxStack + 8 + 4 * i, kFxScratch + i * kFxBytes);
            }
#if defined(__PPC__)
            asm volatile("or 1,1,1" ::: "memory");   // low hardware priority: the mix on thread 2 (same core) is what the game waits for
#endif
            {
                int32_t* const io[3] = {reinterpret_cast<int32_t*>(Memory::GetPointer(kFxScratch, kFxBytes)),
                                        reinterpret_cast<int32_t*>(Memory::GetPointer(kFxScratch + kFxBytes, kFxBytes)),
                                        reinterpret_cast<int32_t*>(Memory::GetPointer(kFxScratch + 2 * kFxBytes, kFxBytes))};
                auto guest = [&] { fx_801A39C0(&m_fxCtx, kFxStack, kFxStack + 8, item.state, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0); };
#if defined(__PPC__)
                // The first 48 blocks run both ways on the same input and compare every output sample
                // and the whole state; one difference turns the native reverb off for the session.
                static int checks = 0;
                static uint32_t blockNo = 0;
                ++blockNo;
                static bool nativeOk = io[0] && io[1] && io[2];
                if (nativeOk && (checks < 48 || blockNo % 512 == 0)) {   // and every 512th block after
                    NativeReverb::Snap before;
                    if (!NativeReverb::Save(item.state, io, before) || !NativeReverb::Run(item.state, io[0], io[1], io[2])) {
                        guest();
                    } else {
                        ++checks;
                        std::vector<uint8_t> nat(3 * kFxBytes + 328);
                        for (int c = 0; c < 3; ++c) std::memcpy(nat.data() + c * kFxBytes, io[c], kFxBytes);
                        std::memcpy(nat.data() + 3 * kFxBytes, Memory::GetPointer(item.state, 328), 328);
                        NativeReverb::Restore(before);
                        guest();
                        uint32_t bad = 0, firstAt = 0xFFFFFFFFu;
                        for (int c = 0; c < 3; ++c)
                            for (uint32_t i = 0; i < kFxBytes; ++i)
                                if (nat[c * kFxBytes + i] != reinterpret_cast<uint8_t*>(io[c])[i]) { if (!bad) firstAt = c * kFxBytes + i; ++bad; }
                        const uint8_t* const st = Memory::GetPointer(item.state, 328);
                        for (uint32_t i = 0; i < 328; ++i)
                            if (nat[3 * kFxBytes + i] != st[i]) { if (!bad) firstAt = 0x10000u + i; ++bad; }
                        if (bad) {
                            nativeOk = false;
                            RT_LOGF(RT_TAG_AUDIO, "native reverb: %u bytes differ from the guest's (first at %X, check %d); off\n", bad, firstAt, checks);
                        } else if (checks == 48 || checks % 100 == 0) {
                            RT_LOGF(RT_TAG_AUDIO, "native reverb: %d blocks identical to the guest's; on\n", checks);
                        }
                    }
                } else if (!nativeOk || !NativeReverb::Run(item.state, io[0], io[1], io[2])) {
                    guest();
                }
#else
                guest();
#endif
            }
#if defined(__PPC__)
            asm volatile("or 2,2,2" ::: "memory");
#endif
            for (uint32_t i = 0; i < 3; ++i)
                std::memcpy(item.block->data[i], Memory::GetPointer(kFxScratch + i * kFxBytes, kFxBytes), kFxBytes);
            g_axFxNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - fxT0).count()), std::memory_order_relaxed);
            ++done;
            {
                std::lock_guard<std::mutex> lock(m_fxMutex);
                m_fxDone.store(done, std::memory_order_release);
            }
            m_fxIdle.notify_all();
        }
    }

    struct FxItem { FxBlock* block = nullptr; uint32_t state = 0; };
    std::array<FxLine, 4> m_fxLines{};
    std::array<FxItem, 32> m_fxQueue{};                       // more than the lines' blocks: never full
    std::atomic<uint32_t> m_fxPosted{0}, m_fxDone{0};
    uint32_t m_fxNext = 0;
    bool m_fxUsable = true, m_fxStop = false;
    CpuContext m_fxCtx{};
    std::thread m_fxThread;
    std::mutex m_fxMutex;
    std::condition_variable m_fxWake, m_fxIdle;

    mutable std::mutex m_mutex;
    MailState m_mailState = MailState::WaitingForCmdListSize;
    bool m_toDspBusy = false;
    uint32_t m_cmdListSize = 0;
    std::array<uint16_t, 512> m_cmdList{};
    std::deque<uint32_t> m_cpuMails;
    uint32_t m_lastCpuMail = 0;
    uint32_t m_compressorPos = 0;
    uint32_t m_deferredResumeCallbacks = 0;
    uint32_t m_ucodeCrc = 0;
    PBLayout m_pbLayout = PBLayout::Unknown;
    AXCommandLayout m_commandLayout = AXCommandLayout::Auto;
    bool m_triedLoadCoeffs = false;
    bool m_hasCoeffs = false;
    std::array<int16_t, 0x800> m_coeffs{};
    // Indexed by AxBus. The wiimote buses live in their own array because they
    // are 18 samples per frame rather than 96.
    std::array<std::array<int, kAxSamplesPerFrame>, kAxRegularBusCount> m_bus{};
    std::array<std::array<int, kAxWiimoteSamplesPerFrame>, kAxWiimoteBusCount> m_wmBus{};
    // the second voice thread (VoiceHelperMain).
    std::array<std::array<int, kAxSamplesPerFrame>, kAxRegularBusCount> m_vBus{};
    std::array<std::array<int, kAxWiimoteSamplesPerFrame>, kAxWiimoteBusCount> m_vWm{};
    std::array<uint32_t, 256> m_vList{};
    uint32_t m_vCount = 0;
    bool m_vNewFilter = false, m_vOld = false, m_vStarted = false, m_vFailed = false;
    std::atomic<uint32_t> m_vGo{0}, m_vDone{0};
    std::mutex m_vMutex;
    std::condition_variable m_vWake;
    uint16_t m_lastMainVolume = 0x8000;
    std::array<uint16_t, 3> m_lastAuxVolumes{};

    // Mix worker handshake.
    std::thread m_mixThread;
    mutable std::mutex m_mixMutex;
    std::condition_variable m_mixWake;  // guest -> worker
    std::condition_variable m_mixIdle;  // worker -> guest
    bool m_mixStop = false;
    std::atomic<bool> m_mixPending{false};   // a list waits for the worker
    std::atomic<bool> m_mixActive{false};    // a list was handed over and isn't done
    std::atomic<bool> m_mixAsleep{false};
    bool m_mixWorkerEnabled = false;
    AXCommandLayout m_mixLayout = AXCommandLayout::New;
    uint32_t m_mixCmdListSize = 0;
    std::atomic<bool> m_loggedMixWorkerFailure{false};
    std::atomic<bool> m_loggedAuxShadowOverflow{false};
    std::atomic<bool> m_loggedUnknownCommand{false};
    std::atomic<bool> m_loggedCmdListTruncated{false};

    // Aux marshalling. m_deferredAux is written by the guest thread before the
    // worker is signalled and read by whichever thread runs the mix.
    bool m_deferredAux = false;
    uint32_t m_auxOutCount = 0;
    uint32_t m_auxInCount = 0;
    std::array<AuxBlock, 24> m_auxOut{};
    std::array<AuxBlock, 24> m_auxIn{};
};

AXWii& Instance() {
    static AXWii ax;
    return ax;
}

} // namespace

void Init() {
    InitAram();
    Instance().Initialize();
}

void InitForAXOut(CpuContext* ctx) {
    Init();
    g_axTaskPtr = kAxDspTaskAddr;
    Memory::Write32(g_axTaskPtr + 0x00u, 1);
    Memory::Write32(g_axTaskPtr + 0x04u, 0);
    Memory::Write32(g_axTaskPtr + 0x0cu, kAxIramMmemAddr);
    Memory::Write32(g_axTaskPtr + 0x14u, 0);
    Memory::Write32(g_axTaskPtr + 0x18u, kAxDramMmemAddr);
    Memory::Write32(g_axTaskPtr + 0x1cu, kAxDramLength);
    Memory::Write32(g_axTaskPtr + 0x20u, kAxDramDspAddr);
    Memory::Write32(g_axTaskPtr + 0x28u, kAxInitCallback);
    Memory::Write32(g_axTaskPtr + 0x2cu, kAxResumeCallback);
    Memory::Write32(g_axTaskPtr + 0x30u, kAxDoneCallback);
    Memory::Write32(g_axTaskPtr + 0x34u, kAxRequestCallback);
    if (ctx) {
        const uint32_t r13 = ctx->gpr[13];
        Memory::Write32(g_axTaskPtr + 0x10u, Memory::Read16(r13 - kAxTaskField10Sda));
        Memory::Write16(g_axTaskPtr + 0x24u, Memory::Read16(r13 - kAxTaskField24Sda));
        Memory::Write16(g_axTaskPtr + 0x26u, Memory::Read16(r13 - kAxTaskField26Sda));
    }
    Instance().ConfigureFromTask(g_axTaskPtr);
    LinkSingleDspTask(g_axTaskPtr);
    if (ctx) {
        const uint32_t r13 = ctx->gpr[13];
        Memory::Write32(r13 - kAxDspLiveFlagSda, 1);
        Memory::Write32(r13 - kAxDspLiveAuxSda, 0);
    }
}

void Stop() {
    Instance().Stop();
}

uint32_t CheckInit() {
    return ReadGuestU32OrZero(kDspInitializedAddr);
}

uint32_t AddTask(uint32_t taskPtr) {
    if (taskPtr == 0) {
        return 0;
    }

    MarkDspInitialized();
    Instance().ConfigureFromTask(taskPtr);
    const uint32_t firstTask = ReadGuestU32OrZero(kDspFirstTaskAddr);
    if (firstTask == 0) {
        LinkSingleDspTask(taskPtr);
    } else {
        const uint32_t oldCurrent = ReadGuestU32OrZero(kDspCurrentTaskAddr);
        Memory::TryWrite32(oldCurrent + 0x38u, taskPtr);
        Memory::TryWrite32(taskPtr + 0x38u, 0);
        Memory::TryWrite32(taskPtr + 0x3cu, oldCurrent);
        Memory::TryWrite32(kDspCurrentTaskAddr, taskPtr);
    }
    Memory::TryWrite32(taskPtr + 0x00u, 0);
    Memory::TryWrite32(taskPtr + 0x08u, 1);
    if (taskPtr == ReadGuestU32OrZero(kDspFirstTaskAddr)) {
        AssertTask(taskPtr);
    }
    return taskPtr;
}

void SendMailToDSP(uint32_t mail) {
    Instance().SendMail(mail);
}

uint32_t CheckMailToDSP() {
    return Instance().CheckMailToDSP();
}

uint32_t CheckMailFromDSP() {
    return Instance().CheckMailFromDSP();
}

uint32_t ReadMailFromDSP() {
    return Instance().ReadMailFromDSP();
}

uint32_t AssertTask(uint32_t taskPtr) {
    if (taskPtr != 0) {
        g_axTaskPtr = taskPtr;
        Memory::TryWrite32(kDspAssertPendingAddr, 1);
        Memory::TryWrite32(kDspAssertTaskAddr, taskPtr);
        Memory::TryWrite32(kDspRunningTaskAddr, taskPtr);
        Memory::Write32(taskPtr, 1);
        Instance().QueueResumeCallback();
    }
    return taskPtr;
}

void ServiceDeferredCallbacks() {
    Instance().ServiceDeferredCallbacks();
}

void InitAram() {
    // Retire cached host sample windows: the guest memory map may have been rebuilt since
    // the last AX session, so the worker (which caches a window thread_local) must be idle
    // across the generation bump and region-base refresh.
    Instance().JoinMix();
    RefreshMixMemoryMap();
    g_aramWindowGeneration.fetch_add(1, std::memory_order_relaxed);
}

extern "C" bool XnReverbDefer(CpuContext* ctx, uint32_t buffers, uint32_t state) {
    if (g_fxInline) return false;
    AXWii::FxJob job{{}, state};
    for (uint32_t i = 0; i < 3; ++i) job.buffers[i] = Memory::Read32(buffers + 4 * i);
    return Instance().DeferFx(ctx, job);
}
extern "C" void XnReverbSync() { Instance().JoinFx(); }

bool MixWorkerBusy() { return Instance().MixBusy(); }

void JoinMixWorker() {
    Instance().JoinMix();
}

void ShutdownMixWorker() {
    Instance().ShutdownMixWorker();
}

void SetMixWorkerEnabled(bool enabled) {
    Instance().SetMixWorkerEnabled(enabled);
}

} // namespace AxDspHle
