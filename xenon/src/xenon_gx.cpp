// The GX API the runtime's HLE calls (Aurora's, on the PC), drawn on the Xbox 360 through xsdk: a first renderer.
// Vertices are put together on the CPU: model to view by the position matrices, then the projection and the viewport,
// to clip space for a 1280x720 target, the EFB's 640 columns stretched across it (NSMBW is 16:9). State comes from the
// GX calls and from the raw commands the HLE passes on (XF, BP, display lists). Textures are the Wii's formats decoded
// to A8R8G8B8, cached by address; GXCopyTex copies are read back and written to guest memory. TEV: up to 4 stages
// (gx.frag, from gen_frag.py), one texture coordinate; lighting, indirect textures and fog aren't drawn.
// Each header on its own, as the runtime includes them: dolphin/gx.h wraps them all in extern "C", where GCC refuses the
// C++ overload of GXSetArray that GXGeometry.h declares.
#include <stdint.h>
extern "C" uint64_t XenonIoUsAll();   // xenon_io.cpp
#ifdef XN_PTCHECK
#include <stdint.h>
extern "C" { extern uint32_t g_ptBp[256], g_ptXf[0x600]; void XnPtSeeTex(uint32_t map, const void* data, uint32_t w, uint32_t h, uint32_t fmt, uint32_t ws, uint32_t wt, uint32_t nearest); }
#define PTSEE(x) x
static inline void PtCol(uint32_t reg, uint32_t k, uint32_t r, uint32_t g, uint32_t b, uint32_t a) { const uint32_t at = reg + (k ? 0x20 : 0); g_ptBp[at] = k | a << 12 | r; g_ptBp[at + 1] = k | g << 12 | b; }
#else
#define PTSEE(x)
#endif
#include <stdint.h>
extern "C" { extern uint32_t g_ptRawSeq, g_ptRawCount, g_ptRawBytes, g_ptRawPrim, g_ptRawFmt; extern const uint8_t* g_ptRawAt; void XnPtFrame(); }
#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXBump.h>
#include <dolphin/gx/GXCommandList.h>
#include <dolphin/gx/GXCull.h>
#include <dolphin/gx/GXDispList.h>
#include <dolphin/gx/GXDraw.h>
#include <dolphin/gx/GXExtra.h>
#include <dolphin/gx/GXFifo.h>
#include <dolphin/gx/GXFrameBuffer.h>
#include <dolphin/gx/GXGeometry.h>
#include <dolphin/gx/GXGet.h>
#include <dolphin/gx/GXLighting.h>
#include <dolphin/gx/GXManage.h>
#include <dolphin/gx/GXPixel.h>
#include <dolphin/gx/GXTev.h>
#include <dolphin/gx/GXTexture.h>
#include <dolphin/gx/GXTransform.h>
#include <dolphin/gx/GXVert.h>
#include <dolphin/vi.h>

#include <algorithm>
#include <chrono>
#include <type_traits>
#include <new>
#include <condition_variable>
#include <thread>
#include <functional>
#include <mutex>
#include <array>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <unordered_map>
#include <vector>

extern "C" {
#include <xsdk/gpu.h>
#include <xsdk/log.h>
#include <xsdk/present.h>
#include <xsdk/display.h>
#include <xsdk/shader.h>
#include <xsdk/texture.h>
#include <xsdk/thread.h>
#include "gx_shaders.h"
#include "gx_fxaa.h"
#include "gx_blit.h"
#include "gx_blur4.h"
#include "gx_spec.h"
#include <xsdk/kernel.h>
extern "C" unsigned long long g_viSleepTicks;   // vi.cpp
extern "C" int XnInCredits();                     // xenon_extras.cpp
extern "C" void XnPainter(int);
}
#include <xxhash.h>
#include <string>
namespace nsmbw_controls { std::string GamepadGlyphFor(uint32_t wpadBit); }

void* GuestToHostPtr(uint32_t addr, size_t len);
extern "C" uint64_t KeQueryPerformanceFrequency(void);
void XenonOpenGamepads();   // below, with the SDL calls
extern "C" uint32_t xsdk_tiled_2d(uint32_t x, uint32_t y, uint32_t pitch_texels, uint32_t bytes_per_texel_log2);

extern "C" unsigned long long g_hleDlTicks, g_hleFifoTicks;   // below
extern "C" unsigned long long g_hleWordTicks, g_hleWords, g_wordPathTicks[16], g_wordPathN[16];   // gx_stubs.cpp
extern "C" unsigned long long g_dlPhTicks[8], g_dlPhN, g_dlProbeKind[4];   // gx_dl.cpp
static unsigned long long g_hleWordSeen = 0, g_hleWordsSeen = 0;
void XenonIoLog();
extern "C" void XnDlScanStats(float out[8]);
extern std::atomic<uint64_t> g_pollNanosAll;
extern std::atomic<uint64_t> g_axFxNs, g_axFxWaitNs, g_pollNanos, g_axJoinWaitNs, g_axMixNs, g_axVoices, g_axVoiceNs, g_axOutNs, g_axAuxNs, g_axResNs, g_axPbNs;   // hle/audio/audio.cpp: time in the audio poll
namespace {

// ---- state -------------------------------------------------------------------------------------------------------
struct AttrFmt { u8 cnt = 0, type = 0, frac = 0; };
struct Array { const u8* data = nullptr; u32 stride = 0; };
struct TexObj { const void* data; u16 w, h; u32 fmt; u32 wrapS, wrapT; u32 tlut; bool ci; bool nearest = false; };
static_assert(sizeof(TexObj) <= sizeof(GXTexObj));
struct TlutObj { const void* data; u32 fmt; u16 n; u16 gen = 0; };   // gen: the TMEM copy's contents (draw state cache)
static_assert(sizeof(TlutObj) <= sizeof(GXTlutObj));
struct TevStage { u32 colorIn[4] = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC}, alphaIn[4] = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA};
                  u32 cOp = GX_TEV_ADD, cBias = GX_TB_ZERO, cScale = GX_CS_SCALE_1, aOp = GX_TEV_ADD, aBias = GX_TB_ZERO, aScale = GX_CS_SCALE_1;
                  u32 texMap = GX_TEXMAP_NULL, texCoord = GX_TEXCOORD_NULL, kc = GX_TEV_KCSEL_1, ka = GX_TEV_KASEL_1;
                  u32 cDest = GX_TEVPREV, aDest = GX_TEVPREV; bool rasZero = false; u32 rswap = 0, tswap = 0; };
// A texture coordinate's generation, as XF's 0x40+ / 0x50+ hold it: the source row (0 position, 1 normal, 5 to 12
// TEX0 to TEX7), the matrix (an XF matrix id, GX_IDENTITY none), a 3x4 matrix's divide, and with dual texgen the
// post-transform matrix (GX_PTIDENTITY none) and normalising before it. Emboss and colour sources read TEX0.
struct TexGen { u32 row = 5, mtx = GX_IDENTITY; bool proj = false; u32 post = GX_PTIDENTITY; bool normalize = false; };

struct State {
    GXAttrType desc[GX_VA_MAX_ATTR] = {};
    AttrFmt fmt[GX_MAX_VTXFMT][GX_VA_MAX_ATTR];
    Array arrays[GX_VA_MAX_ATTR];
    // XF matrix memory as the hardware has it: matrix id n (GX_PNMTX0 = 0, GX_PNMTX1 = 3, GX_TEXMTX0 = 30 ...) at word
    // 4n, rows of 4; the FIFO's XF loads and GXLoad*MtxImm both write here, so a matrix id means the same either way.
    float xfm[0x100 + 12] = {};
    float xfPost[0x100 + 12] = {};          // XF 0x500-0x5FF: post-transform matrices, GX_PTTEXMTX0 (64) at word 0
    bool dualTex = false;
    float xfViewport[6] = {320, -228, 0xFFFFFF, 342 + 320, 342 + 228, 0xFFFFFF};
    float xfProj[6] = {1, 0, 1, 0, 1, 0};
    u32 bp[0x100] = {};
    u32 bpMask = 0xFFFFFF;
    float proj[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    bool ortho = true;
    u32 currentMtx = GX_PNMTX0;
    float vpX = 0, vpY = 0, vpW = 640, vpH = 456, vpNear = 0, vpFar = 1;
    u32 efbH = 456;
    TexObj maps[GX_MAX_TEXMAP] = {};
    TlutObj tluts[20] = {};
    TevStage tev[GX_MAX_TEVSTAGE];
    u32 numTev = 1;
    TexGen texGen[GX_MAX_TEXCOORD];
    GXColorS10 tevReg[4] = {{0,0,0,0},{255,255,255,255},{255,255,255,255},{255,255,255,255}};
    GXColor kColor[4] = {{255,255,255,255},{255,255,255,255},{255,255,255,255},{255,255,255,255}};
    GXColor matColor[2] = {{255,255,255,255},{255,255,255,255}};
    u32 matSrc[2] = {GX_SRC_VTX, GX_SRC_VTX}, matSrcA = GX_SRC_VTX;   // colour 0 and 1; alpha 0
    u32 chanCtrl[4] = {};                 // XF 0x0E-0x11 as written: colour 0, colour 1, alpha 0, alpha 1
    u32 ambColor[2] = {};
    u32 numChans = 1;
    u32 blendType = GX_BM_NONE, blendSrc = GX_BL_ONE, blendDst = GX_BL_ZERO;
    u32 alphaComp = GX_ALWAYS; u8 alphaRef = 0;
    u32 alphaComp1 = GX_ALWAYS, alphaOp = GX_AOP_AND; u8 alphaRef1 = 0;
    bool zTest = true, zWrite = true; u32 zFunc = GX_LEQUAL;
    bool colorUpdate = true, alphaUpdate = true;
    u32 cull = 0;                                   // GX_CULL_NONE/FRONT/BACK/ALL
    s32 scX = 0, scY = 0, scW = 640, scH = 528;     // scissor box in EFB pixels
    u32 swapTab[4][4] = {{0, 1, 2, 3}, {0, 0, 0, 3}, {1, 1, 1, 3}, {2, 2, 2, 3}};   // TEV swap tables: source channel (r g b a) of each output
    bool scBrDirty = false;
};
State s;

// The matrix arrays' copies (GXSetArray), and how many entries of each array the lists have used.
struct MtxSnap { std::vector<u8> copy; u32 bytes = 0; };
MtxSnap g_mtxSnap[3];
struct MtxUse { std::atomic<const void*> data{nullptr}; std::atomic<u32> count{0}; };
// an earlier build's log: 3600-4200 matrices a 300 frames still read live, the game's next-frame values: the 3D models' jitter.
// With 1024 slots the game's many matrix arrays pushed each other out, each time back to 24 entries; 8192 now, and 48.
constexpr u32 kMtxUseSlots = 8192, kMtxFirst = 48;
MtxUse g_mtxUse[kMtxUseSlots];
u32 g_mtxLive = 0;
inline MtxUse& MtxUseOf(const void* p) { const uintptr_t v = reinterpret_cast<uintptr_t>(p); return g_mtxUse[(v >> 4 ^ v >> 13 ^ v >> 22) & (kMtxUseSlots - 1)]; }
const u8* MtxSrc(u32 k, const Array& a, u32 idx, u32 words) {
    if (k < 3 && g_mtxSnap[k].bytes) {
        MtxUse& use = MtxUseOf(a.data);
        if (use.data.load(std::memory_order_relaxed) != a.data) { use.count.store(kMtxFirst, std::memory_order_relaxed); use.data.store(a.data, std::memory_order_relaxed); }
        if (idx >= use.count.load(std::memory_order_relaxed) && idx < 512) use.count.store(std::min((idx + 8) & ~7u, 512u), std::memory_order_relaxed);
        if (idx * a.stride + words * 4 <= g_mtxSnap[k].bytes) return g_mtxSnap[k].copy.data() + idx * a.stride;
        ++g_mtxLive;                       // past the copy: the game's own, this once
    }
    return a.data + idx * a.stride;
}

// Time spent where, for the log every 300 frames: the time base's low word (50 MHz on the console), differences only.
inline u32 Ticks() { u32 t; asm volatile("mftb %0" : "=r"(t)); return t; }
// memcmp(a, b, n) == 0, 32 bytes a step; n a multiple of 4, both at least 4-aligned.
template <typename T> inline bool SameWords(const void* a, const void* b, size_t n) {
    typedef T __attribute__((may_alias)) W;
    const W* x = static_cast<const W*>(a);
    const W* y = static_cast<const W*>(b);
    const size_t per = 32 / sizeof(T);
    for (; n >= 32; n -= 32, x += per, y += per) {
        T d = 0;
        for (size_t i = 0; i < per; i += 2) d |= (x[i] ^ y[i]) | (x[i + 1] ^ y[i + 1]);
        if (d) return false;
    }
    typedef u32 __attribute__((may_alias)) V;
    const V* p = reinterpret_cast<const V*>(x);
    const V* q = reinterpret_cast<const V*>(y);
    for (; n >= 4; n -= 4) if (*p++ != *q++) return false;
    return true;
}
inline bool Same(const void* a, const void* b, size_t n) {
    return ((reinterpret_cast<uintptr_t>(a) | reinterpret_cast<uintptr_t>(b)) & 7) == 0 ? SameWords<u64>(a, b, n) : SameWords<u32>(a, b, n);
}
// A byte as a float, and over 255.
struct ByteFloats { float f[256], n[256]; ByteFloats() { for (int i = 0; i < 256; ++i) { f[i] = (float)i; n[i] = (float)i * (1.f / 255.f); } } };
const ByteFloats g_byteF;
struct Perf { u64 builds = 0, buildT = 0, emits = 0, emitT = 0, gpuWait = 0, flushOut = 0, copyGx = 0, endFrame = 0, merged = 0, pathRaw = 0, pathFloat = 0, pathCpu = 0, cpuWhy[4] = {}, xform = 0, ringCopy = 0, idxWrite = 0, adds = 0, frame = 0, flush = 0, present = 0, copyWait = 0, copyCpu = 0, texture = 0, vtx = 0, state = 0, dl = 0, dec = 0, reg = 0, verts = 0, dropped = 0, copyPix = 0, copyBig = 0, copyDepth = 0; u32 copies = 0, uploads = 0, stalls = 0; };
Perf g_perf;
// The GX worker (fix_gxthread.py): the game thread's waits on it, the queue's peak, and whether it runs.
std::atomic<u64> g_gameWaitTicks{0};
extern "C" uint32_t g_lavaFast, g_lavaSlow;   // gx_fifo.cpp XnLavaCols6
u64 g_bsplit[3], g_tsplit[3], g_tsplitN[3]; u64 g_dscHits = 0, g_dscMiss = 0;   // BuildTev, Texture, SpecFor ticks
std::atomic<u32> g_gxQueuePeak{0};
void (*g_curRun)(void*) = nullptr;
void (*g_rawRun)(void*) = nullptr;                     // the raw draws' runner (xenon_gx.cpp's queue records)
bool g_rawOpen = false;                                // raw draws are waiting to be joined by the next record
u64 g_rawJoined = 0;
u64 g_workerBusy = 0, g_workerRecs = 0;                // the worker's: its time with records to run, and how many
void GxProfLog();
std::atomic<u64> g_gameFrameTicks{0};
u64 g_hleDlSeen = 0, g_hleFifoSeen = 0;
std::atomic<u32> g_gameFrames{0};
std::atomic<u64> g_gameWaitAll{0};    // the same waits, never reset (the hitch log's deltas)
std::atomic<u32> g_uploadsAll{0}, g_texMadeAll{0};
struct TexTimes { u64 make = 0, wait = 0, up = 0, dec[16] = {}, px[16] = {}; u32 n[16] = {}; } g_texT;   // an earlier build
extern "C" { volatile u32 g_gameFrameStartTb = 0; }   // the profiler's hitch view (xenon_runtime.cpp)
int g_gxMode = -1;                                     // -1 not decided, 0 off, 1 on
// GPU state the last draw left set; any resolve/target change or new frame makes it unknown (g_stateDirty).
bool g_stateDirty = true;
u32 g_lastStages = 0, g_lastBlendKey = ~0u, g_lastDepthKey = ~0u, g_lastCull = ~0u;
s32 g_lastSc[4] = {-1, -1, -1, -1};
u32 g_lastFrameTicks = 0;
void ProcessPendingCopies();   // texture copies, below
void ProcessDoneCopies();
void TurnCopyWritten();
bool SyncCopies();
void EmitBatch();
u32 g_why[10];
u32 g_copyEpoch = 0;   // bumps when texture copies are processed: cached draw state is stale after
// TLUTs loaded through BP 0x64/0x65, by their TMEM offset (in 512-byte units), and the one each map's BP texture uses:
// a TexObj's tlut is kBpTlut + map for those.
constexpr u32 kBpTlut = 100;
struct BpTlut { u32 tmem; const void* data; u32 entries; };
BpTlut g_bpTlutLoads[16] = {};
u32 g_bpTlutNext = 0;
// TMEM's palettes as the Wii keeps them: a load (BP 0x65) copies its entries in at its offset and leaves the rest, and a
// texture reads from its TLUT offset on. Keeping only the last load per offset lost the World 2 map backdrop's palette
// (a 32-entry load over a bigger one: 78% of its C8 texels came out transparent black). zoldtlut.txt: the old way.
alignas(32) u8 g_tmemTlut[(1u << 19) + 32768] = {};
TlutObj g_bpTlutFor[GX_MAX_TEXMAP] = {};
float* XfMtx(u32 id) { return &s.xfm[(id & 0x3F) * 4]; }
// The position-matrix palette (fix_palette.py): kPal entries of 3 rows, entry 0 the identity; g_palOf[row] is the entry
// + 1 holding the matrix that starts at XF row `row`, 0 for none yet; g_palUp the entries the GPU has.
constexpr u32 kPal = 64, kPalBase = 48;
float g_pal[kPal][12] = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}};
u8 g_palOf[64] = {};
u32 g_palN = 1, g_palUp = 0;
// While a run is recorded for the display-list cache: its matrix loads, and where a palette entry takes its matrix.
struct DlEvent { u8 op, entry; u16 pn; u32 word; };      // op 0: the entry takes XF row pn; else an indexed XF load
bool g_recOn = false;
std::vector<DlEvent> g_recEvents;
void PalRetire(u32 row0, u32 rows) {
    const u32 a = row0 >= 2 ? row0 - 2 : 0, b = std::min<u32>(64, row0 + rows);
    for (u32 r = a; r < b; ++r) g_palOf[r] = 0;
}
inline void PalTake(float* d, u32 pn) {
    if (pn >= GX_IDENTITY) { for (u32 j = 0; j < 12; ++j) d[j] = j % 5 == 0 ? 1.f : 0.f; return; }
    std::memcpy(d, &s.xfm[pn * 4], sizeof g_pal[0]);
}
inline u32 PalFor(u32 pn) {
    pn &= 63;
    if (g_palOf[pn]) return g_palOf[pn] - 1u;
    if (g_palN >= kPal) return 0;                     // can't happen: draws check room first (PalRoom)
    PalTake(g_pal[g_palN], pn);
    g_palOf[pn] = (u8)(g_palN + 1);
    if (g_recOn) g_recEvents.push_back(DlEvent{0, (u8)(g_palN - 1), (u16)pn, 0});
    return g_palN++;
}
// The float bits of 0..63 (palette entries as gx.vert reads them), made once.
struct PalBitsTable { u32 v[64]; PalBitsTable() { for (u32 i = 0; i < 64; ++i) { const float f = (float)i; std::memcpy(&v[i], &f, 4); } } };
const PalBitsTable kPalBits;
inline u32 PalBits(u32 pn) { return kPalBits.v[PalFor(pn) & 63]; }
void Flush();
void EmitBatch();
// Room for the matrices a draw may add; else everything drawn so far goes out and the palette starts again.
void PalRoom(u32 need = 16) {
    if (g_palN + need <= kPal) return;
    Flush();
    EmitBatch();
    g_palN = 1;
    g_palUp = 1;                                       // entry 0 stays on the GPU
    std::memset(g_palOf, 0, sizeof g_palOf);
}
// The GX calls the HLE makes directly also go into the BP registers they stand for: the game's display lists write
// some of these registers through a mask (NW4R leaves PE_CMODE0's update bits alone), so the bits they keep must be
// the ones those calls set.
void SyncPeBp() {
    s.bp[0x40] = (s.zTest ? 1u : 0u) | (s.zFunc & 7) << 1 | (s.zWrite ? 1u : 0u) << 4;
    u32& c = s.bp[0x41];
    c = (c & 0xF004u) | (s.blendType == GX_BM_BLEND || s.blendType == GX_BM_SUBTRACT ? 1u : 0u) |
        (s.blendType == GX_BM_LOGIC ? 2u : 0u) | (s.colorUpdate ? 8u : 0u) | (s.alphaUpdate ? 0x10u : 0u) |
        (s.blendDst & 7) << 5 | (s.blendSrc & 7) << 8 | (s.blendType == GX_BM_SUBTRACT ? 0x800u : 0u);
}

// ---- the frame ---------------------------------------------------------------------------------------------------
// The target is taller than the picture: the EFB's rows below the displayed ones (GX draws textures there, then
// copies them with GXCopyTex) land under row 720, at the same scale. Only the top 720 rows are shown.
constexpr bool kFrontClockwise = true;    // GX's front faces are counter-clockwise
constexpr u32 kTargetW = 1280, kTargetH = 720, kTargetRows = 864;   // 720 + twice the 72 rows below the picture
// The EFB's 640 columns in the target: NSMBW draws 16:9 into them (the Wii's VI stretches the picture), so all 1280.
// the options menu's 4:3 on a 16:9 console: the game draws 4:3 (SCGetAspectRatio), so 1.5 and 160 (960 in the
// middle, MenuPass blacks the sides). A 4:3 console shows the 1280 at 4:3 itself: 2 and 0 then. Set once at the start.
extern "C" int XnPillarbox();   // xenon_menu.cpp
float kEfbScaleX = 2.f, kEfbOffsetX = 0.f;
constexpr u32 kRingBytes = 48u << 20;      // vertices, three frames' worth (the intro's 90k vertices a frame are 17 MB as triangle lists)
constexpr u32 kVertexFloats = 20;           // gx.vert: position, colour, normal (w: the palette entry), TEX0-1, TEX2-3
bool g_ready = false, g_failed = false, g_inFrame = false, g_haveDisplay = false;
XsdkShader g_vs, g_vst, g_ps[32];
XsdkShader* g_specPs = nullptr;
bool g_specOk[kSpecCount ? kSpecCount : 1] = {};
u32 g_specHits = 0, g_specMiss = 0;
u32 g_litStats[5] = {};
// gx1.frag to gx4.frag: the TEV's first 1 to 4 stages (gen_frag.py); a draw takes the shortest that covers its stages.
const XsdkBuiltShader* const kFrag[32] = {&gx1_frag, &gx2_frag, &gx3_frag, &gx4_frag, &gx5_frag, &gx6_frag, &gx7_frag, &gx8_frag, &gx1c_frag, &gx2c_frag, &gx3c_frag, &gx4c_frag, &gx5c_frag, &gx6c_frag, &gx7c_frag, &gx8c_frag, &gx1l_frag, &gx2l_frag, &gx3l_frag, &gx4l_frag, &gx5l_frag, &gx6l_frag, &gx7l_frag, &gx8l_frag, &gx1lc_frag, &gx2lc_frag, &gx3lc_frag, &gx4lc_frag, &gx5lc_frag, &gx6lc_frag, &gx7lc_frag, &gx8lc_frag};   // stages-1, +8 TEV compare, +16 no GPU copy   // +4 TEV compare, +8 no GPU copy
// g_copyTex: the resolves of GXCopyTex copies kept on the GPU; g_cpuCopyTex: those read back, in turn (a copy that
// would land on a pending one's texels waits for it), all the target's size.
constexpr u32 kCpuCopyTextures = 2;
constexpr u32 kGpuCopyTextures = 4, kMoreCopyTextures = 2;   // then the kept copy's, then these, made when needed
constexpr u32 kAllCopyTextures = kGpuCopyTextures + 1 + kMoreCopyTextures;
// Staging for small read-back copies (x1 <= kSmallCopyW in the target): their own, so copies of one small rectangle
// several times a frame don't take turns waiting on the GPU in the two full-size ones. Staging ids kCpuCopyTextures on.
constexpr u32 kSmallCopyTextures = 16, kSmallCopyW = 64;
// A resolve reads eDRAM at its texture's pitch, so these need the target's: 64-wide textures read (and cleared) the
// wrong eDRAM, and the tile animations came out empty. So they are views into g_smallCopyAll, 64 texels apart: in a
// tiled 32-bit texture each 32 texels across are 4 KB on, whatever the row.
static_assert(kSmallCopyTextures * kSmallCopyW <= 1280 && kSmallCopyW % 32 == 0, "small staging views");
XsdkTexture g_smallCopyAll;
XsdkTexture g_offscreen, g_white, g_copyTex, g_cpuCopyTex[kCpuCopyTextures], g_copyPool[kAllCopyTextures], g_smallCopyTex[kSmallCopyTextures];
u32 g_smallCopyNext = 0;
XsdkTexture g_trashTex;   // clear-only resolves of skipped copies
bool g_haveTrash = false;
XsdkTexture g_shot;
bool g_shotReady = false;
u32 g_shotCount = 0, g_shotLast = 0;
bool g_haveSmallCopy = false;
inline const XsdkTexture& StagingTex(u32 id) { return id < kCpuCopyTextures ? g_cpuCopyTex[id] : g_smallCopyTex[id - kCpuCopyTextures]; }
u32 g_cpuCopyNext = 0;
volatile uint32_t* g_ring = nullptr;
u32 g_ringPos = 0, g_frameStart = 0;
u32 g_fences[3] = {};
// GPU time per frame (XenonGpuPoll, from the profiler thread): each frame's start, end fence and when it landed.
struct GpuFrame { u32 fence, start, submit; };
std::atomic<u64> g_gpuLagTicks{0};
u32 g_inDl = 0;
GpuFrame g_gpuFrames[64];
std::atomic<u32> g_gpuHead{0}, g_gpuTail{0};
std::atomic<u64> g_gpuBusyTicks{0};
std::atomic<u32> g_gpuFramesDone{0};
u32 g_frameStartTicks = 0;
u32 g_frame = 0, g_draws = 0;
u64 g_texBytes = 0;              // the texture cache's RGBA8 copies (Texture)
u32 g_texEvicted = 0;
u64 TexBudget();
size_t TexCount();
uint32_t g_presentAddress = 0;
u32 g_coordMask = 1;                      // which texture coordinates the draw's stages read (Transform)
bool g_diagFrame = false;                  // a dumped frame: its first draws go to the log too
XsdkSamplerState g_samplers[3][3][2];      // [wrapS][wrapT][nearest]

// components {} (XSDK_COMPONENT_OWN): each of x to w reads its own; {0, 1, 2, 3} would read x, x, y, z.
const XsdkVertexElement kLayout[] = {
    {XSDK_USAGE_POSITION, 0, XSDK_VERTEX_FLOAT4, 0, 0, {}, false},
    {XSDK_USAGE_COLOR, 0, XSDK_VERTEX_FLOAT4, 0, 16, {}, false},
    {XSDK_USAGE_TEXCOORD, 0, XSDK_VERTEX_FLOAT4, 0, 32, {}, false},    // normal
    {XSDK_USAGE_TEXCOORD, 1, XSDK_VERTEX_FLOAT4, 0, 48, {}, false},    // TEX0, TEX1
    {XSDK_USAGE_TEXCOORD, 2, XSDK_VERTEX_FLOAT4, 0, 64, {}, false},    // TEX2, TEX3
};

// a console set to 50 Hz (PAL TVs): the game runs at 60 frames a second, and waiting for each to be shown slowed
// it (and its sound) down to 50. One frame in six is drawn into this instead of being shown. zhz50.txt: as if at 50 Hz.
XsdkTexture g_dropTex;
bool g_hz50 = false, g_drop = false;
// the staff credits (each letter an actor with its model) take the game's thread 18 to 27 ms a frame, more than half
// of it drawing: the names, a step a frame, fell 40 s behind the music, and THE END came up over them. There a frame that
// starts late isn't painted (XnPainter) nor shown, so the game keeps its 60 steps a second. zskip0.txt: off.
bool g_skip = false, g_skipReq = false;   // the worker's
bool SkipLate() {                         // on the game thread, once a frame: is the next one skipped?
    static u64 t0 = 0, last = 0; static u32 n = 0, skipped = 0, run = 0;
    static const bool off = [] { FILE* f = std::fopen("game:/zskip0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off || !XnInCredits()) { t0 = 0; return false; }
    static const bool have = g_hz50 || NT_SUCCESS(xsdk_texture_create(&g_dropTex, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetH, 1, true));
    if (!have) return false;
    const u64 now = (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!t0 || now - last > 250000000ull) { t0 = now; n = 0; run = 0; }
    last = now;
    s64 late = (s64)(now - t0) - (s64)((u64)n++ * 50000000ull / 3);
    // Slept until the retrace: on time, whatever was lost before (the VI clock gives up what it can't catch up).
    static u64 slept = 0;
    static const u64 kSleep = KeQueryPerformanceFrequency() / 2000;
    if (late < 0 || g_viSleepTicks - slept > kSleep) { t0 = now; n = 1; late = 0; }
    slept = g_viSleepTicks;
    if (late > 200000000) { t0 += (u64)(late - 200000000); late = 200000000; }
    const bool skip = late > 12000000 && run < 3;
    run = skip ? run + 1 : 0;
    skipped += skip;
    if (n % 600 == 0) { xsdk_log_write("nsmbw360: gx: credits: %u of 600 frames not drawn, %.1f ms late", skipped, late / 1e6); skipped = 0; }
    return skip;
}
void LookAtRefresh() {
    VIDEO_MODE m{};
    VdQueryVideoMode(&m);
    FILE* const f = std::fopen("game:/zhz50.txt", "rb");
    if (f) std::fclose(f);
    if (f || (m.refresh_rate > 40.0f && m.refresh_rate < 55.0f))
        g_hz50 = NT_SUCCESS(xsdk_texture_create(&g_dropTex, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetH, 1, true));
    xsdk_log_write("nsmbw360: gx: the screen is at %.2f Hz%s", (double)m.refresh_rate, g_hz50 ? ": one frame in six isn't shown" : "");
}
bool Init() {
    if (g_ready || g_failed) return g_ready;
    g_failed = true;
    NTSTATUS st = xsdk_gpu_open();
    if (!NT_SUCCESS(st)) { xsdk_log_write("nsmbw360: gx: no GPU (0x%08X)", (unsigned)st); return false; }
    // xsdk_gpu_wait spins this long before sleeping 1 ms a look (the default spins 0): the light-texture copies wait on
    // the GPU several times a frame, and each wait was rounded up to whole sleeps (22 ms a frame waiting).
    xsdk_gpu_set_wait_spin(20000);
    uint32_t w = 0, h = 0;
    st = xsdk_present_open(XSDK_DISPLAY_720P, 3, 1, &w, &h);
    g_haveDisplay = NT_SUCCESS(st);
    if (g_haveDisplay) LookAtRefresh();
    if (!g_haveDisplay) {
        // No display: into a texture.
        if (!NT_SUCCESS(xsdk_texture_create(&g_offscreen, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetH, 1, true))) return false;
        xsdk_texture_base_at_corner(&g_offscreen);
    }
    {
// Only with zshot.txt: each one waits for the GPU and writes 3.7 MB, a visible hitch.
        static const bool noShot = [] { FILE* f = std::fopen("game:\\zshot.txt", "rb"); if (f) std::fclose(f); return f == nullptr; }();
        // zshottest.txt (diagnosis): screenshots without a display too, into cache:.
        static const bool shotTest = [] { FILE* f = std::fopen("game:\\zshottest.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if ((g_haveDisplay || shotTest) && !noShot && NT_SUCCESS(xsdk_texture_create(&g_shot, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetH, 1, true))) {
            xsdk_texture_base_at_corner(&g_shot);
            g_shotReady = true;
        }
    }
    st = xsdk_shader_load(&g_vs, gx_vert.container, gx_vert.container_bytes);
    if (NT_SUCCESS(st)) st = xsdk_shader_load(&g_vst, gxt_vert.container, gxt_vert.container_bytes);
    for (u32 i = 0; i < 32 && NT_SUCCESS(st); ++i) st = xsdk_shader_load(&g_ps[i], kFrag[i]->container, kFrag[i]->container_bytes);
    if (NT_SUCCESS(st) && kSpecCount) {
        g_specPs = new XsdkShader[kSpecCount];
        u32 ok = 0;
        for (u32 i = 0; i < kSpecCount; ++i) {
            g_specOk[i] = NT_SUCCESS(xsdk_shader_load(&g_specPs[i], kSpec[i].shader->container, kSpec[i].shader->container_bytes));
            ok += g_specOk[i] ? 1u : 0u;
        }
        xsdk_log_write("nsmbw360: gx: %u of %u specialised TEV shaders loaded", ok, kSpecCount);
    }
    const uint32_t stride[1] = {kVertexFloats * 4};
    if (NT_SUCCESS(st)) st = xsdk_shader_set_vertex_layout(&g_vs, kLayout, 5, stride);
    if (NT_SUCCESS(st)) st = xsdk_shader_set_vertex_layout(&g_vst, kLayout, 5, stride);
    if (!NT_SUCCESS(st)) { xsdk_log_write("nsmbw360: gx: shaders failed (0x%08X)", (unsigned)st); return false; }
    g_ring = xsdk_gpu_alloc(kRingBytes);
    if (!g_ring) return false;
    if (!NT_SUCCESS(xsdk_texture_create(&g_white, XSDK_FORMAT_A8R8G8B8, 4, 4, 1, false))) return false;
    for (u32 k = 0; k < kGpuCopyTextures; ++k)   // the last, for kept copies, on first use
        if (XsdkTexture& t = g_copyPool[k]; !NT_SUCCESS(xsdk_texture_create(&t, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetRows, 1, true))) return false;
    for (XsdkTexture& t : g_cpuCopyTex)
        if (!NT_SUCCESS(xsdk_texture_create(&t, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetRows, 1, true))) return false;
    {
        static const bool off = [] { FILE* f = std::fopen("game:\\zsmallcopy0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        g_haveSmallCopy = !off;
        if (g_haveSmallCopy) {
            g_haveSmallCopy = NT_SUCCESS(xsdk_texture_init(&g_smallCopyAll, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetRows, 1, true));
            void* const mem = g_haveSmallCopy ? MmAllocatePhysicalMemoryEx(0, (g_smallCopyAll.size_bytes + 0xFFFF) & ~0xFFFFu, PAGE_READWRITE | 0x20000000u, 0, 0xFFFFFFFFu, 0x10000) : nullptr;
            if (mem) xsdk_texture_attach(&g_smallCopyAll, static_cast<volatile uint32_t*>(mem));
            else g_haveSmallCopy = false;
        }
        for (u32 k = 0; k < kSmallCopyTextures && g_haveSmallCopy; ++k) {
            const u32 bytes = k * (kSmallCopyW / 32) * 4096;
            g_smallCopyTex[k] = g_smallCopyAll;
            g_smallCopyTex[k].address += bytes;
            g_smallCopyTex[k].texels += bytes / 4;
        }
        xsdk_log_write("nsmbw360: gx: small-copy staging %s", g_haveSmallCopy ? "on" : "off");
        g_haveTrash = NT_SUCCESS(xsdk_texture_create(&g_trashTex, XSDK_FORMAT_A8R8G8B8, kSmallCopyW, kTargetRows, 1, true));
    }
    uint32_t white[16];
    std::fill(white, white + 16, 0xFFFFFFFFu);
    xsdk_texture_upload(&g_white, 0, white, 16);
    const uint32_t addr[3] = {XSDK_ADDRESS_CLAMP, XSDK_ADDRESS_WRAP, XSDK_ADDRESS_MIRROR};   // GX_CLAMP, REPEAT, MIRROR
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            for (int nf = 0; nf < 2; ++nf) {
                XsdkSampler sm = {};
                sm.mag_filter = sm.min_filter = nf ? XSDK_FILTER_POINT : XSDK_FILTER_LINEAR;
                sm.mip_filter = XSDK_FILTER_POINT;
                sm.address_u = addr[i];
                sm.address_v = addr[j];
                xsdk_texture_sampler_state(&g_samplers[i][j][nf], &sm);
            }
        }
    for (u32 id : {u32(GX_PNMTX0), u32(GX_IDENTITY)}) {
        float* m = &s.xfm[id * 4];
        std::fill(m, m + 12, 0.f);
        m[0] = m[5] = m[10] = 1.f;
    }
    SyncPeBp();
    if (XnPillarbox()) { kEfbScaleX = 1.5f; kEfbOffsetX = 160.f; xsdk_log_write("nsmbw360: gx: 4:3 picture in the middle of the 16:9 screen"); }
    void AaInit();
    AaInit();
    xsdk_log_write("nsmbw360: gx: renderer ready, %s", g_haveDisplay ? "on the display" : "into a texture (no display)");
    g_ready = true;
    g_failed = false;
    return true;
}

// The drawing target, colour from eDRAM tile 0 and depth after all of it, so the picture-only target EndFrame resolves
// through keeps both where they are.
extern bool g_halfOpen; extern u32 g_halfStolen;
void SetTallTarget() { if (g_halfOpen) ++g_halfStolen; g_stateDirty = true; xsdk_gpu_set_target_at(kTargetW, kTargetRows, 0, xsdk_gpu_target_tiles(kTargetW, kTargetRows)); }
// big translucent quads (the 2-4 desert's ~200 sand clouds a frame, 14 ms of the GPU's 21) drawn into a target of
// half the size, in the eDRAM past the picture's depth, then laid over the picture in one pass. Colour premultiplied,
// coverage in alpha, so "over" in the half target and once more onto the picture is the same as each over the picture.
// zhalfsand0.txt: off.
constexpr u32 kHalfW = kTargetW / 2, kHalfRows = kTargetRows / 2;
XsdkTexture g_halfTex, g_wideTex;
bool HalfWide() { static const int w = [] { FILE* f = std::fopen("game:/zhalfwide.txt", "rb"); if (f) std::fclose(f); return f ? 1 : 0; }(); return w; }
XsdkShader g_blitPs, g_blitVs, g_blur4Ps;
volatile u32* g_halfQuad = nullptr;
bool g_halfOpen = false, g_halfReady = false, g_halfClean = false;
u32 g_halfStolen = 0;
bool g_sandMark = false;
u32 g_halfDraws = 0, g_halfLayers = 0;
// the layer's own rectangle (half-size pixels): only that is resolved, cleared and laid over the picture. The 7-24
// opens 35 layers a frame with five small puffs in each, and each went over the whole screen.
struct HalfBox { float x0, y0, x1, y1; };                 // clip space, x0 > x1: nothing yet
constexpr HalfBox kNoBox = {2.f, 2.f, -2.f, -2.f}, kAllBox = {-1.f, -1.f, 1.f, 1.f};
HalfBox g_halfBox = kNoBox;
u64 g_halfArea = 0; u32 g_halfSkipped = 0;
u32 HalfTile() {
    static const int at = [] { FILE* f = std::fopen("game:/zhalfat.txt", "rb"); int v = -1; if (f) { char b[16] = {}; std::fread(b, 1, 15, f); std::fclose(f); v = std::atoi(b); } return v; }();
    return at >= 0 ? (u32)at : 2 * xsdk_gpu_target_tiles(kTargetW, kTargetRows);
}
bool HalfInit() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (FILE* f = std::fopen("game:/zhalfsand0.txt", "rb")) { std::fclose(f); xsdk_log_write("nsmbw360: gx: half-size layer off"); return false; }
    if (HalfTile() + xsdk_gpu_target_tiles(kHalfW, kHalfRows) / 2 > 2048) { xsdk_log_write("nsmbw360: gx: half-size layer: no eDRAM"); return false; }
    if (!NT_SUCCESS(xsdk_texture_create(&g_halfTex, XSDK_FORMAT_A8R8G8B8, kHalfW, kHalfRows, 1, true)) ||
        !NT_SUCCESS(xsdk_shader_load(&g_blitPs, blit_frag.container, blit_frag.container_bytes)) ||
        !NT_SUCCESS(xsdk_shader_load(&g_blitVs, fxaa_vert.container, fxaa_vert.container_bytes))) { xsdk_log_write("nsmbw360: gx: half-size layer failed"); return false; }
    static const XsdkVertexElement kQuad[] = {{XSDK_USAGE_POSITION, 0, XSDK_VERTEX_FLOAT4, 0, 0, {}, false}};
    const uint32_t stride[1] = {16};
    if (!NT_SUCCESS(xsdk_shader_set_vertex_layout(&g_blitVs, kQuad, 1, stride))) { xsdk_log_write("nsmbw360: gx: half-size layer: no layout"); return false; }
    g_halfQuad = xsdk_gpu_alloc(4096);
    const float u = .5f / kTargetW, v = .5f / kTargetRows;
    const float q[6][4] = {{-1, 1, u, v}, {1, 1, 1 + u, v}, {-1, -1, u, 1 + v}, {-1, -1, u, 1 + v}, {1, 1, 1 + u, v}, {1, -1, 1 + u, 1 + v}};
    for (u32 i = 0; i < 24; ++i) reinterpret_cast<volatile float*>(g_halfQuad)[i] = (&q[0][0])[i];
    const float qw[6][4] = {{-1, 1, u, v}, {1, 1, .5f + u, v}, {-1, -1, u, 1 + v}, {-1, -1, u, 1 + v}, {1, 1, .5f + u, v}, {1, -1, .5f + u, 1 + v}};
    for (u32 i = 0; i < 24; ++i) reinterpret_cast<volatile float*>(g_halfQuad)[24 + i] = (&qw[0][0])[i];
    if (HalfWide() && !NT_SUCCESS(xsdk_texture_create(&g_wideTex, XSDK_FORMAT_A8R8G8B8, kTargetW, kHalfRows, 1, true))) return false;
    xsdk_gpu_invalidate(xsdk_gpu_address(g_halfQuad), 192);
    xsdk_log_write("nsmbw360: gx: half-size layer on, eDRAM tile %u", HalfTile());
    state = 1;
    return true;
}
bool HalfFlag(const char* n) { FILE* f = std::fopen(n, "rb"); if (f) std::fclose(f); return f != nullptr; }
void HalfTarget() {
    // Colour at its own tiles; depth must point at the main depth (tile 864), or GX draws never land.
    g_stateDirty = true;
    xsdk_gpu_set_target_at(kHalfW, kHalfRows, HalfTile(), xsdk_gpu_target_tiles(kTargetW, kTargetRows));
}
void HalfProbe() {                        // diagnosis: the last shot, drawn opaque into the layer
        xsdk_gpu_set_shaders(&g_blitVs, &g_blitPs);
        xsdk_built_shader_set_literals(&fxaa_vert);
        xsdk_built_shader_set_literals(&blit_frag);
        xsdk_gpu_set_texture(BLIT_FRAG_SAMPLER_0_0, &g_halfTex, &g_samplers[0][0][0]);
        XsdkBlend bl = {};   // writes nothing but zeros: black where it draws, the clear's red where it doesn't
        bl.color_source = bl.alpha_source = XSDK_BLEND_ZERO; bl.color_dest = bl.alpha_dest = XSDK_BLEND_ZERO;
        bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD; bl.write_mask = 0xF;
        XsdkBlendState bs; xsdk_gpu_blend_state(&bs, &bl); xsdk_gpu_set_blend(&bs);
        const XsdkDepthStencil ds = {}; XsdkDepthStencilState dss; xsdk_gpu_depth_stencil_state(&dss, &ds); xsdk_gpu_set_depth_stencil(&dss);
        XsdkRaster rs = {}; rs.cull = XSDK_CULL_NONE; rs.front_clockwise = kFrontClockwise; rs.fill = XSDK_FILL_SOLID;
        XsdkRasterState rst; xsdk_gpu_raster_state(&rst, &rs); xsdk_gpu_set_raster(&rst);
        xsdk_gpu_set_scissor(0, 0, kHalfW, kHalfRows);
        xsdk_gpu_set_vertices(0, xsdk_gpu_address(g_halfQuad), 96);
        xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, 6);
        g_stateDirty = true; g_lastStages = ~0u;
    }
void HalfOpen() {
    if (g_halfOpen || !HalfInit()) return;
    HalfTarget();
    if (!g_halfClean) {                                   // the first time: whatever the eDRAM held there, cleared
        xsdk_gpu_set_resolve_clears(true, false);
        xsdk_gpu_resolve_texture_rect(&g_halfTex, 0, 0, kHalfW, kHalfRows, 0);
        xsdk_gpu_set_resolve_clears(true, true);
        HalfTarget();
        g_halfClean = true;
    }
    static const bool probe = HalfFlag("game:/zhalfprobe.txt");
    if (probe) HalfProbe();
    g_halfOpen = true;
    ++g_halfLayers;
}
void HalfClose() {
    if (!g_halfOpen) return;
    g_halfOpen = false;
    static const bool probe2 = HalfFlag("game:/zhalfprobe2.txt");
    if (probe2) HalfProbe();
    static const bool red = [] { FILE* f = std::fopen("game:/zhalfred.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    // A margin of 8 pixels round what was drawn (the filter reads one past it), on the resolve's grid of 8.
    u32 hx = 0, hy = 0, hw = kHalfW, hh = kHalfRows;
    if (!HalfWide() && !red) {
        const HalfBox& q = g_halfBox;
        const auto at = [](float v, u32 size) { return (int)((std::min(std::max(v, -1.f), 1.f) * .5f + .5f) * (float)size); };
        const int x0 = std::max(at(q.x0, kHalfW) - 8, 0) & ~7, x1 = std::min((at(q.x1, kHalfW) + 16) & ~7, (int)kHalfW);
        const int y0 = std::max(at(-q.y1, kHalfRows) - 8, 0) & ~7, y1 = std::min((at(-q.y0, kHalfRows) + 16) & ~7, (int)kHalfRows);
        if (x1 > x0 && y1 > y0) { hx = x0; hy = y0; hw = x1 - x0; hh = y1 - y0; }
    }
    g_halfBox = kNoBox;
    g_halfArea += (u64)hw * hh;
    xsdk_gpu_set_resolve_clears(true, false);              // and cleared to nothing for the next layer
    if (HalfWide()) xsdk_gpu_resolve_texture_rect(&g_wideTex, 0, 0, kTargetW, kHalfRows, red ? 0x80800000u : 0u);
    else xsdk_gpu_resolve_texture_rect(&g_halfTex, hx, hy, hw, hh, red ? 0x80800000u : 0u);
    xsdk_gpu_set_resolve_clears(true, true);
    SetTallTarget();
    xsdk_gpu_set_shaders(&g_blitVs, &g_blitPs);
    xsdk_built_shader_set_literals(&fxaa_vert);
    xsdk_built_shader_set_literals(&blit_frag);
    xsdk_gpu_set_texture(BLIT_FRAG_SAMPLER_0_0, HalfWide() ? &g_wideTex : &g_halfTex, &g_samplers[0][0][0]);
    XsdkBlend bl = {};
    bl.color_source = XSDK_BLEND_ONE; bl.color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    bl.alpha_source = XSDK_BLEND_ZERO; bl.alpha_dest = XSDK_BLEND_ONE;
    bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD;
    bl.write_mask = 0x7;
    static const bool test = [] { FILE* f = std::fopen("game:/zhalftest.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (test) { bl.color_dest = XSDK_BLEND_ZERO; }   // diagnosis: the layer alone, black where it is empty
    XsdkBlendState bs;
    xsdk_gpu_blend_state(&bs, &bl);
    xsdk_gpu_set_blend(&bs);
    const XsdkDepthStencil ds = {};
    XsdkDepthStencilState dss;
    xsdk_gpu_depth_stencil_state(&dss, &ds);
    xsdk_gpu_set_depth_stencil(&dss);
    XsdkRaster rs = {};
    rs.cull = XSDK_CULL_NONE; rs.front_clockwise = kFrontClockwise; rs.fill = XSDK_FILL_SOLID;
    XsdkRasterState rst;
    xsdk_gpu_raster_state(&rst, &rs);
    xsdk_gpu_set_raster(&rst);
    xsdk_gpu_set_scissor(hx * 2, hy * 2, hw * 2, hh * 2);
    xsdk_gpu_set_vertices(0, xsdk_gpu_address(g_halfQuad) + (HalfWide() ? 96 : 0), 96);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, 6);
    g_stateDirty = true;
    g_lastStages = ~0u;
}

// The smoothing pass (fxaa.frag). g_aaScene: something of a scene was drawn this frame; g_aaDone: it was smoothed.
XsdkTexture g_aaTex;
XsdkShader g_aaVs, g_aaPs;
volatile u32* g_aaQuad = nullptr;
bool g_aaOn = false, g_aaScene = false, g_aaDone = false;
float g_aaK[4] = {1.f / kTargetW, 1.f / kTargetH, 0.08f, 0.20f};
void AaInit() {
    // off unless game:/zfxaa1.txt: the GPU's clock had it at 3.5 ms a frame on the world map, where the
    // whole frame took 18.5 (zfxaa.txt, its two thresholds, also turns it on).
    {
        FILE* on = std::fopen("game:/zfxaa1.txt", "rb");
        FILE* k = on ? nullptr : std::fopen("game:/zfxaa.txt", "rb");
        if (on) std::fclose(on);
        if (k) std::fclose(k);
        if (!on && !k) { xsdk_log_write("nsmbw360: gx: smoothing off (zfxaa1.txt turns it on)"); return; }
    }
    if (FILE* f = std::fopen("game:/zfxaa.txt", "rb")) {
        float a, b;
        if (std::fscanf(f, "%f %f", &a, &b) == 2) { g_aaK[2] = a; g_aaK[3] = b; }
        std::fclose(f);
    }
    static const XsdkVertexElement kQuad[] = {{XSDK_USAGE_POSITION, 0, XSDK_VERTEX_FLOAT4, 0, 0, {}, false}};
    const uint32_t stride[1] = {16};
    const bool ok = NT_SUCCESS(xsdk_texture_create(&g_aaTex, XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetH, 1, true)) &&
                    NT_SUCCESS(xsdk_shader_load(&g_aaVs, fxaa_vert.container, fxaa_vert.container_bytes)) &&
                    NT_SUCCESS(xsdk_shader_load(&g_aaPs, fxaa_frag.container, fxaa_frag.container_bytes)) &&
                    NT_SUCCESS(xsdk_shader_set_vertex_layout(&g_aaVs, kQuad, 1, stride));
    g_aaQuad = ok ? xsdk_gpu_alloc(4096) : nullptr;
    if (g_aaQuad) {
        const float bottom = 1.f - 2.f * kTargetH / kTargetRows;
        const float u = .5f / kTargetW, v = .5f / kTargetH;   // a pixel is at its corner: half one more to its middle
        const float q[6][4] = {{-1, 1, u, v}, {1, 1, 1 + u, v}, {-1, bottom, u, 1 + v}, {-1, bottom, u, 1 + v}, {1, 1, 1 + u, v}, {1, bottom, 1 + u, 1 + v}};
        for (u32 i = 0; i < 24; ++i) reinterpret_cast<volatile float*>(g_aaQuad)[i] = (&q[0][0])[i];
        xsdk_gpu_invalidate(xsdk_gpu_address(g_aaQuad), 96);
        g_aaOn = true;
    }
    xsdk_log_write("nsmbw360: gx: smoothing %s", g_aaOn ? "on" : "failed");
}
// the GPU's own clock around a frame's parts, one frame in ten (zgclk0.txt: off). Each mark waits for the
// GPU to go idle first, so the parts are what the GPU spent on them (the marks cost a little themselves).
// Kinds: 0 frame start, 1/2 an EFB copy, 3/4 the smoothing pass, 5/6 the picture's resolve.
constexpr u32 kGclkSlots = 96;
volatile u32* g_gclk = nullptr;
#ifdef XN_GPUDRAW
void BcRead(u32 slot);
#endif
u32 g_gclkN[3] = {};
u8 g_gclkKind[3][kGclkSlots];
bool g_gclkCur = false;
struct GclkSum { u64 frame = 0, copies = 0, aa = 0, last = 0, ncopies = 0; u32 n = 0; } g_gclkSum;
inline void GClock(u8 kind) {
    if (!g_gclkCur || !g_gclk) return;
    const u32 slot = g_frame % 3;
    if (g_gclkN[slot] >= kGclkSlots) return;
    const u32 i = g_gclkN[slot]++;
    g_gclkKind[slot][i] = kind;
    xsdk_gpu_write_clock(xsdk_gpu_address(g_gclk) + (slot * kGclkSlots + i) * 16, true);
}
// The marks of the frame that last used this slot: its GPU work is done (its fence was waited for).
void GClockRead(u32 slot) {
    const u32 n = g_gclkN[slot];
    g_gclkN[slot] = 0;
    if (n < 2 || !g_gclk) return;
    u64 t[kGclkSlots];
    for (u32 i = 0; i < n; ++i) t[i] = xsdk_gpu_clock_value(g_gclk + (slot * kGclkSlots + i) * 4);
    u64 start = 0, end = 0, copies = 0, aa = 0, last = 0, nc = 0, open1 = 0, open3 = 0, open5 = 0;
    for (u32 i = 0; i < n; ++i) {
        switch (g_gclkKind[slot][i]) {
        case 0: start = t[i]; break;
        case 1: open1 = t[i]; break;
        case 2: if (open1) { copies += t[i] - open1; ++nc; open1 = 0; } break;
        case 3: open3 = t[i]; break;
        case 4: if (open3) { aa += t[i] - open3; open3 = 0; } break;
        case 5: open5 = t[i]; break;
        case 6: if (open5) { last += t[i] - open5; end = t[i]; open5 = 0; } break;
        }
    }
    if (!start || end <= start) return;
    g_gclkSum.frame += end - start; g_gclkSum.copies += copies; g_gclkSum.aa += aa; g_gclkSum.last += last; g_gclkSum.ncopies += nc;
    ++g_gclkSum.n;
}
// "Port by Matherzin / Lil Matt" over the title screen (xn_credit.h, tools/make_credit.py). The title is the
// STAGE the game makes right after RESTART_CRSIN (boot and "back to the title"); any other scene takes it away.
// zcredit0.txt: off.
#include "xn_credit.h"
std::atomic<int> g_creditOn{0};
extern "C" volatile unsigned int g_xnScene = 0;   // the scene being made, for dvd.cpp
extern "C" void XnSceneChanged(unsigned int profile) {
    g_xnScene = profile;
    static bool fromRestart = false;
    if (profile == 0x6) { fromRestart = true; g_creditOn.store(0); }
    else if (profile == 0x7) {}
    else if (profile == 0x5) { g_creditOn.store(fromRestart ? 1 : 0); fromRestart = false; }
    else { g_creditOn.store(0); fromRestart = false; }
}
extern "C" int XnTitleUp() { return g_creditOn.load(std::memory_order_relaxed); }   // for xenon_menu.cpp
XsdkTexture g_creditTex;
volatile u32* g_creditQuad = nullptr;
void CreditPass() {
    static int state = 0;   // 0 not made, 1 ready, -1 off
    if (state < 0 || !g_creditOn.load(std::memory_order_relaxed)) return;
    if (state == 0) {
        state = -1;
        if (FILE* f = std::fopen("game:/zcredit0.txt", "rb")) { std::fclose(f); return; }
        if (!HalfInit()) return;   // its blit shaders
        if (!NT_SUCCESS(xsdk_texture_create(&g_creditTex, XSDK_FORMAT_A8R8G8B8, kCreditW, kCreditH, 1, false))) return;
        xsdk_texture_upload(&g_creditTex, 0, kCredit, kCreditW * 4u);
        g_creditQuad = xsdk_gpu_alloc(4096);
        // 1024x64 texels drawn 600x37.5 pixels, centred, below the title's copyright line (668 to 705).
        const float pw = 600, ph = 37.5f, px = (kTargetW - pw) / 2, py = 668;
        const float x0 = -1 + 2 * px / kTargetW, x1 = -1 + 2 * (px + pw) / kTargetW;
        const float y0 = 1 - 2 * py / kTargetRows, y1 = 1 - 2 * (py + ph) / kTargetRows;
        const float q[6][4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x0, y1, 0, 1}, {x1, y0, 1, 0}, {x1, y1, 1, 1}};
        for (u32 i = 0; i < 24; ++i) reinterpret_cast<volatile float*>(g_creditQuad)[i] = (&q[0][0])[i];
        xsdk_gpu_invalidate(xsdk_gpu_address(g_creditQuad), 96);
        xsdk_log_write("nsmbw360: gx: title credit ready");
        state = 1;
    }
    SetTallTarget();
    xsdk_gpu_set_shaders(&g_blitVs, &g_blitPs);
    xsdk_built_shader_set_literals(&fxaa_vert);
    xsdk_built_shader_set_literals(&blit_frag);
    xsdk_gpu_set_texture(BLIT_FRAG_SAMPLER_0_0, &g_creditTex, &g_samplers[0][0][0]);
    XsdkBlend bl = {};   // premultiplied over the picture
    bl.color_source = XSDK_BLEND_ONE; bl.color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    bl.alpha_source = XSDK_BLEND_ZERO; bl.alpha_dest = XSDK_BLEND_ONE;
    bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD; bl.write_mask = 0x7;
    XsdkBlendState bs; xsdk_gpu_blend_state(&bs, &bl); xsdk_gpu_set_blend(&bs);
    const XsdkDepthStencil ds = {}; XsdkDepthStencilState dss; xsdk_gpu_depth_stencil_state(&dss, &ds); xsdk_gpu_set_depth_stencil(&dss);
    XsdkRaster rs = {}; rs.cull = XSDK_CULL_NONE; rs.front_clockwise = kFrontClockwise; rs.fill = XSDK_FILL_SOLID;
    XsdkRasterState rst; xsdk_gpu_raster_state(&rst, &rs); xsdk_gpu_set_raster(&rst);
    xsdk_gpu_set_scissor(0, 0, kTargetW, kTargetH);
    xsdk_gpu_set_vertices(0, xsdk_gpu_address(g_creditQuad), 96);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, 6);
    g_stateDirty = true;
}
// the options menu (xenon_menu.cpp's list of rectangles and texts, drawn with tools/make_menufont.py's font),
// the FPS counter and the 4:3 picture's black sides, over everything, as the credit is drawn.
#include "xn_menufont.h"
struct XnMenuCmd { short x, y, w, h; unsigned char kind, id, align, pad; float scale; char text[60]; };
extern "C" const XnMenuCmd* XnMenuList(int* n);   // xenon_menu.cpp
extern "C" uint32_t XnMenuView();
extern "C" int XnOptShowFps();
extern "C" int XnPillarbox();
XsdkTexture g_menuTex;
volatile u32* g_menuQuads = nullptr;   // 3 frames of up to kMenuQuads quads (96 bytes each)
constexpr u32 kMenuQuads = 2048;
const FontGlyph* Glyph(u32 code, u32 set) {
    for (;;) {
        u32 lo = 0, hi = kFontGlyphs;
        while (lo < hi) {
            const u32 m = (lo + hi) / 2;
            const FontGlyph& g = kFontGlyph[m];
            if (g.set < set || (g.set == set && g.code < code)) lo = m + 1; else hi = m;
        }
        if (lo < kFontGlyphs && kFontGlyph[lo].set == set && kFontGlyph[lo].code == code) return &kFontGlyph[lo];
        if (set == 0) return code == '?' ? nullptr : Glyph('?', 0);
        set = 0;   // gold has fewer letters: white then
    }
}
u32 NextUtf8(const char*& s) {
    const unsigned char c = (unsigned char)*s++;
    if (c < 0x80) return c;
    int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
    u32 v = c & (0x3F >> more);
    while (more-- && (*s & 0xC0) == 0x80) v = (v << 6) | ((unsigned char)*s++ & 0x3F);
    return v;
}
void MenuPass() {
    static int state = 0;   // 0 not made, 1 ready, -1 failed
    const bool menu = (XnMenuView() & 1) != 0, fps = XnOptShowFps() != 0, sides = XnPillarbox() != 0;
    // The FPS: frames presented in the last second.
    static u32 fpsT0 = Ticks(), fpsN = 0, fpsShown = 60;
    { ++fpsN; static const u32 sec = (u32)KeQueryPerformanceFrequency(); const u32 t = Ticks(); if (t - fpsT0 >= sec) { fpsShown = (u32)((u64)fpsN * sec / (t - fpsT0)); fpsN = 0; fpsT0 = t; } }
    if ((!menu && !fps && !sides) || state < 0) return;
    if (state == 0) {
        state = -1;
        if (!HalfInit()) return;
        if (!NT_SUCCESS(xsdk_texture_create(&g_menuTex, XSDK_FORMAT_A8R8G8B8, kFontW, kFontH, 1, false))) return;
        u32* px = static_cast<u32*>(std::malloc(kFontW * kFontH * 4u));
        if (!px) return;
        u32 o = 0;
        for (u32 i = 0; i < kFontRuns; ++i) for (u32 k = 0; k < kFontRun[2 * i] && o < kFontW * kFontH; ++k) px[o++] = kFontRun[2 * i + 1];
        xsdk_texture_upload(&g_menuTex, 0, px, kFontW * 4u);
        std::free(px);
        g_menuQuads = xsdk_gpu_alloc(3 * kMenuQuads * 96);
        if (!g_menuQuads) return;
        xsdk_log_write("nsmbw360: gx: options menu ready");
        state = 1;
    }
    volatile float* const out = reinterpret_cast<volatile float*>(g_menuQuads) + (g_frame % 3) * kMenuQuads * 24;
    u32 n = 0;
    // Texels (tx, ty, tw, th) of the atlas at (x, y) pixels of the 1280x720 picture, w x h pixels.
    auto quad = [&](float tx, float ty, float tw, float th, float x, float y, float w, float h) {
        if (n >= kMenuQuads) return;
        const float x0 = -1 + 2 * x / kTargetW, x1 = -1 + 2 * (x + w) / kTargetW;
        const float y0 = 1 - 2 * y / kTargetRows, y1 = 1 - 2 * (y + h) / kTargetRows;
        const float u0 = tx / kFontW, u1 = (tx + tw) / kFontW, v0 = ty / kFontH, v1 = (ty + th) / kFontH;
        const float q[6][4] = {{x0, y0, u0, v0}, {x1, y0, u1, v0}, {x0, y1, u0, v1}, {x0, y1, u0, v1}, {x1, y0, u1, v0}, {x1, y1, u1, v1}};
        for (u32 i = 0; i < 24; ++i) out[n * 24 + i] = (&q[0][0])[i];
        ++n;
    };
    auto rect = [&](u32 solid, float x, float y, float w, float h) {
        if (solid >= sizeof kFontSolid / sizeof kFontSolid[0]) return;
        const unsigned short* r = kFontSolid[solid];
        quad(r[0] + 4.f, r[1] + 4.f, r[2] - 8.f, r[3] - 8.f, x, y, w, h);   // the middle of the 16x16 square
    };
    auto width = [&](const char* s, u32 set) {
        float w = 0;
        while (*s) { const FontGlyph* g = Glyph(NextUtf8(s), set); if (g) w += g->adv16 / 16.f; }
        return w;
    };
    auto text = [&](const char* s, float x, float y, float scale, u32 align, u32 set, float maxW) {
        float w = width(s, set) * scale;
        if (maxW > 0 && w > maxW) { scale *= maxW / w; w = maxW; }
        float pen = align == 1 ? x - w / 2 : align == 2 ? x - w : x;
        const float top = y + (1.f - scale) * 6;   // smaller texts stay in the middle of their row
        while (*s) {
            const FontGlyph* g = Glyph(NextUtf8(s), set);
            if (!g) continue;
            if (g->code != ' ') quad(g->x, g->y, g->w, g->h, pen - kFontPen * scale, top, g->w * scale, g->h * scale);
            pen += g->adv16 / 16.f * scale;
        }
    };
    if (sides) {   // the 4:3 picture on a 16:9 console: what is beside its 960 columns black
        rect(6, 0, 0, 160, kTargetH);
        rect(6, kTargetW - 160, 0, 160, kTargetH);
    }
    if (menu) {
        int count = 0;
        const XnMenuCmd* c = XnMenuList(&count);
        for (int i = 0; i < count; ++i) {
            if (c[i].kind == 0) rect(c[i].id, c[i].x, c[i].y, c[i].w, c[i].h);
            else text(c[i].text, c[i].x, c[i].y, c[i].scale, c[i].align, c[i].id, c[i].w);
        }
    }
    if (fps) {
        char b[16];
        std::snprintf(b, sizeof b, "%u FPS", fpsShown);
        const float x = sides ? 180 : 40;   // the bottom left: the game's HUD is at the top
        rect(0, x - 8, 662, width(b, 0) * .7f + 16, 36);
        text(b, x, 660, .7f, 0, fpsShown >= 58 ? 0 : 1, 0);
    }
    if (n == 0) return;
    volatile u32* const outU = reinterpret_cast<volatile u32*>(out);
    xsdk_gpu_invalidate(xsdk_gpu_address(outU), n * 96);
    SetTallTarget();
    xsdk_gpu_set_shaders(&g_blitVs, &g_blitPs);
    xsdk_built_shader_set_literals(&fxaa_vert);
    xsdk_built_shader_set_literals(&blit_frag);
    xsdk_gpu_set_texture(BLIT_FRAG_SAMPLER_0_0, &g_menuTex, &g_samplers[0][0][0]);
    XsdkBlend bl = {};
    bl.color_source = XSDK_BLEND_ONE; bl.color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    bl.alpha_source = XSDK_BLEND_ZERO; bl.alpha_dest = XSDK_BLEND_ONE;
    bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD; bl.write_mask = 0x7;
    XsdkBlendState bs; xsdk_gpu_blend_state(&bs, &bl); xsdk_gpu_set_blend(&bs);
    const XsdkDepthStencil ds = {}; XsdkDepthStencilState dss; xsdk_gpu_depth_stencil_state(&dss, &ds); xsdk_gpu_set_depth_stencil(&dss);
    XsdkRaster rs = {}; rs.cull = XSDK_CULL_NONE; rs.front_clockwise = kFrontClockwise; rs.fill = XSDK_FILL_SOLID;
    XsdkRasterState rst; xsdk_gpu_raster_state(&rst, &rs); xsdk_gpu_set_raster(&rst);
    xsdk_gpu_set_scissor(0, 0, kTargetW, kTargetH);
    xsdk_gpu_set_vertices(0, xsdk_gpu_address(outU), n * 96);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, n * 6);
    g_stateDirty = true;
}
// the language menu chose another language: this .xex again, from the worker (the thread that has the GPU), once
// the frame is on screen. xsdk_launch would go through exit(), whose static destructors run under the other threads.
extern "C" int XnMenuRestartAsked();   // xenon_menu.cpp
extern "C" void XnLogStop();          // xenon_log.cpp
void RestartIfAsked() {
    if (!XnMenuRestartAsked()) return;
    const char* name = ExLoadedImageName ? std::strrchr(ExLoadedImageName, '\\') : nullptr;
    char path[256];
    std::snprintf(path, sizeof path, "game:\\%s", name ? name + 1 : "NSMBW360.xex");
    xsdk_log_write("nsmbw360: options changed: starting %s again", path);
    XnLogStop();
    xsdk_present_close();
    xsdk_display_close();
    (void)xsdk_gpu_close();
    XamLoaderLaunchTitle(path, 0);
    for (;;) xsdk_thread_sleep(1000);
}
// With no batch open.
void HalfClose();
void AaPass() {
    HalfClose();
    GClock(3);
    struct AaEnd { ~AaEnd() { GClock(4); } } aaEnd;
    g_aaDone = true;
    xsdk_gpu_set_resolve_clears(false, false);
    xsdk_gpu_resolve_texture_rect(&g_aaTex, 0, 0, kTargetW, kTargetH, 0);
    xsdk_gpu_set_resolve_clears(true, true);
    SetTallTarget();
    xsdk_gpu_set_shaders(&g_aaVs, &g_aaPs);
    xsdk_built_shader_set_literals(&fxaa_vert);
    xsdk_built_shader_set_literals(&fxaa_frag);
    xsdk_gpu_set_pixel_constants(FXAA_FRAG_PUSH, g_aaK, 1);
    xsdk_gpu_set_texture(FXAA_FRAG_SAMPLER_0_0, &g_aaTex, &g_samplers[0][0][0]);
    XsdkBlend bl = {};
    bl.color_source = bl.alpha_source = XSDK_BLEND_ONE;
    bl.color_dest = bl.alpha_dest = XSDK_BLEND_ZERO;
    bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD;
    bl.write_mask = 0x7;   // not alpha
    XsdkBlendState bs;
    xsdk_gpu_blend_state(&bs, &bl);
    xsdk_gpu_set_blend(&bs);
    const XsdkDepthStencil ds = {};
    XsdkDepthStencilState dss;
    xsdk_gpu_depth_stencil_state(&dss, &ds);
    xsdk_gpu_set_depth_stencil(&dss);
    XsdkRaster rs = {};
    rs.cull = XSDK_CULL_NONE;
    rs.front_clockwise = kFrontClockwise;
    rs.fill = XSDK_FILL_SOLID;
    XsdkRasterState rst;
    xsdk_gpu_raster_state(&rst, &rs);
    xsdk_gpu_set_raster(&rst);
    xsdk_gpu_set_scissor(0, 0, kTargetW, kTargetH);
    xsdk_gpu_set_vertices(0, xsdk_gpu_address(g_aaQuad), 96);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, 6);
    g_stateDirty = true;
}

void BeginFrame() {
    if (g_inFrame || !Init()) return;
    g_aaScene = g_aaDone = false;
    g_frameStartTicks = Ticks();
    g_stateDirty = true;
    const u32 slot = g_frame % 3;
    if (g_fences[slot]) { const u32 tw = Ticks(); xsdk_gpu_wait(g_fences[slot], 200); g_perf.gpuWait += Ticks() - tw; }
    {
        static const bool gclkOn = [] { FILE* f = std::fopen("game:/zgclk0.txt", "rb"); if (f) std::fclose(f); return f == nullptr; }();
        if (gclkOn && !g_gclk) g_gclk = xsdk_gpu_alloc(3 * kGclkSlots * 16);
        if (g_fences[slot] || g_gclkN[slot]) GClockRead(slot);
#ifdef XN_GPUDRAW
        BcRead(slot);
#endif
        g_gclkCur = gclkOn && g_gclk && g_frame % 10 == 0;
    }
    g_ringPos = g_frameStart = slot * (kRingBytes / 3);
    g_presentAddress = g_offscreen.address;
    {
        static const std::vector<u32> kDiag = [] { std::vector<u32> v; if (FILE* f = std::fopen("game:/zdiag.txt", "rb")) { unsigned x; while (std::fscanf(f, "%u", &x) == 1) v.push_back(x); std::fclose(f); } return v; }();
        g_diagFrame = std::find(std::begin(kDiag), std::end(kDiag), g_frame + 1) != std::end(kDiag);
    }
    const u32 presentStart = Ticks();
    g_drop = g_hz50 && g_frame % 6 == 5;
    g_skip = g_skipReq;
    if (g_skip) g_drop = true;
    if (g_drop) g_presentAddress = g_dropTex.address;
    const bool presented = !g_haveDisplay || g_drop || NT_SUCCESS(xsdk_present_begin(&g_presentAddress, 5000));
    g_perf.present += Ticks() - presentStart;
    if (!presented) return;
    GClock(0);
    SetTallTarget();
    xsdk_gpu_set_depth_clear(1.0f, 0);
    {
        static u32 lastDraws = 0, left = 0;
        XsdkGpuStats st = {};
        xsdk_gpu_stats(&st);
        if (st.system_draws != lastDraws) { lastDraws = st.system_draws; left = 4; }   // counted a little late: a few frames
        if (left) {
            --left;
            xsdk_gpu_resolve_texture_rect(&g_cpuCopyTex[0], 0, 0, kTargetW, kTargetRows,
                (s.bp[0x4F] >> 8 & 0xFF) << 24 | (s.bp[0x4F] & 0xFF) << 16 | (s.bp[0x50] >> 8 & 0xFF) << 8 | (s.bp[0x50] & 0xFF));
            SetTallTarget();
        }
    }
    g_inFrame = true;
    TurnCopyWritten();
    ProcessDoneCopies();
}

// Without a display: a few frames' offscreen texels go to cache:\gxdump_<frame>.raw, still in Xenos's tiled
// layout (k_8_8_8_8, 32x32 tiles), for tools on the PC to untile.
void DumpOffscreen(u32 frame, u32 fence) {
    static const u32 kFrames[] = {60, 300, 900, 1800, 3000};
    static u32 extra[32], nExtra = ~0u;
    if (nExtra == ~0u) {
        nExtra = 0;
        if (FILE* f = std::fopen("game:\\zdump.txt", "rb")) { unsigned v; while (nExtra < 32 && std::fscanf(f, "%u", &v) == 1) extra[nExtra++] = v; std::fclose(f); }
    }
    if (std::find(std::begin(kFrames), std::end(kFrames), frame) == std::end(kFrames) && std::find(extra, extra + nExtra, frame) == extra + nExtra) return;
    xsdk_gpu_wait(fence, 1000);
    char path[64];
    std::snprintf(path, sizeof path, "cache:\gxdump_%u.raw", frame);
    FILE* f = std::fopen(path, "wb");
    if (!f) { xsdk_log_write("nsmbw360: gx: can't write %s", path); return; }
    const size_t n = std::fwrite(const_cast<const uint32_t*>(g_offscreen.texels), 1, g_offscreen.size_bytes, f);
    std::fclose(f);
    xsdk_log_write("nsmbw360: gx: dumped %s (%u of %u bytes, pitch %u)", path, (unsigned)n, g_offscreen.size_bytes,
                   g_offscreen.pitch);
    // The copies kept on the GPU, rows 704 to 847 (the light textures are drawn below the picture), untiled.
    for (u32 k = 0; k < kGpuCopyTextures; ++k) {
        std::snprintf(path, sizeof path, "cache:/gxcopy_%u_%u.raw", frame, k);
        FILE* c = std::fopen(path, "wb");
        if (!c) continue;
        static u32 line[1280];
        for (u32 y = 704; y < kTargetRows; ++y) {
            for (u32 x = 0; x < 1280; ++x) line[x] = g_copyPool[k].texels[xsdk_tiled_2d(x, y, g_copyPool[k].pitch, 2) / 4];
            std::fwrite(line, 4, 1280, c);
        }
        std::fclose(c);
    }
}

void EndFrameBody(bool clear);
void FreeLate();
void DlLog();
void EndFrame(bool clear) {
    const u32 t0 = Ticks();
    EndFrameBody(clear);
    g_perf.endFrame += Ticks() - t0;
}
void EndFrameBody(bool clear) {
    FreeLate();   // an earlier build
    (void)clear;
    if (!g_inFrame) BeginFrame();
    if (!g_inFrame) return;
    EmitBatch();
    HalfClose();
    { static u32 n; if (++n % 600 == 0) {
        struct StatT { u32 t0 = Ticks(); ~StatT() { static const double k = 1000.0 / (double)KeQueryPerformanceFrequency(); xsdk_log_write("nsmbw360: gx: texture statistics took %.2f ms", (Ticks() - t0) * k); } } statT;
        static const double ms = 1000.0 / (double)KeQueryPerformanceFrequency();
        u32 all = 0; u64 dec = 0; for (u32 f = 0; f < 16; ++f) { all += g_texT.n[f]; dec += g_texT.dec[f]; }
        if (all) {
            xsdk_log_write("nsmbw360: gx: new textures in 600 frames: %u; make %.1f ms, wait %.1f, decode %.1f, upload %.1f", all, g_texT.make * ms, g_texT.wait * ms, dec * ms, g_texT.up * ms);
            for (u32 f = 0; f < 16; ++f) if (g_texT.n[f]) xsdk_log_write("nsmbw360: gx:   format %u: %u textures, %.2f Mpixels, decode %.1f ms", f, g_texT.n[f], g_texT.px[f] / 1e6, g_texT.dec[f] * ms);
        }
        g_texT = TexTimes{};
    } }
    { static u32 n; if (++n % 600 == 0) { xsdk_log_write("nsmbw360: gx: half-size layer: %.1f draws in %.1f layers a frame, %.2f screens in all, %.1f small ones drawn as they are, target taken back %u times", g_halfDraws / 600.f, g_halfLayers / 600.f, (double)g_halfArea / (600.0 * kHalfW * kHalfRows), g_halfSkipped / 600.f, g_halfStolen); g_halfArea = 0; g_halfSkipped = 0; g_halfStolen = 0; g_halfDraws = g_halfLayers = 0; } }
    if (SyncCopies()) ProcessPendingCopies(); else { EmitBatch(); ProcessDoneCopies(); }
    if (g_aaOn && g_aaScene && !g_aaDone) { EmitBatch(); AaPass(); }
    CreditPass();
    MenuPass();
    // The picture's 720 rows: the same eDRAM under a target that tall, so the resolve takes them from the top.
    g_stateDirty = true;
    xsdk_gpu_set_target_at(kTargetW, kTargetH, 0, xsdk_gpu_target_tiles(kTargetW, kTargetRows));
    // The EFB is cleared to GXSetCopyClear's colour (BP 0x4F: A, R; 0x50: G, B), alpha included: the world map
    // copies the EFB's alpha (GX_CTF_A8) and multiplies the picture by its inverse, so an alpha of 255 left by a fixed
    // opaque clear blacked the map out. zblackclear.txt (diagnosis): the old opaque black.
    static const bool blackClear = [] { FILE* f = std::fopen("game:\\zblackclear.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    const u32 clearArgb = blackClear ? 0xFF000000u
        : (s.bp[0x4F] >> 8 & 0xFF) << 24 | (s.bp[0x4F] & 0xFF) << 16 | (s.bp[0x50] >> 8 & 0xFF) << 8 | (s.bp[0x50] & 0xFF);
    bool shot = false;
    if (g_shotReady && g_shotCount < 24) {
        const u32 now = Ticks();
        if (!g_shotLast) g_shotLast = now - 10u * 50000000u;            // the first at 20 s
        if (now - g_shotLast >= 30u * 50000000u) { shot = true; g_shotLast = now; }
    }
    if (shot) {   // the same picture into g_shot first, eDRAM kept for the resolve that presents it
        xsdk_gpu_set_resolve_clears(false, false);
        xsdk_gpu_resolve(g_shot.address, kTargetW, kTargetH, clearArgb);
        xsdk_gpu_set_resolve_clears(true, true);
        xsdk_gpu_set_target_at(kTargetW, kTargetH, 0, xsdk_gpu_target_tiles(kTargetW, kTargetRows));
    }
    GClock(5);
    xsdk_gpu_resolve(g_presentAddress, kTargetW, kTargetH, clearArgb);
    GClock(6);
    if (g_haveDisplay && !g_drop) xsdk_present_end();
    g_fences[g_frame % 3] = xsdk_gpu_fence();
    RestartIfAsked();
    {
        const u32 h = g_gpuHead.load(std::memory_order_relaxed);
        if (h - g_gpuTail.load(std::memory_order_acquire) < 64) {
            g_gpuFrames[h % 64] = GpuFrame{g_fences[g_frame % 3], g_frameStartTicks, Ticks()};
            g_gpuHead.store(h + 1, std::memory_order_release);
        }
    }
    g_inFrame = false;
    if (shot) {
        xsdk_gpu_wait(g_fences[g_frame % 3], 1000);
        char path[64];
        std::snprintf(path, sizeof path, g_haveDisplay ? "game:\\shot_%02u_f%u.raw" : "cache:\\shot_%02u_f%u.raw", g_shotCount, g_frame + 1);
        if (FILE* f = std::fopen(path, "wb")) {
            const size_t n = std::fwrite(const_cast<const uint32_t*>(g_shot.texels), 1, g_shot.size_bytes, f);
            std::fclose(f);
            xsdk_log_write("nsmbw360: gx: screenshot %s (%u bytes, pitch %u)", path, (unsigned)n, g_shot.pitch);
        }
        ++g_shotCount;
        g_shotLast = Ticks();
    }
    if (!g_haveDisplay) DumpOffscreen(g_frame + 1, g_fences[g_frame % 3]);
    if (g_frame == 0) {
        // The game thread was found sharing hardware thread 4 with the GX worker: put it alone on 0 (zpin0.txt: leave it).
        const unsigned was = xsdk_thread_hardware_thread();
        // an earlier build moved it to 0 and the console ran worse: only with zpin1.txt.
        FILE* f = std::fopen("game:/zpin1.txt", "rb");
        if (f) { std::fclose(f); if (was != 0) xsdk_thread_move(0); }
        xsdk_log_write("nsmbw360: gx: game thread on hardware thread %u (was %u)", xsdk_thread_hardware_thread(), was);
    } else if (g_frame % 3000 == 0) xsdk_log_write("nsmbw360: gx: game thread on hardware thread %u", xsdk_thread_hardware_thread());
    if (g_frame % 30 == 0 && g_gxMode != 1) XenonOpenGamepads();
    {
        const u32 now = Ticks();
        if (g_lastFrameTicks) g_perf.frame += now - g_lastFrameTicks;
        g_lastFrameTicks = now;
    }
    if (++g_frame % 300 == 0) {
        // how long this block takes on the worker (the game waited ~20 ms for it every 600 frames)
        struct StatT { u32 t0 = Ticks(); ~StatT() { static const double k = 1000.0 / (double)KeQueryPerformanceFrequency(); xsdk_log_write("nsmbw360: gx: statistics took %.2f ms on the worker", (Ticks() - t0) * k); } } statT;
        static const double msPerTick = 1000.0 / (double)KeQueryPerformanceFrequency();
        auto ms = [](u64 t) { return t * msPerTick / 300.0; };
        const double audioMs = g_pollNanos.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0;
        xsdk_log_write("nsmbw360: gx: texture cache %u MB (limit %u MB) in %u textures, %u evicted", (unsigned)(g_texBytes >> 20), (unsigned)(TexBudget() >> 20), (unsigned)TexCount(), g_texEvicted);
        xsdk_log_write("nsmbw360: gx: voices %.1f per frame, %.1f ms in them; output %.1f ms, aux %.1f ms (resampler %.1f, PB reads/writes %.1f)", g_axVoices.exchange(0, std::memory_order_relaxed) / 300.0, g_axVoiceNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0, g_axOutNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0, g_axAuxNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0, g_axResNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0, g_axPbNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0);
        {
            const u32 n = g_gpuFramesDone.exchange(0, std::memory_order_relaxed);
            const u64 busy = g_gpuBusyTicks.exchange(0, std::memory_order_relaxed);
            const u64 lag = g_gpuLagTicks.exchange(0, std::memory_order_relaxed);
            xsdk_log_write("nsmbw360: gx: gpu %.1f ms per frame, done %.1f ms after the frame's end (%u frames timed); waiting for it %.1f ms", n ? busy * msPerTick / n : 0.0, n ? lag * msPerTick / n : 0.0, n, ms(g_perf.gpuWait));
            const double gxMs = ms(g_perf.dl + g_perf.flushOut + g_perf.copyGx + g_perf.endFrame);   // textures and the waits: inside those
            if (g_gxMode == 1) {
            const u32 gf = g_gameFrames.exchange(0, std::memory_order_relaxed);
            const double gameMs = gf ? g_gameFrameTicks.exchange(0, std::memory_order_relaxed) * msPerTick / gf : 0.0;
            const double waitMs = gf ? g_gameWaitTicks.exchange(0, std::memory_order_relaxed) * msPerTick / gf : 0.0;
            const u64 dl = g_hleDlTicks, ff = g_hleFifoTicks;
            if (gf) xsdk_log_write("nsmbw360: gx: on the game thread, the HLE's display-list calls %.1f ms and FIFO bursts %.1f ms a frame (enqueueing included)",
                                   (dl - g_hleDlSeen) * msPerTick / gf, (ff - g_hleFifoSeen) * msPerTick / gf);
            g_hleDlSeen = dl; g_hleFifoSeen = ff;
            { const u64 wt = g_hleWordTicks, wn = g_hleWords;
              if (gf) xsdk_log_write("nsmbw360: gx: on the game thread, the game's word-by-word FIFO writes %.1f ms a frame (%.0f writes, sampled)",
                                     (wt - g_hleWordSeen) * msPerTick / gf, (double)(wn - g_hleWordsSeen) / gf);
              g_hleWordSeen = wt; g_hleWordsSeen = wn;
              if (gf) { char b[512]; int o = 0; for (int k = 0; k < 16; ++k) { const u64 t = g_wordPathTicks[k], n = g_wordPathN[k]; g_wordPathTicks[k] = 0; g_wordPathN[k] = 0; if (n) o += std::snprintf(b + o, sizeof(b) - o, " p%d %.2fms/%.0f", k, t * msPerTick / gf, (double)n / gf); }
                        xsdk_log_write("nsmbw360: gx: word paths:%s", b);
                        xsdk_log_write("nsmbw360: gx: list call phases (ms a frame): hash %.2f probe %.2f record %.2f apply %.2f queue %.2f sync %.2f copy %.2f capture %.2f; %.0f calls; probes gen %.0f sample %.0f full %.0f (%.0f KB)",
                            g_dlPhTicks[0] * msPerTick / gf, g_dlPhTicks[1] * msPerTick / gf, g_dlPhTicks[2] * msPerTick / gf, g_dlPhTicks[3] * msPerTick / gf, g_dlPhTicks[4] * msPerTick / gf, g_dlPhTicks[5] * msPerTick / gf, g_dlPhTicks[6] * msPerTick / gf, g_dlPhTicks[7] * msPerTick / gf,
                            (double)g_dlPhN / gf, (double)g_dlProbeKind[0] / gf, (double)g_dlProbeKind[1] / gf, (double)g_dlProbeKind[2] / gf, g_dlProbeKind[3] / 1024.0 / gf);
                        for (int k = 0; k < 8; ++k) g_dlPhTicks[k] = 0; g_dlPhN = 0; for (int k = 0; k < 4; ++k) g_dlProbeKind[k] = 0; } }
            xsdk_log_write("nsmbw360: gx: worker busy %.1f ms a frame with %.0f records", g_workerBusy * msPerTick / 300.0, g_workerRecs / 300.0);
            xsdk_log_write("nsmbw360: gx: raw draws joined to the one before: %.0f a frame", g_rawJoined / 300.0);
            g_rawJoined = 0;
            if (g_mtxLive) xsdk_log_write("nsmbw360: gx: %u matrices read past their array's copy", (unsigned)g_mtxLive);
            g_mtxLive = 0;
            g_workerBusy = 0; g_workerRecs = 0;
            GxProfLog();
            static u64 viSeen = 0;
            const u64 vi = g_viSleepTicks;
            if (gf) xsdk_log_write("nsmbw360: gx: asleep until the next retrace %.1f ms a frame (inside 'the game itself' below)", (vi - viSeen) * msPerTick / gf);
            viSeen = vi;
            xsdk_log_write("nsmbw360: gx: worker thread: the game's frames %.1f ms (%.1f of them waiting for the worker, %.1f in the audio poll, so the game itself %.1f); the worker's GX work %.1f ms a frame; queue peak %u KB",
                           gameMs, waitMs, audioMs, gameMs - waitMs - audioMs, ms(g_perf.dl + g_perf.flushOut + g_perf.copyGx + g_perf.endFrame), g_gxQueuePeak.exchange(0, std::memory_order_relaxed) >> 10);
        }
        xsdk_log_write("nsmbw360: gx: split per frame: %.1f ms, gx %.1f (lists %.1f, draws outside %.1f, copies %.1f, textures %.1f in those, frame end %.1f, waits in those %.1f), audio poll %.1f, game and the rest %.1f",
                           ms(g_perf.frame), gxMs, ms(g_perf.dl), ms(g_perf.flushOut), ms(g_perf.copyGx), ms(g_perf.texture), ms(g_perf.endFrame), ms(g_perf.present + g_perf.gpuWait), audioMs, ms(g_perf.frame) - gxMs - audioMs);
        }
        xsdk_log_write("nsmbw360: gx: audio %.1f ms per frame (waiting for the mix %.1f, mixing on the worker %.1f; reverb on its thread %.1f, waiting for it %.1f)", audioMs,
                       g_axJoinWaitNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0, g_axMixNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0,
                       g_axFxNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0, g_axFxWaitNs.exchange(0, std::memory_order_relaxed) / 1e6 / 300.0);
        XenonIoLog();
        {
            float v[8];
            XnDlScanStats(v);
            xsdk_log_write("nsmbw360: gx: the game's lists per frame: %.1f, %.0f KB; %.1f by address; %.1f walked (%.0f KB: %.1f too big, %.1f nested, %.1f new)",
                           v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
        }
        xsdk_log_write("nsmbw360: gx: specialised shaders for %u of %u draw states", g_specHits, g_specHits + g_specMiss);
        xsdk_log_write("nsmbw360: gx: per frame: %.0f draw states built in %.1f ms, %.0f batches sent in %.1f ms", g_perf.builds / 300.0, ms(g_perf.buildT), g_perf.emits / 300.0, ms(g_perf.emitT));
        { const double k = 1000.0 / (double)KeQueryPerformanceFrequency() / 300.0; xsdk_log_write("nsmbw360: gx: draw state split per frame (t206): tev %.2f textures %.2f spec %.2f ms", g_bsplit[0] * k, g_bsplit[1] * k, g_bsplit[2] * k); g_bsplit[0] = g_bsplit[1] = g_bsplit[2] = 0; xsdk_log_write("nsmbw360: gx: draw states kept (t210): %.1f taken, %.1f built a frame", g_dscHits / 300.0, g_dscMiss / 300.0); g_dscHits = g_dscMiss = 0; { xsdk_log_write("nsmbw360: gx: lava batches (t218): %u fast, %u slow", g_lavaFast, g_lavaSlow); g_lavaFast = g_lavaSlow = 0; } xsdk_log_write("nsmbw360: gx: texture checks per frame (t208): %.1f same-frame, %.1f first-in-frame: quick %.2f blocks %.2f ms, %.2f full hashes %.2f ms", g_tsplitN[0] / 300.0, g_tsplitN[1] / 300.0, g_tsplit[0] * k, g_tsplit[1] * k, g_tsplitN[2] / 300.0, g_tsplit[2] * k); for (int q = 0; q < 3; ++q) g_tsplit[q] = g_tsplitN[q] = 0; }
        g_specHits = g_specMiss = 0;
        xsdk_log_write("nsmbw360: gx: lighting per 300 frames: XF light words %u, XF channels lit %u, GXSetChanCtrl lit %u, GXLoadLightObjImm %u, GXInitLightPos %u", g_litStats[0], g_litStats[1], g_litStats[2], g_litStats[3], g_litStats[4]);
        std::memset(g_litStats, 0, sizeof g_litStats);
        xsdk_log_write("nsmbw360: gx: batch per frame: first %u, constants %u, textures %u, blend %u, depth %u, cull %u, scissor %u, size %u, joined %u", g_why[0]/300, g_why[1]/300, g_why[2]/300, g_why[3]/300, g_why[4]/300, g_why[5]/300, g_why[6]/300, g_why[7]/300, g_why[8]/300);
        std::memset(g_why, 0, sizeof g_why);
        xsdk_log_write("nsmbw360: gx: frame %u, %u draws in the last; per frame %.1f ms (draws %.1f, present wait %.1f, "
                       "copies %.1f wait + %.1f cpu for %.1f, textures %.1f for %.1f uploads, %.1f stalls; vtx %.1f state %.1f dl %.1f dec %.1f reg %.1f verts %.0f dropped %.1f)",
                       g_frame, g_draws, ms(g_perf.frame), ms(g_perf.flush), ms(g_perf.present), ms(g_perf.copyWait),
                       ms(g_perf.copyCpu), g_perf.copies / 300.0, ms(g_perf.texture), g_perf.uploads / 300.0,
                       g_perf.stalls / 300.0, ms(g_perf.vtx), ms(g_perf.state), ms(g_perf.dl), ms(g_perf.dec), ms(g_perf.reg), g_perf.verts / 300.0, g_perf.dropped / 300.0);
        xsdk_log_write("nsmbw360: gx: vertex work per frame: transform %.1f ms, ring copy %.1f ms, indices %.1f ms; %.0f draws from the game, %.0f more merged into them",
                       ms(g_perf.xform), ms(g_perf.ringCopy), ms(g_perf.idxWrite), g_perf.adds / 300.0, g_perf.merged / 300.0);
        xsdk_log_write("nsmbw360: gx: draw paths per frame: raw %.0f, float %.0f, cpu %.0f (texgen row %.0f, texmtx %.0f)", g_perf.pathRaw / 300.0, g_perf.pathFloat / 300.0, g_perf.pathCpu / 300.0, g_perf.cpuWhy[0] / 300.0, g_perf.cpuWhy[1] / 300.0);
        if (g_gclkSum.n) {
            const double k = 1.0 / (498.75 * 1000.0 * g_gclkSum.n);   // GPU clocks to ms per frame
            xsdk_log_write("nsmbw360: gx: GPU clock (%u frames): frame %.1f ms, of it EFB copies %.1f (%.1f of them), smoothing %.1f, picture resolve %.1f, so draws %.1f",
                           g_gclkSum.n, g_gclkSum.frame * k, g_gclkSum.copies * k, (double)g_gclkSum.ncopies / g_gclkSum.n, g_gclkSum.aa * k, g_gclkSum.last * k,
                           (g_gclkSum.frame - g_gclkSum.copies - g_gclkSum.aa - g_gclkSum.last) * k);
            g_gclkSum = GclkSum{};
        }
        xsdk_log_write("nsmbw360: gx: copies per frame %.1f: %.2f Mpixels resolved, %.1f of a quarter screen or more, %.1f depth",
                       g_perf.copies / 300.0, g_perf.copyPix / 300.0 / 1e6, g_perf.copyBig / 300.0, g_perf.copyDepth / 300.0);
        DlLog();
        g_perf = Perf{};
    }
    g_draws = 0;
}

// ---- textures ----------------------------------------------------------------------------------------------------
inline u32 Argb(u32 a, u32 r, u32 g, u32 b) { return a << 24 | r << 16 | g << 8 | b; }
inline u32 From565(u16 v) { return Argb(255, (v >> 11) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31); }
inline u32 From5A3(u16 v) {
    if (v & 0x8000) return Argb(255, ((v >> 10) & 31) * 255 / 31, ((v >> 5) & 31) * 255 / 31, (v & 31) * 255 / 31);
    return Argb(((v >> 12) & 7) * 255 / 7, ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17);
}
inline u32 FromIA8(u16 v) { const u32 i = v & 0xFF; return Argb(v >> 8, i, i, i); }
inline u16 Be16(const u8* p) { return (u16)(p[0] << 8 | p[1]); }

u32 TlutEntry(const TlutObj& t, u32 i) {
    if (!t.data || i >= t.n) return 0;
    const u16 v = Be16(static_cast<const u8*>(t.data) + i * 2);
    if (t.fmt == GX_TL_RGB565) return From565(v);
    if (t.fmt == GX_TL_RGB5A3) return From5A3(v);
    return FromIA8(v);
}

// Decodes one Wii texture's first level into out (w*h ARGB words).
void Decode(const TexObj& t, const TlutObj* tlut, std::vector<u32>& out) {
    const u32 w = t.w, h = t.h;
    out.assign((size_t)w * h, 0);
    const u8* p = static_cast<const u8*>(t.data);
    if (!p) return;
    auto put = [&](u32 x, u32 y, u32 c) { if (x < w && y < h) out[(size_t)y * w + x] = c; };
    auto blocks = [&](u32 bw, u32 bh, auto&& texel) {
        for (u32 by = 0; by < h; by += bh)
            for (u32 bx = 0; bx < w; bx += bw)
                for (u32 y = 0; y < bh; ++y)
                    for (u32 x = 0; x < bw; ++x) texel(bx + x, by + y);
    };
    switch (t.fmt) {
    case GX_TF_I4: blocks(8, 8, [&](u32 x, u32 y) { const u8 b = *p; const u32 i = ((x & 1) ? (b & 15) : (b >> 4)) * 17; put(x, y, Argb(i, i, i, i)); if (x & 1) ++p; }); break;
    case GX_TF_I8: blocks(8, 4, [&](u32 x, u32 y) { const u32 i = *p++; put(x, y, Argb(i, i, i, i)); }); break;
    case GX_TF_IA4: blocks(8, 4, [&](u32 x, u32 y) { const u8 b = *p++; const u32 i = (b & 15) * 17; put(x, y, Argb((b >> 4) * 17, i, i, i)); }); break;
    case GX_TF_IA8: blocks(4, 4, [&](u32 x, u32 y) { put(x, y, FromIA8(Be16(p))); p += 2; }); break;
    case GX_TF_RGB565: blocks(4, 4, [&](u32 x, u32 y) { put(x, y, From565(Be16(p))); p += 2; }); break;
    case GX_TF_RGB5A3: blocks(4, 4, [&](u32 x, u32 y) { put(x, y, From5A3(Be16(p))); p += 2; }); break;
    case GX_TF_RGBA8:
        for (u32 by = 0; by < h; by += 4)
            for (u32 bx = 0; bx < w; bx += 4, p += 64)
                for (u32 i = 0; i < 16; ++i)
                    put(bx + (i & 3), by + (i >> 2), Argb(p[i * 2], p[i * 2 + 1], p[32 + i * 2], p[32 + i * 2 + 1]));
        break;
    case GX_TF_C4: blocks(8, 8, [&](u32 x, u32 y) { const u8 b = *p; const u32 i = (x & 1) ? (b & 15) : (b >> 4); put(x, y, tlut ? TlutEntry(*tlut, i) : Argb(255, i * 17, i * 17, i * 17)); if (x & 1) ++p; }); break;
    case GX_TF_C8: blocks(8, 4, [&](u32 x, u32 y) { const u32 i = *p++; put(x, y, tlut ? TlutEntry(*tlut, i) : Argb(255, i, i, i)); }); break;
    case GX_TF_C14X2: blocks(4, 4, [&](u32 x, u32 y) { const u32 i = Be16(p) & 0x3FFF; p += 2; put(x, y, tlut ? TlutEntry(*tlut, i) : 0xFFFFFFFFu); }); break;
    case GX_TF_CMPR:
        for (u32 by = 0; by < h; by += 8)
            for (u32 bx = 0; bx < w; bx += 8)
                for (u32 sub = 0; sub < 4; ++sub, p += 8) {
                    const u16 c0 = Be16(p), c1 = Be16(p + 2);
                    u32 pal[4] = {From565(c0), From565(c1), 0, 0};
                    auto ch = [](u32 c, int sh) { return (c >> sh) & 0xFF; };
                    auto mixc = [&](u32 a, u32 b, u32 wa, u32 wb, u32 d) {
                        return Argb(255, (ch(a, 16) * wa + ch(b, 16) * wb) / d, (ch(a, 8) * wa + ch(b, 8) * wb) / d, (ch(a, 0) * wa + ch(b, 0) * wb) / d);
                    };
                    if (c0 > c1) { pal[2] = mixc(pal[0], pal[1], 5, 3, 8); pal[3] = mixc(pal[0], pal[1], 3, 5, 8); }
                    else { pal[2] = mixc(pal[0], pal[1], 1, 1, 2); pal[3] = pal[2] & 0x00FFFFFFu; }
                    for (u32 y = 0; y < 4; ++y)
                        for (u32 x = 0; x < 4; ++x)
                            put(bx + (sub & 1) * 4 + x, by + (sub >> 1) * 4 + y, pal[(p[4 + y] >> (6 - x * 2)) & 3]);
                }
        break;
    default: std::fill(out.begin(), out.end(), 0xFFFF00FFu); break;   // unknown: magenta
    }
}

u32 Bytes(const TexObj& t) {
    const u32 w = (t.w + 7) & ~7u, h = (t.h + 7) & ~7u;
    switch (t.fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: return w * h / 2;
    case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8: return w * h;
    case GX_TF_RGBA8: return w * h * 4;
    default: return w * h * 2;
    }
}

// Three textures an entry: a changed texture goes into the one last drawn three frames ago, which BeginFrame's fence
// has freed, so a texture that changes every frame (the light textures GXCopyTex makes) needs no wait.
// A format's blocks: texels across and down, and bytes (Decode's layouts).
void BlockOf(u32 fmt, u32& bw, u32& bh, u32& bytes) {
    bw = 4; bh = 4; bytes = 32;
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: bw = 8; bh = 8; break;
    case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8: bw = 8; break;
    case GX_TF_RGBA8: bytes = 64; break;
    default: break;
    }
}

// Copies GXCopyTex wrote into part of a bigger texture (a tile animation into its atlas), by destination: the next
// look-up of that texture re-decodes just those rectangles into the texture it has, instead of all of it.
struct DirtyRect { const u8* dest; u32 w, h; std::vector<u32> hi; };   // hi: 64x64, for a doubled atlas
std::vector<DirtyRect> g_dirty;

struct CachedTex { XsdkTexture tex[3]; bool made[3]; u32 cur; u32 uploadFrame[3]; u64 hash; u32 lastFrame; u32 quick = 0; u32 fullFrame = 0; std::vector<u32> blocks; u32 scale = 1; };
// Guest ranges texture copies wrote, this frame and the last: a texture there gets its full hash.
struct WrittenRange { const u8* p; u32 n; };
std::vector<WrittenRange> g_copyWritten[2];
bool CopyWrote(const void* data, u32 bytes) {
    const u8* a = static_cast<const u8*>(data);
    for (const auto& l : g_copyWritten)
        for (const WrittenRange& r : l)
            if (a < r.p + r.n && r.p < a + bytes) return true;
    return false;
}
void TurnCopyWritten() { g_copyWritten[1].swap(g_copyWritten[0]); g_copyWritten[0].clear(); }
// 64 words spread over the texture, plus its size.
u32 QuickHash(const void* data, u32 bytes) {
    const u32* w = static_cast<const u32*>(data);
    const u32 n = bytes / 4;
    u32 h = 2166136261u ^ bytes;
    if (!n) return h;
    const u32 step = n > 64 ? n / 64 : 1;
    for (u32 i = 0; i < n; i += step) h = (h ^ w[i]) * 16777619u;
    return h ^ w[n - 1];
}
// An atlas' 32-byte blocks (CachedTex::blocks): their hashes, 0 for one a copy has written since the full decode.
u32 BlockHash(const u8* p) {
    const u32* w = reinterpret_cast<const u32*>(p);
    u32 h = 0x9E3779B9u;
    for (u32 i = 0; i < 8; ++i) h = (h ^ w[i]) * 16777619u;
    return h | 1;
}
bool BlocksSame(const std::vector<u32>& b, const u8* base) {
    const u32 n = (u32)b.size(), part = (n + 15) / 16, first = (g_frame & 15) * part, last = std::min(first + part, n);
    for (u32 i = first; i < last; ++i) {
        if (!(i & 3)) __builtin_prefetch(base + i * 32 + 1024);
        if (b[i] && b[i] != BlockHash(base + i * 32)) return false;
    }
    return true;
}
std::atomic<u32> g_iconSig{0};   // a glyph (gx_glyphs.h) for each of seven Wii buttons, four bits each; 0: none yet
std::unordered_map<u64, CachedTex> g_texCache;
std::vector<u32> g_decode;

u64 Fnv(const u8* p, u32 n, u64 h = 0xcbf29ce484222325ull) {
    // Every 16th word of a big texture: enough to see it change, cheap enough every frame.
    const u32 step = n > 65536 ? 64 : 4;
    for (u32 i = 0; i + 4 <= n; i += step) { u32 v; std::memcpy(&v, p + i, 4); h = (h ^ v) * 0x100000001b3ull; }
    return h;
}

void ProcessPendingCopies();
bool CopyPendingAt(const void* data, u32 bytes);

// RGBA8 copies that aren't read back: a texture over the destination samples their rectangle of g_copyTex instead
// (as Aurora keeps EFB copies on the GPU on the PC). Good for the frame they were made in and the next.
struct GpuCopy { const void* dest; float u0, v0, du, dv; u32 frame; u32 pool; u32 chan = 4; u32 keep = 0, hash = 0, checked = 0; bool ready = false, full = false; };   // chan: 0-3 one channel (R8 ... A8), 4 RGBA
std::vector<GpuCopy> g_gpuCopies;
struct PoolRect { u32 x0, y0, x1, y1, frame, pool; const void* dest; };
std::vector<PoolRect> g_poolRects;
const GpuCopy* FindGpuCopy(const void* data) {
    for (GpuCopy& c : g_gpuCopies) {
        if (c.dest != data) continue;
        if (!c.keep) { if (c.frame + 1 >= g_frame) return &c; continue; }
        if (c.ready && c.checked != g_frame) {
            c.checked = g_frame;
            if (QuickHash(c.dest, c.keep) != c.hash) { c.keep = 0; c.frame = 0; continue; }   // something else is there now
        }
        return &c;
    }
    return nullptr;
}

// The cache holds every texture as RGBA8, up to three copies each: a level's worth is more than the console has left
// after the game's 150 MB of memory and the xex, so past a budget (texbudget.txt beside the .xex holds it in MB) the
// ones not drawn for the longest go. The GPU is waited for once, so nothing it still reads is freed.
size_t TexCount() { return g_texCache.size(); }
u64 TexBudget() {
    static const u64 b = [] {
        unsigned mb = 56;   // was 56; an earlier build peaked at 27 MB, and the console has ~20 MB less free since an earlier build
        if (FILE* f = std::fopen("game:\\texbudget.txt", "rb")) { unsigned v; if (std::fscanf(f, "%u", &v) == 1 && v >= 8) mb = v; std::fclose(f); }
        return (u64)mb << 20;
    }();
    return b;
}
extern "C" unsigned XenonFreeKB();
extern "C" uint32_t XnIoShed(uint32_t want);   // xenon_io.cpp
// The budget the console can really give: on it the title ran out of memory with the cache at ~42 MB of its 56, and the
// failed create then dropped every texture at once (85 times in a 2 h log, a stutter each). So the cache also stays
// kReserve clear of the free memory and lets its oldest go a few at a time. ztexreserve.txt: that reserve in MB.
u64 TexBudgetNow(u64 need) {
    static const u64 reserve = [] {
        unsigned mb = 20;   // was 12; free memory sat at 11-20 MB and a scene load ran it out
        if (FILE* f = std::fopen("game:/ztexreserve.txt", "rb")) { unsigned v; if (std::fscanf(f, "%u", &v) == 1) mb = v; std::fclose(f); }
        return (u64)mb << 20;
    }();
    const u64 budget = TexBudget();
    if (reserve == 0) return budget;
    unsigned kb = XenonFreeKB();
    if (kb == ~0u) return budget;
    // files read ahead go before textures in use.
    if (((u64)kb << 10) < reserve + need && XnIoShed((u32)(reserve + need - ((u64)kb << 10)) + (8u << 20))) kb = XenonFreeKB();
    const u64 freeBytes = (u64)kb << 10;
    if (freeBytes >= reserve + need) return budget;            // room: the fixed budget decides
    const u64 shortBy = reserve + need - freeBytes;
    const u64 room = g_texBytes > shortBy ? g_texBytes - shortBy + need : need;
    return std::min(budget, std::max<u64>(room, 8ull << 20));
}
void EvictTextures(u64 need, u64 keep) {
    const u64 budget = need == ~0ull ? TexBudget() : TexBudgetNow(need);
    if (need != ~0ull && g_texBytes + need <= budget) return;
    xsdk_gpu_wait(xsdk_gpu_fence(), 100);
    std::vector<std::pair<u32, u64>> order;   // last frame drawn, key
    for (const auto& kv : g_texCache)
        if (kv.first != keep && kv.second.lastFrame != g_frame) order.emplace_back(kv.second.lastFrame, kv.first);
    std::sort(order.begin(), order.end());
    // room to spare, so it isn't every texture; under memory pressure only what's needed plus 4 MB, so it isn't a wipe
    const u64 goal = need == ~0ull ? 0 : budget < TexBudget() ? (budget > (4ull << 20) ? budget - (4ull << 20) : 0) : budget * 3 / 4;
    for (const auto& o : order) {
        if (need != ~0ull && g_texBytes + need <= goal) break;
        auto it = g_texCache.find(o.second);
        for (int i = 0; i < 3; ++i)
            if (it->second.made[i]) { g_texBytes -= it->second.tex[i].size_bytes; xsdk_gpu_free(it->second.tex[i].texels); }
        g_texCache.erase(it);
        ++g_texEvicted;
    }
}

#include "gx_glyphs.h"
#include "gx_icons37.h"
u32 IconOf(const TexObj& t) {   // 0 none, 1 the picture font, 2 the "2", 3 the d-pad, 4... kIconImages
    if (t.ci || (t.fmt != GX_TF_RGB5A3 && t.fmt != GX_TF_IA8)) return 0;
    u32 image = 0;   // its bytes: Bytes rounds both sides to 8, its format's blocks don't (the balloon's 80x76)
    for (u32 k = 0; k < std::size(kIconImages) && !image; ++k)
        if (kIconImages[k].w == t.w && kIconImages[k].h == t.h && kIconImages[k].fmt == (u32)t.fmt) image = kIconImages[k].bytes;
    if (t.fmt != GX_TF_RGB5A3 && !image) return 0;
    const bool font = t.w == 256 && t.h == 256, two = t.w == 40 && t.h == 40, pad = t.w == 48 && t.h == 48;
    if ((!font && !two && !pad && !image) || !g_iconSig.load(std::memory_order_relaxed)) return 0;
    struct Seen { const void* data; u32 quick, kind, size; };
    static Seen seen[64];
    const u32 bytes = image ? image : (u32)t.w * t.h * 2, quick = QuickHash(t.data, bytes);
    const uintptr_t v = reinterpret_cast<uintptr_t>(t.data);
    Seen& sn = seen[(v >> 5 ^ v >> 12) & 63];
    if (sn.data == t.data && sn.quick == quick && sn.size == ((u32)t.w << 16 | t.h)) return sn.kind;
    const u64 h = XXH64(t.data, bytes, 0);
    sn = Seen{t.data, quick, font && h == 0x7b53229a3b86fedeull ? 1u : two && h == 0x332ba0ec293b70b9ull ? 2u
                             : pad && h == 0x6de12cfa944308b1ull ? 3u : 0u, (u32)t.w << 16 | t.h};
    for (u32 k = 0; k < std::size(kIconImages) && image && !sn.kind; ++k)
        if (kIconImages[k].hash == h && kIconImages[k].bytes == bytes) sn.kind = 4 + k;
    if (sn.kind) { static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: button icons: texture %u at %p", (unsigned)sn.kind, t.data); }
    return sn.kind;
}
u32 MixTexel(u32 a, u32 b) {   // 3 sixteenths of b, unless one is see-through and the other not
    return ((a ^ b) >> 24) >= 0x80 ? a : (((a & 0xFF00FF) * 13 + (b & 0xFF00FF) * 3) >> 4 & 0xFF00FF) |
                                         (((a >> 8 & 0xFF00FF) * 13 + (b >> 8 & 0xFF00FF) * 3) << 4 & 0xFF00FF00);
}
// an earlier build tiled the game's textures; an earlier build's GPU clock showed no gain and the world map looked wrong, so an earlier build
// is back to linear. ztextiled1.txt: tiled. A texel's word in either layout.
inline bool TexTiledOn() {
    static const bool on = [] { FILE* f = std::fopen("game:/ztextiled1.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    return on;
}
inline u32 TexIdx(const XsdkTexture& t, u32 x, u32 y) { return t.tiled ? xsdk_tiled_2d(x, y, t.pitch, 2) >> 2 : y * t.pitch + x; }
// g_decode (w by h) at twice the size, with the icons' glyphs over their cells.
// Source rows [y0, y1) of the doubled texture: each band its own buffers, so bands run side by side.
void DoubleBand(XsdkTexture& tex, const u32* in, u32 w, u32 h, u32 y0, u32 y1) {
    std::vector<u32> wide[3], row(w * 2);
    for (auto& r : wide) r.resize(w * 2);
    auto widen = [&](u32 y, std::vector<u32>& r) {
        const u32* p = in + (size_t)y * w;
        for (u32 x = 0; x < w; ++x) { r[x * 2] = MixTexel(p[x], p[x ? x - 1 : 0]); r[x * 2 + 1] = MixTexel(p[x], p[x + 1 < w ? x + 1 : x]); }
    };
    widen(y0 ? y0 - 1 : 0, wide[0]); widen(y0, wide[1]);
    for (u32 y = y0; y < y1; ++y) {
        widen(std::min(y + 1, h - 1), wide[2]);
        for (u32 k = 0; k < 2; ++k) {
            const std::vector<u32>& other = wide[k * 2];
            for (u32 x = 0; x < w * 2; ++x) row[x] = MixTexel(wide[1][x], other[x]);
            xsdk_texture_upload_rows(&tex, 0, y * 2 + k, 1, row.data(), w * 2 * 4);
        }
        wide[0].swap(wide[1]);
        wide[1].swap(wide[2]);
    }
}
// the doubled tileset (2048x2048, 4 M texels mixed three times) cost 80-90 ms on the worker at each level's
// entry; three helper threads on hardware threads 2-4, idle while a level loads, take three quarters of it.
// zdouble1.txt: one thread, as before.
struct DoubleHelper {
    std::mutex m; std::condition_variable cv, doneCv;
    const std::function<void(int)>* job = nullptr; bool busy = false;
};
DoubleHelper g_dbl[3];
void DoubleHelperMain(int i) {
    xsdk_thread_move(2 + i);
    DoubleHelper& d = g_dbl[i];
    for (;;) {
        std::unique_lock<std::mutex> lock(d.m);
        d.cv.wait(lock, [&] { return d.busy; });
        lock.unlock();
        (*d.job)(i + 1);
        lock.lock();
        d.busy = false;
        d.doneCv.notify_all();
    }
}
// job(0) here, job(1..3) on the helpers (hardware threads 2-4), back when all four are done.
void OnFourThreads(const std::function<void(int)>& job) {
    static std::once_flag started;
    std::call_once(started, [] { for (int i = 0; i < 3; ++i) std::thread(DoubleHelperMain, i).detach(); });
    for (int i = 0; i < 3; ++i) {
        DoubleHelper& d = g_dbl[i];
        std::lock_guard<std::mutex> lock(d.m);
        d.job = &job; d.busy = true;
        d.cv.notify_one();
    }
    job(0);
    for (int i = 0; i < 3; ++i) {
        DoubleHelper& d = g_dbl[i];
        std::unique_lock<std::mutex> lock(d.m);
        d.doneCv.wait(lock, [&] { return !d.busy; });
    }
}
// a big texture's decode (a 1024x1024 RGB5A3 tileset: ~20 ms) in four bands of block rows, side by side.
// zdecode1.txt: one thread.
void DecodeFast(const TexObj& t, const TlutObj* tlut, std::vector<u32>& out) {
    static const bool single = [] { FILE* f = std::fopen("game:/zdecode1.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    u32 bw, bh, bb;
    BlockOf(t.fmt, bw, bh, bb);
    const u32 rows = (t.h + bh - 1) / bh, rowBlocks = (t.w + bw - 1) / bw;
    if (single || !t.data || (u32)t.w * t.h < 256u * 256u || rows < 8) { Decode(t, tlut, out); return; }
    out.resize((size_t)t.w * t.h);
    static std::vector<u32> part[4];
    const std::function<void(int)> job = [&](int k) {
        const u32 r0 = rows * k / 4, r1 = rows * (k + 1) / 4;
        TexObj sub = t;
        sub.data = static_cast<const u8*>(t.data) + (size_t)r0 * rowBlocks * bb;
        const u32 y0 = r0 * bh, y1 = std::min<u32>(r1 * bh, t.h);
        sub.h = (u16)(y1 - y0);
        Decode(sub, tlut, part[k]);
        std::memcpy(out.data() + (size_t)y0 * t.w, part[k].data(), (size_t)(y1 - y0) * t.w * 4);
    };
    OnFourThreads(job);
}
void UploadDoubled(XsdkTexture& tex, u32 w, u32 h, u32 icon) {
    volatile uint32_t* const out = tex.texels;
    const u32* const in = g_decode.data();
    static const bool single = [] { FILE* f = std::fopen("game:/zdouble1.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (single || h < 64) DoubleBand(tex, in, w, h, 0, h);
    else {
        const std::function<void(int)> job = [&](int k) { DoubleBand(tex, in, w, h, h * k / 4, h * (k + 1) / 4); };
        OnFourThreads(job);
        static u32 n = 0;
        if (++n <= 4) xsdk_log_write("nsmbw360: gx: doubled texture %ux%u on 4 threads", w, h);
    }
    if (!icon) return;
    if (icon >= 4) {
        const IconImage& im = kIconImages[icon - 4];
        u32 x = 0, y = 0;
        for (u32 r = 0; r < im.runs; ++r)
            for (u32 n = im.run[r * 2]; n; --n) {
                out[TexIdx(tex, x, y)] = im.run[r * 2 + 1];
                if (++x == w * 2) { x = 0; ++y; }
            }
        return;
    }
    const u32 sig = g_iconSig.load(std::memory_order_relaxed);
    auto paste = [&](u32 slot, u32 x0, u32 y0, u32 size) {
        const u32 glyph = sig >> (4 * slot) & 15;
        if (glyph >= kGlyphCount) return;
        const u32* const g = size == 64 ? kGlyph64[glyph] : size == 80 ? kGlyph80[glyph] : kGlyph96[glyph];
        for (u32 y = 0; y < size; ++y) for (u32 x = 0; x < size; ++x) out[TexIdx(tex, x0 + x, y0 + y)] = g[y * size + x];
    };
    if (icon == 1) {
        static const u8 cell[7] = {0x21, 0x22, 0x23, 0x25, 0x26, 0x27, 0x28};   // up, A, B, +, -, 1, 2
        for (u32 k = 0; k < 7; ++k) { const u32 c = cell[k] - 0x20u; paste(k, c % 7 * 66, c / 7 * 66, 64); }
    } else if (icon == 2) paste(6, 0, 0, 80);
    else paste(0, 0, 0, 96);
}
// a tileset's doubled texture (2048x2048, ~70-180 ms of mixing and writing) made in the background: the level
// starts with it as it is, a thread on hardware thread 4 doubles a copy of its texels into a texture of its own, and
// the next look-up once that's done takes it (the old one freed three frames later). zhiasync0.txt: at once, as before.
struct UpJob { u64 key = 0, hash = 0; XsdkTexture tex{}; std::vector<u32> px; u32 w = 0, h = 0; std::atomic<int> state{0}; };   // 0 free, 1 doubling, 2 done
UpJob g_up[4];
std::mutex g_upMutex; std::condition_variable g_upWake;
struct LateFree { void* p; u32 frame; };
std::vector<LateFree> g_lateFree;
bool HiAsyncOn() { static const bool off = [] { FILE* f = std::fopen("game:/zhiasync0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }(); return !off; }
void UpThread() {
    xsdk_thread_move(4);
    for (;;) {
        UpJob* job = nullptr;
        {
            std::unique_lock<std::mutex> lock(g_upMutex);
            g_upWake.wait(lock, [&] { for (UpJob& j : g_up) if (j.state.load() == 1) { job = &j; return true; } return false; });
        }
        const u32 t0 = Ticks();
        DoubleBand(job->tex, job->px.data(), job->w, job->h, 0, job->h);
        static u32 told = 0;
        if (told++ < 8) xsdk_log_write("nsmbw360: gx: tileset doubled in the background in %.1f ms", (Ticks() - t0) * 1000.0 / (double)KeQueryPerformanceFrequency());
        job->state.store(2, std::memory_order_release);
    }
}
bool StartUpgrade(u64 key, u64 hash, const std::vector<u32>& px, u32 w, u32 h) {
    for (UpJob& j : g_up) if (j.state.load() != 0 && j.key == key) return true;   // on its way
    UpJob* job = nullptr;
    for (UpJob& j : g_up) if (j.state.load() == 0) { job = &j; break; }
    if (!job) return false;
    if (!NT_SUCCESS(xsdk_texture_create(&job->tex, XSDK_FORMAT_A8R8G8B8, w * 2, h * 2, 1, TexTiledOn()))) return false;
    try { job->px = px; } catch (const std::bad_alloc&) { xsdk_gpu_free(job->tex.texels); return false; }   // an earlier build
    job->key = key; job->hash = hash; job->w = w; job->h = h;
    static std::once_flag started;
    std::call_once(started, [] { std::thread(UpThread).detach(); });
    { std::lock_guard<std::mutex> lock(g_upMutex); job->state.store(1); }
    g_upWake.notify_one();
    return true;
}
// The doubled texture, if it is ready, into the cache's place for `key` (from the worker, between draws).
void TakeUpgrade(u64 key, CachedTex& c) {
    for (UpJob& j : g_up) {
        if (j.key != key || j.state.load(std::memory_order_acquire) != 2) continue;
        if (c.hash == j.hash && c.scale == 1) {
            for (int i = 0; i < 3; ++i) if (c.made[i]) { g_texBytes -= c.tex[i].size_bytes; g_lateFree.push_back(LateFree{c.tex[i].texels, g_frame}); c.made[i] = false; }
            xsdk_gpu_invalidate(j.tex.address, j.tex.size_bytes);
            c.tex[0] = j.tex; c.made[0] = true; c.cur = 0; c.scale = 2; c.uploadFrame[0] = g_frame;
            g_texBytes += j.tex.size_bytes;
        } else xsdk_gpu_free(j.tex.texels);   // changed meanwhile: the next upgrade will do
        j.px.clear(); j.px.shrink_to_fit(); j.key = 0;
        j.state.store(0);
    }
}
void FreeLate() {
    if (g_lateFree.empty()) return;
    size_t k = 0;
    for (const LateFree& f : g_lateFree) { if (g_frame - f.frame >= 3) xsdk_gpu_free(f.p); else g_lateFree[k++] = f; }
    g_lateFree.resize(k);
}
const XsdkTexture* TextureLook(const TexObj& t, float* uv, bool* gpuCopy, u32* copyChan);
// a texture looked up again in the same frame (hundreds a frame on the maps): the answer of the last look-up,
// while nothing it depends on can have changed (no copy processed, no eviction, same copies and icon state).
// zmemo0.txt: off.
struct TexMemo { const void* data; const void* tlutData; u32 fmtWh; u32 frame, epoch, evicted, copies, icon; const XsdkTexture* r; };
TexMemo g_texMemo[128];
const XsdkTexture* Texture(const TexObj& t, float* uv = nullptr, bool* gpuCopy = nullptr, u32* copyChan = nullptr) {
    static const bool off = [] { FILE* f = std::fopen("game:/zmemo0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off || SyncCopies() || !t.data) return TextureLook(t, uv, gpuCopy, copyChan);
    const TlutObj* tlut = !t.ci ? nullptr : t.tlut < 20 ? &s.tluts[t.tlut]
                        : t.tlut >= kBpTlut && t.tlut < kBpTlut + GX_MAX_TEXMAP ? &g_bpTlutFor[t.tlut - kBpTlut] : nullptr;
    const void* const td = tlut ? tlut->data : nullptr;
    const u32 fmtWh = (u32)t.fmt << 24 ^ (u32)t.w << 12 ^ t.h ^ (t.ci ? 0x80000000u : 0u) ^ (u32)t.tlut << 20;
    const uintptr_t v = reinterpret_cast<uintptr_t>(t.data);
    TexMemo& m = g_texMemo[(v >> 5 ^ v >> 13 ^ fmtWh) & 127];
    const u32 icon = g_iconSig.load(std::memory_order_relaxed), copies = (u32)g_gpuCopies.size();
    if (m.data == t.data && m.tlutData == td && m.fmtWh == fmtWh && m.frame == g_frame && m.epoch == g_copyEpoch &&
        m.evicted == g_texEvicted && m.copies == copies && m.icon == icon && m.r) {
        if (gpuCopy) *gpuCopy = false;
        return m.r;
    }
    bool copy = false;
    const XsdkTexture* r = TextureLook(t, uv, &copy, copyChan);
    if (gpuCopy) *gpuCopy = copy;
    if (!copy && r != &g_white && g_frame == g_frame) m = TexMemo{t.data, td, fmtWh, g_frame, g_copyEpoch, g_texEvicted, copies, icon, r};
    else m.r = nullptr;
    return r;
}
const XsdkTexture* TextureLookImpl(const TexObj& t, float* uv, bool* gpuCopy, u32* copyChan) {
    if (!t.data || t.w == 0 || t.h == 0 || t.w > 1024 || t.h > 1024) return &g_white;
    if (const GpuCopy* g = FindGpuCopy(t.data)) {
        if (uv) { uv[0] = g->du; uv[1] = g->dv; uv[2] = g->u0; uv[3] = g->v0; }
        if (gpuCopy) *gpuCopy = true;
        if (copyChan) *copyChan = g->chan;
        return &g_copyPool[g->pool];
    }
    if (SyncCopies() && CopyPendingAt(t.data, Bytes(t))) ProcessPendingCopies();
    const TlutObj* tlut = !t.ci ? nullptr : t.tlut < 20 ? &s.tluts[t.tlut]
                        : t.tlut >= kBpTlut && t.tlut < kBpTlut + GX_MAX_TEXMAP ? &g_bpTlutFor[t.tlut - kBpTlut] : nullptr;
    const u32 icon = IconOf(t);
    const u64 key = (u64)(uintptr_t)t.data << 32 ^ (u64)t.fmt << 24 ^ (u64)t.w << 12 ^ t.h ^ (tlut ? (u64)(uintptr_t)tlut->data * 31 : 0) ^
                    (icon ? (u64)g_iconSig.load(std::memory_order_relaxed) * 0x9E3779B97F4A7C15ull : 0);
    auto it = g_texCache.find(key);
    if (it != g_texCache.end() && it->second.scale == 1 && t.w == 1024 && t.h == 1024) TakeUpgrade(key, it->second);   // an earlier build
    if (it != g_texCache.end() && it->second.lastFrame == g_frame) { ++g_tsplitN[0]; return &it->second.tex[it->second.cur]; }
    const u32 t0 = Ticks();
    ++g_tsplitN[1];
    const u32 quick = QuickHash(t.data, Bytes(t)) ^ (tlut && tlut->data ? QuickHash(tlut->data, tlut->n * 2u) : 0u);
    g_tsplit[0] += Ticks() - t0;
    // hash 0: patched where copies landed (below) and tracked since by those patches and the quick hash.
    bool dirtyHere = false;
    if (!g_dirty.empty() && !t.ci) {
        const u8* const base = static_cast<const u8*>(t.data);
        const u32 total = Bytes(t);
        for (const DirtyRect& d : g_dirty) dirtyHere |= d.dest >= base && d.dest < base + total;
    }
    const u32 tb0 = Ticks();
    const bool changed = it != g_texCache.end() && !it->second.blocks.empty() &&
                         !BlocksSame(it->second.blocks, static_cast<const u8*>(t.data));
    g_tsplit[1] += Ticks() - tb0;
    if (changed) { static u32 said; if (said++ < 40) xsdk_log_write("nsmbw360: gx: frame %u: the atlas at %p changed, decoded again", g_frame, t.data); }
    if (it != g_texCache.end() && it->second.quick == quick && !dirtyHere && !changed &&
        (it->second.hash == 0 || (g_frame - it->second.fullFrame < 32 && !CopyWrote(t.data, Bytes(t))))) {
        it->second.lastFrame = g_frame;
        g_perf.texture += Ticks() - t0;
        return &it->second.tex[it->second.cur];
    }
    // Changed only where copies landed: those rectangles, decoded into the texture drawn now (it may show a frame
    // early on a draw still in flight; that's all).
    static const bool noSmall = [] { FILE* f = std::fopen("game:\\zsmallcopy0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (!noSmall && !changed && it != g_texCache.end() && !g_dirty.empty() && !t.ci) {
        CachedTex& c = it->second;
        const u8* base = static_cast<const u8*>(t.data);
        const u32 total = Bytes(t);
        u32 bw, bh, bb;
        BlockOf(t.fmt, bw, bh, bb);
        const u32 rowBlocks = (t.w + bw - 1) / bw;
        bool any = false;
        for (size_t i = 0; i < g_dirty.size();) {
            const DirtyRect d = g_dirty[i];
            if (d.dest < base || d.dest >= base + total) { ++i; continue; }
            const u32 block = (u32)(d.dest - base) / bb;
            const u32 x0 = block % rowBlocks * bw, y0 = block / rowBlocks * bh;
            const u32 rw = std::min<u32>((d.w + bw - 1) / bw * bw, t.w - x0);
            volatile uint32_t* texels = c.tex[c.cur].texels;
            for (u32 by = 0; by < d.h && y0 + by < t.h; by += bh) {
                // One row of the rectangle's blocks, contiguous in memory: decoded as a texture of its own.
                TexObj row = t;
                row.data = base + ((y0 + by) / bh * rowBlocks + x0 / bw) * bb;
                row.w = (u16)rw;
                row.h = (u16)bh;
                for (u32 k = (u32)(static_cast<const u8*>(row.data) - base) / 32, e = k + rw / bw * bb / 32; k < e && k < c.blocks.size(); ++k) c.blocks[k] = 0;
                Decode(row, nullptr, g_decode);
                if (c.scale == 2) {
                    if (d.hi.size() == 64 * 64) continue;   // below
                    for (u32 y = 0; y < bh * 2 && (y0 + by) * 2 + y < t.h * 2u; ++y)
                        for (u32 x = 0; x < rw * 2; ++x) texels[TexIdx(c.tex[c.cur], x0 * 2 + x, (y0 + by) * 2 + y)] = g_decode[(size_t)(y / 2) * rw + x / 2];
                    continue;
                }
                for (u32 y = 0; y < bh && y0 + by + y < t.h; ++y)
                    for (u32 x = 0; x < rw; ++x) texels[TexIdx(c.tex[c.cur], x0 + x, y0 + by + y)] = g_decode[(size_t)y * rw + x];
            }
            if (c.scale == 2 && d.hi.size() == 64 * 64)
                for (u32 y = 0; y < 64 && y0 * 2 + y < t.h * 2u; ++y)
                    for (u32 x = 0; x < 64 && x0 * 2 + x < t.w * 2u; ++x) texels[TexIdx(c.tex[c.cur], x0 * 2 + x, y0 * 2 + y)] = d.hi[y * 64 + x];
            g_dirty.erase(g_dirty.begin() + i);
            any = true;
        }
        if (any) {
            xsdk_gpu_invalidate(c.tex[c.cur].address, c.tex[c.cur].size_bytes);
            c.hash = 0;   // not hashed: the next full check re-decodes it, whatever else changed
            c.quick = quick;
            c.lastFrame = g_frame;
            g_perf.texture += Ticks() - t0;
            return &c.tex[c.cur];
        }
    }
    const bool noSmallH = noSmall;
    const u32 tf0 = Ticks();
    u64 hash = Fnv(static_cast<const u8*>(t.data), Bytes(t));
    if (tlut && tlut->data) hash = Fnv(static_cast<const u8*>(tlut->data), tlut->n * 2u, hash);
    g_tsplit[2] += Ticks() - tf0; ++g_tsplitN[2];
    if (it != g_texCache.end() && it->second.hash == hash && !changed) {
        it->second.lastFrame = g_frame;
        it->second.quick = quick;
        it->second.fullFrame = g_frame;
        g_perf.texture += Ticks() - t0;
        return &it->second.tex[it->second.cur];
    }
    // Changed only where copies landed: those rectangles, decoded into the texture drawn now (it may show a frame
    // early on a draw still in flight; that's all).
    if (noSmallH && it != g_texCache.end() && !g_dirty.empty() && !t.ci) {
        CachedTex& c = it->second;
        const u8* base = static_cast<const u8*>(t.data);
        const u32 total = Bytes(t);
        u32 bw, bh, bb;
        BlockOf(t.fmt, bw, bh, bb);
        const u32 rowBlocks = (t.w + bw - 1) / bw;
        bool any = false;
        for (size_t i = 0; i < g_dirty.size();) {
            const DirtyRect d = g_dirty[i];
            if (d.dest < base || d.dest >= base + total) { ++i; continue; }
            const u32 block = (u32)(d.dest - base) / bb;
            const u32 x0 = block % rowBlocks * bw, y0 = block / rowBlocks * bh;
            const u32 rw = std::min<u32>((d.w + bw - 1) / bw * bw, t.w - x0);
            volatile uint32_t* texels = c.tex[c.cur].texels;
            for (u32 by = 0; by < d.h && y0 + by < t.h; by += bh) {
                // One row of the rectangle's blocks, contiguous in memory: decoded as a texture of its own.
                TexObj row = t;
                row.data = base + ((y0 + by) / bh * rowBlocks + x0 / bw) * bb;
                row.w = (u16)rw;
                row.h = (u16)bh;
                Decode(row, nullptr, g_decode);
                if (c.scale == 2) {
                    if (d.hi.size() == 64 * 64) continue;   // below
                    for (u32 y = 0; y < bh * 2 && (y0 + by) * 2 + y < t.h * 2u; ++y)
                        for (u32 x = 0; x < rw * 2; ++x) texels[TexIdx(c.tex[c.cur], x0 * 2 + x, (y0 + by) * 2 + y)] = g_decode[(size_t)(y / 2) * rw + x / 2];
                    continue;
                }
                for (u32 y = 0; y < bh && y0 + by + y < t.h; ++y)
                    for (u32 x = 0; x < rw; ++x) texels[TexIdx(c.tex[c.cur], x0 + x, y0 + by + y)] = g_decode[(size_t)y * rw + x];
            }
            if (c.scale == 2 && d.hi.size() == 64 * 64)
                for (u32 y = 0; y < 64 && y0 * 2 + y < t.h * 2u; ++y)
                    for (u32 x = 0; x < 64 && x0 * 2 + x < t.w * 2u; ++x) texels[TexIdx(c.tex[c.cur], x0 * 2 + x, y0 * 2 + y)] = d.hi[y * 64 + x];
            g_dirty.erase(g_dirty.begin() + i);
            any = true;
        }
        if (any) {
            xsdk_gpu_invalidate(c.tex[c.cur].address, c.tex[c.cur].size_bytes);
            c.hash = hash;
            c.lastFrame = g_frame;
            g_perf.texture += Ticks() - t0;
            return &c.tex[c.cur];
        }
    }
    static const bool noHi = [] { FILE* f = std::fopen("game:/zhitiles0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    const bool hiWanted = !icon && !noHi && g_haveSmallCopy && t.w == 1024 && t.h == 1024 && t.fmt == GX_TF_RGB5A3;
    // not doubled yet (or never), and asked in the background: as it is now.
    const bool hiLater = hiWanted && HiAsyncOn() && (it == g_texCache.end() || it->second.scale != 2);
    const u32 scale = icon || (hiWanted && !hiLater) ? 2 : 1;
    const u32 slot = scale == 2 && !icon ? 0 : g_frame % 3;   // the doubled atlas (16 MB) once, not three times
    const u32 tm0 = Ticks();   // where a new texture's time goes
    if (it == g_texCache.end() || !it->second.made[slot]) EvictTextures((u64)t.w * t.h * 4 * scale * scale + 8192, key);   // keeps `it` valid: key stays
    if (it == g_texCache.end()) it = g_texCache.emplace(key, CachedTex{}).first;
    CachedTex& c = it->second;
    const bool wasMade = c.made[slot];
    if (!c.made[slot]) {
        if (!NT_SUCCESS(xsdk_texture_create(&c.tex[slot], XSDK_FORMAT_A8R8G8B8, t.w * scale, t.h * scale, 1, TexTiledOn()))) {
            // Out of GPU memory: everything not drawn this frame goes, then once more.
            EvictTextures(~0ull, key);
            if (!NT_SUCCESS(xsdk_texture_create(&c.tex[slot], XSDK_FORMAT_A8R8G8B8, t.w * scale, t.h * scale, 1, TexTiledOn()))) return &g_white;
        }
        g_texBytes += c.tex[slot].size_bytes;
        c.made[slot] = true;
        g_texMadeAll.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 tm1 = Ticks();
    if (wasMade && ((c.uploadFrame[slot] == g_frame && c.lastFrame == g_frame) || (scale == 2 && !icon))) {
        xsdk_gpu_wait(xsdk_gpu_fence(), 100);   // changed twice in a frame: this frame's draws may still read it
        ++g_perf.stalls;
    }
    const u32 tm2 = Ticks();
    DecodeFast(t, tlut, g_decode);
    const u32 tm3 = Ticks();
    if (scale == 2) UploadDoubled(c.tex[slot], t.w, t.h, icon);
    else xsdk_texture_upload(&c.tex[slot], 0, g_decode.data(), t.w * 4u);
    {
        const u32 tm4 = Ticks(), f = t.fmt & 15;
        g_texT.make += tm1 - tm0; g_texT.wait += tm2 - tm1; g_texT.dec[f] += tm3 - tm2; g_texT.up += tm4 - tm3;
        ++g_texT.n[f]; g_texT.px[f] += (u64)t.w * t.h;
    }
    c.scale = scale;
    xsdk_gpu_invalidate(c.tex[slot].address, c.tex[slot].size_bytes);
    c.cur = slot;
    c.uploadFrame[slot] = g_frame;
    c.hash = hash;
    c.lastFrame = g_frame;
    c.quick = quick;
    c.fullFrame = g_frame;
    if (t.w == 1024 && !t.ci && t.h >= 128) {   // a tileset's: 64 KB of hashes for its 512 KB
        const u32 n = Bytes(t) / 32;
        c.blocks.resize(n);
        for (u32 k = 0; k < n; ++k) c.blocks[k] = BlockHash(static_cast<const u8*>(t.data) + k * 32);
    }
    ++g_perf.uploads; g_uploadsAll.fetch_add(1, std::memory_order_relaxed);
    if (hiLater) StartUpgrade(key, c.hash, g_decode, t.w, t.h);   // an earlier build
    g_perf.texture += Ticks() - t0;
    return &c.tex[slot];
}
// the console's memory ran out here after 15 min of play (std::bad_alloc in a new texture, the title closed).
// Out of memory now frees every texture not drawn this frame and the decode scratch, then tries once more; a texture
// that still doesn't fit is drawn white for a frame instead of ending the game.
const XsdkTexture* TextureLook(const TexObj& t, float* uv, bool* gpuCopy, u32* copyChan) {
    try {
        return TextureLookImpl(t, uv, gpuCopy, copyChan);
    } catch (const std::bad_alloc&) {
        static u32 said;
        if (said++ < 20) xsdk_log_write("nsmbw360: gx: out of memory making a texture (%ux%u, cache %u MB, free %u KB): freeing textures",
                                        (unsigned)t.w, (unsigned)t.h, (unsigned)(g_texBytes >> 20), XenonFreeKB());
        g_decode.clear(); g_decode.shrink_to_fit();
        XnIoShed(16u << 20);
        EvictTextures(~0ull, 0);
        try {
            return TextureLookImpl(t, uv, gpuCopy, copyChan);
        } catch (const std::bad_alloc&) {
            return &g_white;
        }
    }
}

// ---- vertices ----------------------------------------------------------------------------------------------------
// texMtx: a vertex's own TEXn matrix index (TEXnMTXIDX), 0xFF none.
struct Vtx { float pos[3]; float nrm[3]; float clr[4]; float uv[8][2]; u32 pnMtx; u8 texMtx[8]; bool hasClr; };
std::vector<Vtx> g_verts;
// A display list's vertices in gx.vert's layout (kVertexFloats words each), integer components as the bits of
// 1.5 * 2^23 + value, which the shader turns into floats with RawFmt's magic numbers and scales: DecodeVerts writes these
// instead of g_verts. Word 11 (the normal's w) holds the position matrix index; g_rawTexMtx the TEXnMTXIDX bytes.
struct RawFmt { float pos[4]; float clrM[4], clrS[4]; float nrm[4]; float uvM[8], uvS[8]; bool hasClr, texMtxIdx, tex47; u32 texMtxMask; };
std::vector<u32> g_raw;
std::vector<u32> g_rawTexMtx;
// Draws of a display list merged into one AddDraw: their triangle lists over g_raw, in order (RunCommands).
std::vector<u32> g_pendIdx;
bool g_usePend = false;
void AppendPrimIdx(std::vector<u32>& idx, u32 prim, u32 b, u32 n) {
    const u32 tris = prim == GX_QUADS ? n / 4 * 2 : prim == GX_TRIANGLES ? n / 3 :
                     (prim == GX_TRIANGLESTRIP || prim == GX_TRIANGLEFAN) && n > 2 ? n - 2 : 0;
    if (!tris) return;
    const size_t at = idx.size(), need = at + (size_t)tris * 3;
    if (need > idx.capacity()) idx.reserve(need * 2);
    idx.resize(need);
    u32* q = idx.data() + at;
    switch (prim) {
    case GX_QUADS:
        for (u32 i = 0; i + 3 < n; i += 4, q += 6) { const u32 v = b + i; q[0] = v; q[1] = v + 1; q[2] = v + 2; q[3] = v; q[4] = v + 2; q[5] = v + 3; }
        break;
    case GX_TRIANGLES:
        for (u32 i = 0; i + 2 < n; i += 3, q += 3) { const u32 v = b + i; q[0] = v; q[1] = v + 1; q[2] = v + 2; }
        break;
    case GX_TRIANGLESTRIP:
        for (u32 i = 0; i + 2 < n; ++i, q += 3) { const u32 v = b + i, odd = i & 1; q[0] = v + odd; q[1] = v + 1 - odd; q[2] = v + 2; }
        break;
    default:
        for (u32 i = 1; i + 1 < n; ++i, q += 3) { q[0] = b; q[1] = b + i; q[2] = b + i + 1; }
        break;
    }
}
u32 g_rawN = 0;
RawFmt g_rawFmt;
u32 g_vtxGen = 0;
Vtx g_cur;
bool g_curOpen = false;
u32 g_prim = GX_TRIANGLES, g_vfmt = 0, g_tcIndex = 0;

void ResetVertex() {
    g_cur = Vtx{};
    g_cur.clr[0] = g_cur.clr[1] = g_cur.clr[2] = g_cur.clr[3] = 1.f;
    g_cur.pnMtx = s.currentMtx;
    std::fill(std::begin(g_cur.texMtx), std::end(g_cur.texMtx), (u8)0xFF);
    g_tcIndex = 0;
}
void Commit() { if (g_curOpen) { g_verts.push_back(g_cur); g_curOpen = false; } }
void StartVertex() { Commit(); ResetVertex(); g_curOpen = true; }

float Scale(u8 frac) { static const struct Tab { float v[32]; Tab() { for (int i = 0; i < 32; ++i) v[i] = 1.0f / float(1u << i); } } tab; return tab.v[frac & 31]; }

// One component of a direct or array attribute.
float ReadComp(const u8*& p, u8 type, u8 frac) {
    float v = 0;
    switch (type) {
    case GX_U8: v = *p; p += 1; break;
    case GX_S8: v = (s8)*p; p += 1; break;
    case GX_U16: v = Be16(p); p += 2; break;
    case GX_S16: v = (s16)Be16(p); p += 2; break;
    default: { std::memcpy(&v, p, 4); p += 4; return v; }   // big-endian like the host
    }
    return v * Scale(frac);
}

void ReadColor(const u8*& p, u8 type, float out[4]) {
    switch (type) {
    case GX_RGB565: { const u16 v = Be16(p); p += 2; out[0] = (v >> 11) / 31.f; out[1] = ((v >> 5) & 63) / 63.f; out[2] = (v & 31) / 31.f; out[3] = 1; break; }
    case GX_RGB8: out[0] = p[0] * (1.f / 255.f); out[1] = p[1] * (1.f / 255.f); out[2] = p[2] * (1.f / 255.f); out[3] = 1; p += 3; break;
    case GX_RGBX8: out[0] = p[0] * (1.f / 255.f); out[1] = p[1] * (1.f / 255.f); out[2] = p[2] * (1.f / 255.f); out[3] = 1; p += 4; break;
    case GX_RGBA4: { const u16 v = Be16(p); p += 2; out[0] = (v >> 12) / 15.f; out[1] = ((v >> 8) & 15) / 15.f; out[2] = ((v >> 4) & 15) / 15.f; out[3] = (v & 15) / 15.f; break; }
    case GX_RGBA6: { const u32 v = (u32)p[0] << 16 | p[1] << 8 | p[2]; p += 3; out[0] = (v >> 18) / 63.f; out[1] = ((v >> 12) & 63) / 63.f; out[2] = ((v >> 6) & 63) / 63.f; out[3] = (v & 63) / 63.f; break; }
    default: out[0] = p[0] * (1.f / 255.f); out[1] = p[1] * (1.f / 255.f); out[2] = p[2] * (1.f / 255.f); out[3] = p[3] * (1.f / 255.f); p += 4; break;
    }
}

u32 CompBytes(u8 type) { return type == GX_U8 || type == GX_S8 ? 1 : type == GX_F32 ? 4 : 2; }

// The vertex layout of a (format, descriptor) pair as a short list of the attributes present, rebuilt only when a
// descriptor or format changes (g_vtxGen): a vertex is then decoded without scanning all 26 attributes.
constexpr u32 kMagicBits = 0x4B400000u;
constexpr float kMagic = 12582912.f;
__attribute__((always_inline)) inline u32 RawComp(const u8*& p, u8 type) {
    switch (type) {
    case GX_U8: { const u32 v = *p; p += 1; return kMagicBits + v; }
    case GX_S8: { const s32 v = (s8)*p; p += 1; return kMagicBits + (u32)v; }
    case GX_U16: { const u32 v = Be16(p); p += 2; return kMagicBits + v; }
    case GX_S16: { const s32 v = (s16)Be16(p); p += 2; return kMagicBits + (u32)v; }
    default: { u32 u; std::memcpy(&u, p, 4); p += 4; return u; }   // F32, already big-endian like the host
    }
}
// A colour's channels as integers and their scale.
__attribute__((always_inline)) inline void RawColor(const u8*& p, u8 type, u32* out) {
    switch (type) {
    case GX_RGB565: { const u32 v = Be16(p); p += 2; out[0] = kMagicBits + (v >> 11); out[1] = kMagicBits + ((v >> 5) & 63); out[2] = kMagicBits + (v & 31); out[3] = kMagicBits + 1; break; }
    case GX_RGB8: out[0] = kMagicBits + p[0]; out[1] = kMagicBits + p[1]; out[2] = kMagicBits + p[2]; out[3] = kMagicBits + 255; p += 3; break;
    case GX_RGBX8: out[0] = kMagicBits + p[0]; out[1] = kMagicBits + p[1]; out[2] = kMagicBits + p[2]; out[3] = kMagicBits + 255; p += 4; break;
    case GX_RGBA4: { const u32 v = Be16(p); p += 2; out[0] = kMagicBits + (v >> 12); out[1] = kMagicBits + ((v >> 8) & 15); out[2] = kMagicBits + ((v >> 4) & 15); out[3] = kMagicBits + (v & 15); break; }
    case GX_RGBA6: { const u32 v = (u32)p[0] << 16 | p[1] << 8 | p[2]; p += 3; out[0] = kMagicBits + (v >> 18); out[1] = kMagicBits + ((v >> 12) & 63); out[2] = kMagicBits + ((v >> 6) & 63); out[3] = kMagicBits + (v & 63); break; }
    default: out[0] = kMagicBits + p[0]; out[1] = kMagicBits + p[1]; out[2] = kMagicBits + p[2]; out[3] = kMagicBits + p[3]; p += 4; break;
    }
}
inline const float* ColorScales(u8 type) {
    static const float k565[4] = {1.f / 31, 1.f / 63, 1.f / 31, 1.f}, k8[4] = {1.f / 255, 1.f / 255, 1.f / 255, 1.f / 255},
                       k4[4] = {1.f / 15, 1.f / 15, 1.f / 15, 1.f / 15}, k6[4] = {1.f / 63, 1.f / 63, 1.f / 63, 1.f / 63};
    return type == GX_RGB565 ? k565 : type == GX_RGBA4 ? k4 : type == GX_RGBA6 ? k6 : k8;
}

struct VtxStep { u8 attr, indexed, wide, cnt, type, frac; u8 off; };
struct RawFmt;
struct VtxPlan { u32 gen = ~0u; u32 steps = 0; VtxStep step[26]; RawFmt* rf = nullptr; u32 stride = 0; };
VtxPlan g_plans[8];

const VtxPlan& PlanFor(u32 fmt) {
    VtxPlan& pl = g_plans[fmt & 7];
    if (pl.gen == g_vtxGen) return pl;
    pl.gen = g_vtxGen; pl.steps = 0;
    for (u32 a = GX_VA_PNMTXIDX; a <= GX_VA_TEX7; ++a) {
        const GXAttrType d = s.desc[a];
        if (d == GX_NONE) continue;
        const AttrFmt& f = s.fmt[fmt & 7][a];
        VtxStep& st = pl.step[pl.steps++];
        st.attr = (u8)a; st.indexed = d == GX_INDEX8 || d == GX_INDEX16; st.wide = d == GX_INDEX16;
        st.cnt = f.cnt; st.type = f.type; st.frac = f.frac;
    }
    // Each step's offset in a vertex of the stream and the vertex's size there, for DecodeVerts' prefetch.
    pl.stride = 0;
    for (u32 k = 0; k < pl.steps; ++k) {
        VtxStep& st = pl.step[k];
        st.off = (u8)std::min<u32>(pl.stride, 255);
        u32 b;
        if (st.indexed) b = st.wide ? 2 : 1;
        else if (st.attr <= GX_VA_TEX7MTXIDX) b = 1;
        else if (st.attr == GX_VA_POS) b = (st.cnt == GX_POS_XY ? 2 : 3) * CompBytes(st.type);
        else if (st.attr == GX_VA_NRM) b = (st.cnt == GX_NRM_NBT || st.cnt == GX_NRM_NBT3 ? 9 : 3) * CompBytes(st.type);
        else if (st.attr == GX_VA_CLR0 || st.attr == GX_VA_CLR1)
            b = st.type == GX_RGB565 || st.type == GX_RGBA4 ? 2 : st.type == GX_RGB8 || st.type == GX_RGBA6 ? 3 : 4;
        else b = (st.cnt == GX_TEX_S ? 1 : 2) * CompBytes(st.type);
        pl.stride += b;
    }
    // What the shader does to each raw component (DecodeVerts).
    static RawFmt rfs[8];
    RawFmt& rf = rfs[fmt & 7];
    pl.rf = &rf;
    rf = RawFmt{};
    rf.pos[1] = 1.f;
    rf.nrm[1] = 1.f;
    for (int c = 0; c < 4; ++c) rf.clrS[c] = 1.f;
    for (u32 k = 0; k < pl.steps; ++k) {
        const VtxStep& st = pl.step[k];
        const bool f32 = st.type == GX_F32;
        if (st.attr == GX_VA_POS) { rf.pos[0] = f32 ? 0.f : kMagic; rf.pos[1] = f32 ? 1.f : Scale(st.frac); }
        else if (st.attr == GX_VA_NRM) { rf.nrm[0] = f32 ? 0.f : kMagic; rf.nrm[1] = f32 ? 1.f : st.type == GX_S8 || st.type == GX_U8 ? 1.f / 64 : 1.f / 16384; }
        else if (st.attr == GX_VA_CLR0) { rf.hasClr = true; const float* sc = ColorScales(st.type); for (int c = 0; c < 4; ++c) { rf.clrM[c] = kMagic; rf.clrS[c] = sc[c]; } }
        else if (st.attr >= GX_VA_TEX0MTXIDX && st.attr <= GX_VA_TEX7MTXIDX) { rf.texMtxIdx = true; rf.texMtxMask |= 1u << (st.attr - GX_VA_TEX0MTXIDX); }
        else if (st.attr >= GX_VA_TEX0 && st.attr <= GX_VA_TEX7) {
            const u32 n = st.attr - GX_VA_TEX0;
            if (n >= 4) { rf.tex47 = true; continue; }
            rf.uvM[2 * n] = rf.uvM[2 * n + 1] = f32 ? 0.f : kMagic;
            rf.uvS[2 * n] = rf.uvS[2 * n + 1] = f32 ? 1.f : Scale(st.frac);
        }
    }
    return pl;
}

// One component of type T (GX_U8 0, S8 1, U16 2, S16 3, F32 4) as DecodeVerts keeps it.
template <u32 T> inline u32 RawC(const u8* q) {
    if constexpr (T == 0) return kMagicBits + q[0];
    else if constexpr (T == 1) return kMagicBits + (u32)(s32)(s8)q[0];
    else if constexpr (T == 2) return kMagicBits + Be16(q);
    else if constexpr (T == 3) return kMagicBits + (u32)(s32)(s16)Be16(q);
    else { u32 u; std::memcpy(&u, q, 4); return u; }
}
// One attribute of `n` vertices: its `nc` components into slot `slot` of each, direct or through its array.
template <u32 T>
void ColComps(u32* __restrict w0, u32 n, const u8* p, u32 vs, u32 off, bool indexed, bool wide, const u8* base, u32 stride, u32 slot, u32 nc) {
    constexpr u32 cb = T <= 1 ? 1 : T >= 4 ? 4 : 2;
    for (u32 i = 0; i < n; ++i) {
        const u8* const ip = p + i * vs + off;
        const u8* q = ip;
        if (indexed) {
            q = base + (wide ? Be16(ip) : *ip) * stride;
            if (i + 6 < n) { const u8* jp = ip + 6 * vs; __builtin_prefetch(base + (wide ? Be16(jp) : *jp) * stride); }
        }
        u32* const w = w0 + (size_t)i * kVertexFloats + slot;
        w[0] = RawC<T>(q);
        if (nc > 1) w[1] = RawC<T>(q + cb);
        if (nc > 2) w[2] = RawC<T>(q + 2 * cb);
    }
}
template <u32 T>
void ColColor(u32* __restrict w0, u32 n, const u8* p, u32 vs, u32 off, bool indexed, bool wide, const u8* base, u32 stride) {
    for (u32 i = 0; i < n; ++i) {
        const u8* const ip = p + i * vs + off;
        const u8* q = ip;
        if (indexed) {
            q = base + (wide ? Be16(ip) : *ip) * stride;
            if (i + 6 < n) { const u8* jp = ip + 6 * vs; __builtin_prefetch(base + (wide ? Be16(jp) : *jp) * stride); }
        }
        RawColor(q, (u8)T, w0 + (size_t)i * kVertexFloats + 4);
    }
}
void ColStep(u32* w0, u32 n, const u8* p, u32 vs, const VtxStep& st, u32 slot, u32 nc) {
    const Array& ar = s.arrays[st.attr];
    const bool ix = st.indexed, wd = st.wide;
    switch (st.type) {
    case 0: ColComps<0>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride, slot, nc); break;
    case 1: ColComps<1>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride, slot, nc); break;
    case 2: ColComps<2>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride, slot, nc); break;
    case 3: ColComps<3>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride, slot, nc); break;
    default: ColComps<4>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride, slot, nc); break;
    }
}
void ColColorStep(u32* w0, u32 n, const u8* p, u32 vs, const VtxStep& st) {
    const Array& ar = s.arrays[st.attr];
    const bool ix = st.indexed, wd = st.wide;
    switch (st.type) {
    case GX_RGB565: ColColor<GX_RGB565>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride); break;
    case GX_RGB8: ColColor<GX_RGB8>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride); break;
    case GX_RGBX8: ColColor<GX_RGBX8>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride); break;
    case GX_RGBA4: ColColor<GX_RGBA4>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride); break;
    case GX_RGBA6: ColColor<GX_RGBA6>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride); break;
    default: ColColor<GX_RGBA8>(w0, n, p, vs, st.off, ix, wd, ar.data, ar.stride); break;
    }
}
// DecodeVerts' fast path: the vertex layout has a fixed size (pl.stride), so attribute k of vertex i is at
// p + i * stride + off; false for what it doesn't cover (then the loop below).
bool DecodeCols(const u8*& p, const u8* end, u32 count, const VtxPlan& pl, const RawFmt& rf, u32 posDef, u32 nrmDef, u32 clrDef) {
    const u32 vs = pl.stride;
    if (!vs || vs > 255) return false;
    for (u32 k = 0; k < pl.steps; ++k)
        if (pl.step[k].indexed && pl.step[k].attr <= GX_VA_TEX7MTXIDX) return false;
    const u32 n = std::min<u32>(count, (u32)((end - p) / vs));
    // The next primitive of the list, if it is one in this layout: its first vertices' array entries now, so they are
    // in the cache when its decode starts (the in-loop prefetch only reaches 6 vertices ahead within one draw, and most
    // of a list's draws are a handful of vertices).
    {
        const u8* nx = p + (size_t)n * vs;
        if (nx + 3 <= end && *nx >= 0x80 && *nx <= 0xBF && (u32)(*nx & 7) == g_vfmt) {
            const u32 m = std::min<u32>(Be16(nx + 1), 8);
            const u8* v2 = nx + 3;
            if (v2 + (size_t)m * vs <= end)
                for (u32 k = 0; k < pl.steps; ++k) {
                    const VtxStep& st = pl.step[k];
                    if (!st.indexed || st.attr <= GX_VA_TEX7MTXIDX) continue;
                    const Array& ar = s.arrays[st.attr];
                    if (!ar.data) continue;
                    for (u32 i = 0; i < m; ++i) {
                        const u8* ip = v2 + (size_t)i * vs + st.off;
                        __builtin_prefetch(ar.data + (st.wide ? Be16(ip) : *ip) * ar.stride);
                    }
                }
        }
        __builtin_prefetch(nx + 256);
    }
    u32* const w0 = &g_raw[(size_t)g_rawN * kVertexFloats];
    alignas(8) u32 proto[20];
    proto[0] = proto[1] = proto[2] = posDef; proto[3] = 0x3F800000u;
    proto[4] = proto[5] = proto[6] = proto[7] = clrDef;
    proto[8] = proto[9] = proto[10] = nrmDef; proto[11] = s.currentMtx;
    for (int j = 0; j < 8; ++j) proto[12 + j] = rf.uvM[j] != 0.f ? kMagicBits : 0u;
    {   // the prototype into each vertex as ten 64-bit stores (std::memcpy here was a call to the SDK's memcpy a vertex)
        const u64* const ps = reinterpret_cast<const u64*>(proto);
        const u64 p0 = ps[0], p1 = ps[1], p2 = ps[2], p3 = ps[3], p4 = ps[4], p5 = ps[5], p6 = ps[6], p7 = ps[7], p8 = ps[8], p9 = ps[9];
        for (u32 i = 0; i < n; ++i) {
            volatile u64* const d = reinterpret_cast<volatile u64*>(w0 + (size_t)i * kVertexFloats);   // volatile: kept as stores, not a memcpy call
            d[0] = p0; d[1] = p1; d[2] = p2; d[3] = p3; d[4] = p4; d[5] = p5; d[6] = p6; d[7] = p7; d[8] = p8; d[9] = p9;
        }
    }
    u32* const tm = rf.texMtxIdx ? &g_rawTexMtx[g_rawN] : nullptr;
    if (tm) for (u32 i = 0; i < n; ++i) tm[i] = 0xFFFFFFFFu;
    for (u32 k = 0; k < pl.steps; ++k) {
        const VtxStep& st = pl.step[k];
        const u32 a = st.attr;
        if (st.indexed && !s.arrays[a].data) continue;
        if (a == GX_VA_PNMTXIDX) { for (u32 i = 0; i < n; ++i) w0[(size_t)i * kVertexFloats + 11] = p[i * vs + st.off]; }
        else if (a <= GX_VA_TEX7MTXIDX) {
            const u32 sh = (a - GX_VA_TEX0MTXIDX) * 8;
            if (tm && sh < 32) for (u32 i = 0; i < n; ++i) tm[i] = (tm[i] & ~(0xFFu << sh)) | (u32)p[i * vs + st.off] << sh;
        }
        else if (a == GX_VA_POS) ColStep(w0, n, p, vs, st, 0, st.cnt == GX_POS_XY ? 2 : 3);
        else if (a == GX_VA_NRM) ColStep(w0, n, p, vs, st, 8, 3);
        else if (a == GX_VA_CLR0) ColColorStep(w0, n, p, vs, st);
        else if (a == GX_VA_CLR1) {}
        else { const u32 tn = a - GX_VA_TEX0; if (tn < 4) ColStep(w0, n, p, vs, st, 12 + 2 * tn, st.cnt == GX_TEX_S ? 1 : 2); }
    }
    // Each vertex's position matrix as its palette entry, looked up again only when the index changes.
    u32 lastPn = ~0u, bits = 0;
    for (u32 i = 0; i < n; ++i) {
        u32* const w = w0 + (size_t)i * kVertexFloats;
        const u32 pn = w[11];
        if (pn != lastPn) { lastPn = pn; bits = PalBits(pn); }
        w[11] = bits;
    }
    g_rawN += n;
    p += (size_t)n * vs;
    return true;
}

// Whether a draw with per-vertex texture matrices goes to the GPU (gxt.vert): decided at its first vertex, from state
// that any change of ends the pending draws.
bool g_texGpu = false;
bool TexMtxGpuOk(const RawFmt& rf);
// The decoded vertices' texture matrices (g_rawTexMtx) as palette entries, in position.w.
void TexEntries(u32 from, u32 n) {
    const u32 mask = g_rawFmt.texMtxMask;
    u32 last = 0, bits = 0;
    bool any = false;
    for (u32 i = from; i < from + n; ++i) {
        const u32 tm = g_rawTexMtx[i];
        if (!any || tm != last) {
            any = true;
            last = tm;
            bits = 0x4B000000u;
            for (u32 c = 0; c < 4; ++c) if (mask >> c & 1) bits |= (PalFor(tm >> (8 * c) & 0x3F) & 63) << (6 * (c % 3));
        }
        g_raw[(size_t)i * kVertexFloats + 3] = bits;
    }
}

const u8* DecodeVertsRaw(const u8* p, const u8* end, u32 count, u32 fmt);
const u8* DecodeVerts(const u8* p, const u8* end, u32 count, u32 fmt) {
    const RawFmt& rf = *PlanFor(fmt).rf;
    const u32 from = g_rawN;
    if (from == 0) g_texGpu = rf.texMtxIdx && TexMtxGpuOk(rf);
    p = DecodeVertsRaw(p, end, count, fmt);
    if (g_texGpu) TexEntries(from, g_rawN - from);
    return p;
}

// `count` raw vertices in the FIFO's layout, straight into g_verts. Two passes: the first only moves integers (the
// components as the bits of 1.5 * 2^23 + value, a float's own bits copied as they are), the second turns them into
// floats; on the Xenon a value stored from an integer register and loaded straight back into a float one stalls the
// pipeline (load-hit-store), and the first pass leaves the stores long done before the second reads them.
const u8* DecodeVertsRaw(const u8* p, const u8* end, u32 count, u32 fmt) {
    const VtxPlan& pl = PlanFor(fmt);
    const RawFmt& rf = *pl.rf;
    {   // copied only when the layout or its plan changed (most draws repeat it)
        static const RawFmt* lastRf = nullptr;
        static u32 lastGen = ~0u;
        if (&rf != lastRf || pl.gen != lastGen || g_rawN == 0) { g_rawFmt = rf; lastRf = &rf; lastGen = pl.gen; }
    }
    {   // only grows: a resize down and up again zero-filled it each draw
        const size_t need = (size_t)(g_rawN + count) * kVertexFloats;
        if (g_raw.size() < need) g_raw.resize(need + need / 2);
        if (rf.texMtxIdx && g_rawTexMtx.size() < g_rawN + count) g_rawTexMtx.resize((g_rawN + count) * 3 / 2 + 16);
    }
    const u32 posDef = rf.pos[0] != 0.f ? kMagicBits : 0u, nrmDef = rf.nrm[0] != 0.f ? kMagicBits : 0u;
    const u32 clrDef = rf.hasClr ? kMagicBits : 0x3F800000u;
    static const bool oldDec = [] { FILE* f = std::fopen("game:\\zolddec.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (!oldDec && DecodeCols(p, end, count, pl, rf, posDef, nrmDef, clrDef)) return p;
    u32 n = 0;
    const u32 vs = pl.stride;
    for (; n < count && p < end; ++n) {
        // The array entries 4 vertices ahead, while this one decodes.
        if (vs && p + 5 * vs <= end) {
            const u8* ahead = p + 4 * vs;
            for (u32 k = 0; k < pl.steps; ++k) {
                const VtxStep& st = pl.step[k];
                if (!st.indexed || !s.arrays[st.attr].data) continue;
                const u8* ip = ahead + st.off;
                const u32 idx = st.wide ? Be16(ip) : *ip;
                __builtin_prefetch(s.arrays[st.attr].data + idx * s.arrays[st.attr].stride);
            }
        }
        u32* w = &g_raw[(size_t)(g_rawN + n) * kVertexFloats];
        w[0] = w[1] = w[2] = posDef; w[3] = 0x3F800000u;
        w[4] = w[5] = w[6] = w[7] = clrDef;
        w[8] = w[9] = w[10] = nrmDef;
        for (int j = 12; j < 20; ++j) w[j] = rf.uvM[j - 12] != 0.f ? kMagicBits : 0u;
        u32 pn = s.currentMtx, texMtx = 0xFFFFFFFFu;
        for (u32 k = 0; k < pl.steps; ++k) {
            const VtxStep& st = pl.step[k];
            const u32 a = st.attr;
            const u8* src = p;
            if (st.indexed) {
                const u32 idx = st.wide ? Be16(p) : *p;
                p += st.wide ? 2 : 1;
                if (!s.arrays[a].data) continue;
                src = s.arrays[a].data + idx * s.arrays[a].stride;
            }
            const u8* q = src;
            if (a == GX_VA_PNMTXIDX) { pn = *q++; }
            else if (a <= GX_VA_TEX7MTXIDX) { const u32 sh = (a - GX_VA_TEX0MTXIDX) * 8; if (sh < 32) texMtx = (texMtx & ~(0xFFu << sh)) | (u32)*q << sh; ++q; }
            else if (a == GX_VA_POS) {
                w[0] = RawComp(q, st.type); w[1] = RawComp(q, st.type);
                if (st.cnt != GX_POS_XY) w[2] = RawComp(q, st.type);
            } else if (a == GX_VA_NRM) {
                w[8] = RawComp(q, st.type); w[9] = RawComp(q, st.type); w[10] = RawComp(q, st.type);
                if (st.cnt == GX_NRM_NBT || st.cnt == GX_NRM_NBT3) q += 6 * CompBytes(st.type);
            } else if (a == GX_VA_CLR0) { RawColor(q, st.type, w + 4); }
            else if (a == GX_VA_CLR1) { u32 dummy[4]; RawColor(q, st.type, dummy); }
            else {
                const u32 tn = a - GX_VA_TEX0;
                u32 u = RawComp(q, st.type), v = st.cnt == GX_TEX_S ? w[13 + 2 * (tn & 3)] : RawComp(q, st.type);
                if (tn < 4) { w[12 + 2 * tn] = u; w[13 + 2 * tn] = v; }
            }
            if (!st.indexed) p = q;
        }
        w[11] = PalBits(pn);
        if (rf.texMtxIdx) g_rawTexMtx[g_rawN + n] = texMtx;
    }
    g_rawN += n;
    return p;
}

// The raw vertices as g_verts, for a draw the CPU transforms (per-vertex texture matrices): floats the slow way.
void RawToVtx() {
    const RawFmt& rf = g_rawFmt;
    g_verts.resize(g_rawN);
    for (u32 i = 0; i < g_rawN; ++i) {
        const u32* w = &g_raw[(size_t)i * kVertexFloats];
        Vtx& v = g_verts[i];
        auto f = [&](int j) { float x; std::memcpy(&x, &w[j], 4); return x; };
        for (int c = 0; c < 3; ++c) v.pos[c] = (f(c) - rf.pos[0]) * rf.pos[1];
        for (int c = 0; c < 4; ++c) v.clr[c] = (f(4 + c) - rf.clrM[c]) * rf.clrS[c];
        for (int c = 0; c < 3; ++c) v.nrm[c] = (f(8 + c) - rf.nrm[0]) * rf.nrm[1];
        for (int c = 0; c < 8; ++c) v.uv[c / 2][c % 2] = (f(12 + c) - rf.uvM[c]) * rf.uvS[c];
        for (int c = 4; c < 8; ++c) v.uv[c][0] = v.uv[c][1] = 0.f;
        { float e; std::memcpy(&e, &w[11], 4); v.pnMtx = 0x80000000u | ((u32)(e + 0.5f) & 63); }
        const u32 tm = rf.texMtxIdx ? g_rawTexMtx[i] : 0xFFFFFFFFu;
        for (int c = 0; c < 8; ++c) v.texMtx[c] = c < 4 ? (u8)(tm >> (8 * c)) : (u8)0xFF;
        v.hasClr = rf.hasClr;
    }
    g_rawN = 0;
}

// A raw vertex in the FIFO's layout, in the order GX sends the attributes.
const u8* DecodeRaw(const u8* p, u32 fmt) {
    StartVertex();
    for (u32 a = GX_VA_PNMTXIDX; a <= GX_VA_TEX7; ++a) {
        const GXAttrType d = s.desc[a];
        if (d == GX_NONE) continue;
        const AttrFmt& f = s.fmt[fmt][a];
        const u8* src = p;
        if (d == GX_INDEX8 || d == GX_INDEX16) {
            const u32 idx = d == GX_INDEX8 ? *p : Be16(p);
            p += d == GX_INDEX8 ? 1 : 2;
            if (!s.arrays[a].data) continue;
            src = s.arrays[a].data + idx * s.arrays[a].stride;
        }
        const u8* q = src;
        if (a == GX_VA_PNMTXIDX) { g_cur.pnMtx = *q++; }
        else if (a <= GX_VA_TEX7MTXIDX) { g_cur.texMtx[a - GX_VA_TEX0MTXIDX] = *q++; }
        else if (a == GX_VA_POS) {
            const int n = f.cnt == GX_POS_XY ? 2 : 3;
            for (int i = 0; i < n; ++i) g_cur.pos[i] = ReadComp(q, f.type, f.frac);
        } else if (a == GX_VA_NRM) {
            // Normals have fixed fractions (s8 6 bits, s16 14), whatever the format says.
            const u8 frac = f.type == GX_S8 || f.type == GX_U8 ? 6 : f.type == GX_F32 ? 0 : 14;
            for (int i = 0; i < 3; ++i) g_cur.nrm[i] = ReadComp(q, f.type, frac);
            if (f.cnt == GX_NRM_NBT || f.cnt == GX_NRM_NBT3) q += 6 * CompBytes(f.type);
        } else if (a == GX_VA_CLR0) { ReadColor(q, f.type, g_cur.clr); g_cur.hasClr = true; }
        else if (a == GX_VA_CLR1) { float dummy[4]; ReadColor(q, f.type, dummy); }
        else {
            const int n = f.cnt == GX_TEX_S ? 1 : 2;
            float uv[2] = {0, 0};
            for (int i = 0; i < n; ++i) uv[i] = ReadComp(q, f.type, f.frac);
            g_cur.uv[a - GX_VA_TEX0][0] = uv[0]; g_cur.uv[a - GX_VA_TEX0][1] = uv[1];
        }
        if (d == GX_DIRECT) p = q;
    }
    Commit();
    return p;
}

// ---- drawing -----------------------------------------------------------------------------------------------------
// An EFB row in the target, and how many of the target's rows one is there.
float RowScale(float y) { return y >= (float)s.efbH ? 2.f : 720.f / s.efbH; }
float TargetRow(float y) { return y >= (float)s.efbH ? 720.f + (y - s.efbH) * 2.f : y * (720.f / s.efbH); }
float g_vpSx, g_vpOx, g_vpSy, g_vpOy;
void SetupViewportConstants() {
    g_vpSx = 2.f * s.vpW * kEfbScaleX / kTargetW;
    g_vpOx = 2.f * (kEfbOffsetX + kEfbScaleX * (s.vpX + s.vpW / 2.f)) / kTargetW - 1.f;
    const float yScale = RowScale(s.vpY);
    g_vpSy = s.vpH / 2.f * yScale / (kTargetRows / 2.f);
    g_vpOy = 1.f - 2.f * (TargetRow(s.vpY) + yScale * s.vpH / 2.f) / kTargetRows;
    // zhalf.txt (diagnosis): "<x> <y>" target pixels to shift the picture left / up.
    static float hx = .5f, hy = .5f;   // the GPU's pixel centres (D3D9's) against GX's
    static bool read;
    if (!read) { read = true; FILE* f = std::fopen("game:\\zhalf.txt", "rb"); if (f) { char b[32] = {}; std::fread(b, 1, 31, f); std::fclose(f); std::sscanf(b, "%f %f", &hx, &hy); } }
    g_vpOx -= 2.f * hx / kTargetW;
    g_vpOy += 2.f * hy / kTargetRows;
}
void Transform(const Vtx& v, float out[16]) {
    const float* m = (v.pnMtx & 0x80000000u) ? g_pal[v.pnMtx & 63] : XfMtx(v.pnMtx);
    const float x = m[0] * v.pos[0] + m[1] * v.pos[1] + m[2] * v.pos[2] + m[3];
    const float y = m[4] * v.pos[0] + m[5] * v.pos[1] + m[6] * v.pos[2] + m[7];
    const float z = m[8] * v.pos[0] + m[9] * v.pos[1] + m[10] * v.pos[2] + m[11];
    const float* p = s.proj;
    float cx, cy, cz, cw;
    if (s.ortho) { cx = p[0] * x + p[3]; cy = p[5] * y + p[7]; cz = p[10] * z + p[11]; cw = 1.f; }
    else { cx = p[0] * x + p[2] * z; cy = p[5] * y + p[6] * z; cz = p[10] * z + p[11]; cw = -z; }
    // GX's viewport, in the EFB's pixels, then the target's: kEfbScaleX a column, efbH rows to 720.
    const float sx = g_vpSx, ox = g_vpOx, sy = g_vpSy, oy = g_vpOy;   // Flush's, once a draw
    out[0] = cx * (sx / 2.f) + ox * cw;
    out[1] = cy * sy + oy * cw;
    // GX depth: z/w from -1 (near) to 0 (far) to 0..1.
    out[2] = cz + cw;
    out[3] = cw;
    out[4] = v.clr[0]; out[5] = v.clr[1]; out[6] = v.clr[2]; out[7] = v.clr[3];
    // Texture coordinates 0 to 3 through their texgens; only those a stage reads (g_coordMask, Flush's).
    for (u32 c = 0; c < 4; ++c) {
        if (!(g_coordMask >> c & 1)) { out[8 + c * 2] = out[9 + c * 2] = 0.f; continue; }
        const TexGen& tg = s.texGen[c];
        float in[4] = {0, 0, 1, 1};
        if (tg.row == 0) { in[0] = v.pos[0]; in[1] = v.pos[1]; in[2] = v.pos[2]; }
        else if (tg.row == 1) { in[0] = v.nrm[0]; in[1] = v.nrm[1]; in[2] = v.nrm[2]; }
        else { const u32 src = tg.row >= 5 && tg.row <= 12 ? tg.row - 5 : 0; in[0] = v.uv[src][0]; in[1] = v.uv[src][1]; }
        const u32 mtx = v.texMtx[c] != 0xFF ? v.texMtx[c] : tg.mtx;
        float st[3] = {in[0], in[1], tg.proj ? in[2] : 1.f};
        if (mtx < GX_IDENTITY) {
            const float* m = XfMtx(mtx);
            st[0] = m[0] * in[0] + m[1] * in[1] + m[2] * in[2] + m[3] * in[3];
            st[1] = m[4] * in[0] + m[5] * in[1] + m[6] * in[2] + m[7] * in[3];
            st[2] = tg.proj ? m[8] * in[0] + m[9] * in[1] + m[10] * in[2] + m[11] * in[3] : 1.f;
        }
        bool divide = tg.proj;
        if (s.dualTex) {
            if (tg.normalize) {
                const float l = std::sqrt(st[0] * st[0] + st[1] * st[1] + st[2] * st[2]);
                if (l > 0.f) for (float& x : st) x /= l;
            }
            if (tg.post >= GX_PTTEXMTX0 && tg.post < GX_PTIDENTITY) {
                const float* m = &s.xfPost[((tg.post - GX_PTTEXMTX0) * 4) & 0xFF];
                const float a0 = st[0], a1 = st[1], a2 = st[2];
                st[0] = m[0] * a0 + m[1] * a1 + m[2] * a2 + m[3];
                st[1] = m[4] * a0 + m[5] * a1 + m[6] * a2 + m[7];
                st[2] = m[8] * a0 + m[9] * a1 + m[10] * a2 + m[11];
                divide = true;
            }
        }
        if (divide && std::fabs(st[2]) > 1e-6f) { st[0] /= st[2]; st[1] /= st[2]; }
        { static const float eps = [] { FILE* f = std::fopen("game:\\zuveps.txt", "rb"); float v = 0.f; if (f) { char b[16] = {}; std::fread(b, 1, 15, f); std::fclose(f); v = (float)std::atof(b); } return v; }();
          if (eps == -1.f && tg.row == 1) st[0] = 1.f - st[0]; else if (eps == -2.f && tg.row == 1) st[1] = 1.f - st[1]; else if (eps != 0.f && tg.row == 1) st[0] += eps; }
        out[8 + c * 2] = st[0];
        out[9 + c * 2] = st[1];
    }
}

// One texture coordinate's texgen (Transform's), for TexgenRaw.
void TexgenOne(const float in[4], const TexGen& tg, u32 mtx, float uv[2]) {
    float st[3] = {in[0], in[1], tg.proj ? in[2] : 1.f};
    if (mtx < GX_IDENTITY) {
        const float* m = XfMtx(mtx);
        st[0] = m[0] * in[0] + m[1] * in[1] + m[2] * in[2] + m[3] * in[3];
        st[1] = m[4] * in[0] + m[5] * in[1] + m[6] * in[2] + m[7] * in[3];
        st[2] = tg.proj ? m[8] * in[0] + m[9] * in[1] + m[10] * in[2] + m[11] * in[3] : 1.f;
    }
    bool divide = tg.proj;
    if (s.dualTex) {
        if (tg.normalize) {
            const float l = std::sqrt(st[0] * st[0] + st[1] * st[1] + st[2] * st[2]);
            if (l > 0.f) for (float& x : st) x /= l;
        }
        if (tg.post >= GX_PTTEXMTX0 && tg.post < GX_PTIDENTITY) {
            const float* m = &s.xfPost[((tg.post - GX_PTTEXMTX0) * 4) & 0xFF];
            const float a0 = st[0], a1 = st[1], a2 = st[2];
            st[0] = m[0] * a0 + m[1] * a1 + m[2] * a2 + m[3];
            st[1] = m[4] * a0 + m[5] * a1 + m[6] * a2 + m[7];
            st[2] = m[8] * a0 + m[9] * a1 + m[10] * a2 + m[11];
            divide = true;
        }
    }
    if (divide && std::fabs(st[2]) > 1e-6f) { st[0] /= st[2]; st[1] /= st[2]; }
    uv[0] = st[0]; uv[1] = st[1];
}

float ColorOf(const GXColor& c, int i) { return g_byteF.n[i == 0 ? c.r : i == 1 ? c.g : i == 2 ? c.b : c.a]; }

// Component i of colour register n as input d reads it (whole), or a, b and c do (its low 8 bits).
float TevRegOf(u32 n, int i, bool whole) {
    const GXColorS10& c = s.tevReg[n];
    const int v = i == 0 ? c.r : i == 1 ? c.g : i == 2 ? c.b : c.a;
    if ((unsigned)v < 256) return g_byteF.n[v];
    static u32 said;
    if (said++ < 12) xsdk_log_write("nsmbw360: gx: colour register %u component %d is %d (%s)", (unsigned)n, i, v, whole ? "whole" : "its low 8 bits");
    return whole ? (float)v * (1.f / 255.f) : g_byteF.n[v & 255];
}

GXColor Konst(u32 sel, bool alpha) {
    if (sel <= GX_TEV_KCSEL_1_8) {   // fractions: 1, 7/8 ... 1/8
        const u8 v = (u8)(255 * (8 - sel) / 8);
        return {v, v, v, v};
    }
    const GXColor& c = s.kColor[(sel - GX_TEV_KCSEL_K0) & 3];
    if (sel >= GX_TEV_KCSEL_K0_R && sel <= GX_TEV_KCSEL_K3_A) {
        const u32 comp = (sel - GX_TEV_KCSEL_K0_R) / 4, which = (sel - GX_TEV_KCSEL_K0_R) % 4;
        const u8 v = comp == 0 ? s.kColor[which].r : comp == 1 ? s.kColor[which].g : comp == 2 ? s.kColor[which].b : s.kColor[which].a;
        return {v, v, v, v};
    }
    (void)alpha;
    return c;
}

// gx.frag's constants (gen_frag.py lays them out): 0 PREV's start, 1 Q's, then 19 a stage - colour inputs a..d as
// {tex.rgb, tex.aaa, ras.rgb, ras.aaa}, {prev.rgb, prev.aaa, q.rgb, q.aaa} and a constant; alpha inputs a..d as
// {tex.a, ras.a, prev.a, q.a}, their constants together; the colour and alpha operations as {sign, bias, scale, to Q} -
// then the alpha test reference. Q is the first of C0..C2 a stage writes; the other colour registers are constants.
// Stages past the fourth aren't drawn.
constexpr u32 kTevStages = 8, kTevPerStage = 19, kTevAlphaRef = 2 + kTevStages * kTevPerStage, kTevUv = kTevAlphaRef + 1,
              kTevUvWrap = kTevUv + kTevStages, kTevUvSel = kTevUvWrap + kTevStages,
              kTevSwapTex = kTevUvSel + kTevStages, kTevSwapRas = kTevSwapTex + kTevStages, kTevVirt = kTevSwapRas + kTevStages, kTevCmp = kTevVirt + kTevStages, kTevAlpha2 = kTevCmp + 3 * kTevStages, kTevAlpha3 = kTevAlpha2 + 1, kTevConstants = kTevAlpha3 + 1;   // kTevUvSel: weights over coordinates 0 to 3
// kTevUv: a stage's texture-coordinate scale (xy) and offset (zw); kTevUvWrap: x 1 clamps to z..z+w, y 1 repeats the
// coordinate first, for a texture that is a rectangle of g_copyTex (gen_frag.py).

// The rows the shaders of n stages read: f(first, count) for each run of them.
template <typename F> inline void TevRows(u32 n, F&& f) {
    f(0u, 2 + n * kTevPerStage);
    f(kTevAlphaRef, 1 + n);          // and kTevUv's
    f(kTevUvWrap, n);
    f(kTevUvSel, n);
    f(kTevSwapTex, n);
    f(kTevSwapRas, n);
    f(kTevVirt, n);
    f(kTevCmp, 3 * n);
    f(kTevAlpha2, 2u);
}
static_assert(kTevUv == kTevAlphaRef + 1 && kTevAlpha3 == kTevAlpha2 + 1);

// Where each of PREV, C0, C1, C2 is when a stage reads it, colour and alpha apart: 0 the shader's p, 1 its q, -1 the
// register's constant (not written yet). TevAlloc works it out.
struct TevLoc { s8 c[4], a[4]; };
void ColorInput(u32 in, const TevLoc& loc, bool rasZero, const GXColor& konst, float w0[4], float w1[4], float k[4], bool whole) {
    auto reg = [&](u32 n, bool alpha) {
        const int at = alpha ? loc.a[n] : loc.c[n];
        if (at == 0) { w1[alpha ? 1 : 0] = 1; return; }
        if (at == 1) { w1[alpha ? 3 : 2] = 1; return; }
        for (int i = 0; i < 3; ++i) k[i] = TevRegOf(n, alpha ? 3 : i, whole);
    };
    switch (in) {
    case GX_CC_CPREV: reg(0, false); break;
    case GX_CC_APREV: reg(0, true); break;
    case GX_CC_C0: reg(1, false); break;
    case GX_CC_A0: reg(1, true); break;
    case GX_CC_C1: reg(2, false); break;
    case GX_CC_A1: reg(2, true); break;
    case GX_CC_C2: reg(3, false); break;
    case GX_CC_A2: reg(3, true); break;
    case GX_CC_TEXC: w0[0] = 1; break;
    case GX_CC_TEXA: w0[1] = 1; break;
    case GX_CC_RASC: if (!rasZero) w0[2] = 1; break;
    case GX_CC_RASA: if (!rasZero) w0[3] = 1; break;
    case GX_CC_ONE: k[0] = k[1] = k[2] = 1; break;
    case GX_CC_HALF: k[0] = k[1] = k[2] = 0.5f; break;
    case GX_CC_KONST: for (int i = 0; i < 3; ++i) k[i] = ColorOf(konst, i); break;
    default: break;
    }
}

void AlphaInput(u32 in, const TevLoc& loc, bool rasZero, const GXColor& konst, float w[4], float& k, bool whole) {
    auto reg = [&](u32 n) {
        if (loc.a[n] == 0) w[2] = 1;
        else if (loc.a[n] == 1) w[3] = 1;
        else k = TevRegOf(n, 3, whole);
    };
    switch (in) {
    case GX_CA_APREV: reg(0); break;
    case GX_CA_A0: reg(1); break;
    case GX_CA_A1: reg(2); break;
    case GX_CA_A2: reg(3); break;
    case GX_CA_TEXA: w[0] = 1; break;
    case GX_CA_RASA: if (!rasZero) w[1] = 1; break;
    case GX_CA_KONST: k = g_byteF.n[konst.a]; break;
    default: break;
    }
}

// TEV registers onto the shader's two (p, q): each stage's inputs (loc) and whether its colour / alpha go to q. The
// world map's sky writes C2 and C1 in two stages and mixes them in a third: with only the first written register
// kept, C1 read as its constant (black) and the sky came out black. A value is kept while a later stage reads it
// before it is written again; PREV must end in p (the shader's output). False when three values are alive at once.
bool TevAlloc(u32 n, TevLoc loc[], bool toQc[], bool toQa[]) {
    // reads[i]: bit r (colour) / 4 + r (alpha) for each register stage i reads
    u32 reads[kTevStages] = {};
    for (u32 i = 0; i < n; ++i) {
        const TevStage& st = s.tev[i];
        for (u32 j = 0; j < 4; ++j) {
            const u32 in = st.colorIn[j];
            if (in <= GX_CC_A2) reads[i] |= 1u << ((in & 1 ? 4 : 0) + in / 2);
            const u32 ia = st.alphaIn[j];
            if (ia <= GX_CA_A2) reads[i] |= 1u << (4 + ia);
        }
    }
    for (int lane = 0; lane < 2; ++lane) {
        int at[4] = {0, -1, -1, -1};     // where each register is now
        int holder[2] = {0, -1};         // which register p and q hold
        for (u32 i = 0; i < n; ++i) {
            for (u32 r = 0; r < 4; ++r) (lane ? loc[i].a : loc[i].c)[r] = (s8)at[r];
            const u32 d = (lane ? s.tev[i].aDest : s.tev[i].cDest) & 3;
            // Is register r read after stage i before being written again (PREV: or at the end)?
            auto alive = [&](int r) {
                if (r < 0) return false;
                for (u32 j = i + 1; j < n; ++j) {
                    if (reads[j] >> (lane * 4 + r) & 1) return true;
                    if (((lane ? s.tev[j].aDest : s.tev[j].cDest) & 3) == (u32)r) return false;
                    if (lane == 0 && (reads[j] >> (4 + r) & 1)) { /* the alpha lane's own business */ }
                }
                return r == 0;
            };
            int x = at[d] >= 0 ? at[d] : -1;
            if (x < 0) {
                const int pref = d == 0 ? 0 : 1, other = 1 - pref;
                if (holder[pref] < 0 || !alive(holder[pref])) x = pref;
                else if (holder[other] < 0 || !alive(holder[other])) x = other;
                else return false;
            }
            if (holder[x] >= 0 && holder[x] != (int)d) at[holder[x]] = -2;   // dead: never read again
            holder[x] = (int)d;
            at[d] = x;
            (lane ? toQa : toQc)[i] = x == 1;
        }
        if (n && at[0] != 0) return false;   // PREV must end in p
    }
    // A dead register (-2) is never read, but keep the table meaningful.
    for (u32 i = 0; i < n; ++i) for (u32 r = 0; r < 4; ++r) { if (loc[i].c[r] < -1) loc[i].c[r] = -1; if (loc[i].a[r] < -1) loc[i].a[r] = -1; }
    return true;
}

// The alpha test's constants (gen_frag.py): each comparison as its mask of less (1), equal (2), greater (4) - GX's
// compare values are exactly that mask - and the logic op's weights.
void SetAlphaTest(float c[kTevConstants][4], u32 comp0, u32 ref0, u32 comp1, u32 ref1, u32 op) {
    // zalphaold.txt (diagnosis): the old test, comp0 GREATER/GEQUAL only, everything else passing.
    static const bool old = [] { FILE* f = std::fopen("game:\\zalphaold.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (old) { if (comp0 != GX_GREATER && comp0 != GX_GEQUAL) { comp0 = GX_ALWAYS; } comp1 = GX_ALWAYS; op = 0; }
    float* r = c[kTevAlphaRef];
    float* m0 = c[kTevAlpha2];
    float* m1 = c[kTevAlpha3];
    r[0] = g_byteF.f[ref0 & 255]; r[1] = g_byteF.f[ref1 & 255];
    for (int i = 0; i < 3; ++i) { m0[i] = (comp0 >> i & 1) ? 1.f : 0.f; m1[i] = (comp1 >> i & 1) ? 1.f : 0.f; }
    r[2] = op == 0 ? 1.f : 0.f; r[3] = op == 1 ? 1.f : 0.f; m0[3] = op == 2 ? 1.f : 0.f; m1[3] = op == 3 ? 1.f : 0.f;
}
// the alpha test as the range of alphas (0-255) that pass, for the specialised shaders (gen_spec.py): lo > hi is
// none. False when they aren't one range (NOTEQUAL a middle value, some ORs and XORs): the general shader draws those.
bool AlphaRange(u32 comp0, u32 ref0, u32 comp1, u32 ref1, u32 op, int& lo, int& hi) {
    auto one = [](u32 m, int r, int& l, int& h) {   // the mask: less 1, equal 2, greater 4
        m &= 7;
        if (m == 5 && r != 0 && r != 255) return false;
        l = m == 5 ? (r == 0 ? 1 : 0) : m & 1 ? 0 : m & 2 ? r : m & 4 ? r + 1 : 256;
        h = m == 5 ? (r == 0 ? 255 : 254) : m & 4 ? 255 : m & 2 ? r : m & 1 ? r - 1 : -1;
        return true;
    };
    int l0, h0, l1, h1;
    if (!one(comp0, (int)(ref0 & 255), l0, h0) || !one(comp1, (int)(ref1 & 255), l1, h1)) return false;
    const bool e0 = l0 > h0, e1 = l1 > h1;
    switch (op & 3) {
    case 0: lo = std::max(l0, l1); hi = std::min(h0, h1); return true;
    case 1:
    case 2:
        if (e0) { lo = l1; hi = h1; return true; }
        if (e1) { lo = l0; hi = h0; return true; }
        if ((op & 3) == 2 || std::max(l0, l1) > std::min(h0, h1) + 1) return false;
        lo = std::min(l0, l1); hi = std::max(h0, h1); return true;
    default: return false;
    }
}
// Whether it can discard anything: false when it passes every alpha.
bool AlphaTestActive(u32 comp0, u32 comp1, u32 op) {
    const bool all0 = (comp0 & 7) == 7, all1 = (comp1 & 7) == 7, none0 = (comp0 & 7) == 0, none1 = (comp1 & 7) == 0;
    switch (op & 3) {
    case 0: return !(all0 && all1);                       // AND
    case 1: return !(all0 || all1);                       // OR
    case 2: return !((all0 && none1) || (none0 && all1)); // XOR
    default: return !((all0 && all1) || (none0 && none1));// XNOR
    }
}

void BuildTev(float c[kTevConstants][4]) {
    const u32 n = std::min<u32>(s.numTev, kTevStages), rows = std::max<u32>(n, 1);
    TevRows(rows, [&](u32 first, u32 count) { std::memset(c[first], 0, sizeof(float) * 4 * count); });
    if (s.numTev > kTevStages) {
        static bool said;
        if (!said) { said = true; xsdk_log_write("nsmbw360: gx: %u TEV stages, only %u drawn", s.numTev, kTevStages); }
    }
    for (u32 i = 0; i < rows; ++i) {
        const TevStage& ts = s.tev[i];
        for (u32 j = 0; j < 4; ++j) {
            c[kTevSwapTex + i][j] = g_byteF.f[(i < n ? s.swapTab[ts.tswap & 3][j] : j) & 255];
            c[kTevSwapRas + i][j] = g_byteF.f[(i < n ? s.swapTab[ts.rswap & 3][j] : j) & 255];
        }
    }
    // the last stage's output is what is drawn, whatever register it writes (the ending's ground writes C2: it
    // came out white, PREV's start). Written to PREV here, for this function only.
    struct Last {
        TevStage* t = nullptr; u32 c = 0, a = 0;
        ~Last() { if (t) { t->cDest = c; t->aDest = a; } }
    } last;
    if (n && s.numTev <= kTevStages && (s.tev[n - 1].cDest | s.tev[n - 1].aDest)) {
        last.t = &s.tev[n - 1]; last.c = last.t->cDest; last.a = last.t->aDest;
        static u32 seen[16], nseen = 0;
        const u32 key = (u32)(g_frame / 600) << 16 | n << 8 | last.c << 4 | last.a;
        bool old = nseen >= 16;
        for (u32 i = 0; i < nseen && !old; ++i) old = seen[i] == key;
        if (!old) { seen[nseen++] = key; xsdk_log_write("nsmbw360: gx: last of %u stages writes register %u / %u (frame %u)", (unsigned)n, (unsigned)last.c, (unsigned)last.a, (unsigned)g_frame); }
        last.t->cDest = last.t->aDest = GX_TEVPREV;
    }
    TevLoc loc[kTevStages];
    bool toQc[kTevStages], toQa[kTevStages];
    u32 qReg = 0;
    if (!TevAlloc(n, loc, toQc, toQa)) {
        // More than two values alive at once: the old way, Q for the first register a stage writes, the rest constants.
        for (u32 i = 0; i < n && !qReg; ++i) qReg = s.tev[i].cDest ? s.tev[i].cDest : s.tev[i].aDest;
        for (u32 i = 0; i < n; ++i) {
            for (u32 r = 0; r < 4; ++r) { loc[i].c[r] = loc[i].a[r] = r == 0 ? 0 : (r == qReg ? 1 : -1); }
            toQc[i] = s.tev[i].cDest != 0; toQa[i] = s.tev[i].aDest != 0;
        }
    }
    for (int i = 0; i < 4; ++i) { c[0][i] = TevRegOf(0, i, true); c[1][i] = qReg ? TevRegOf(qReg, i, true) : 0.f; }
    const float biasOf[4] = {0.f, 0.5f, -0.5f, 0.f}, scaleOf[4] = {1.f, 2.f, 4.f, 0.5f};
    for (u32 i = 0; i < rows; ++i) {
        float (*k)[4] = c + 2 + i * kTevPerStage;
        if (i >= n) {
            // Past the last stage: d = PREV, kept in PREV.
            k[10][0] = 1; k[15][2] = 1;
            k[17][0] = k[17][2] = k[18][0] = k[18][2] = 1;
            continue;
        }
        const TevStage& st = s.tev[i];
        const GXColor kc = Konst(st.kc, false), ka = Konst(st.ka, true);
        for (u32 j = 0; j < 4; ++j) ColorInput(st.colorIn[j], loc[i], st.rasZero, kc, k[3 * j], k[3 * j + 1], k[3 * j + 2], j == 3);
        for (u32 j = 0; j < 4; ++j) AlphaInput(st.alphaIn[j], loc[i], st.rasZero, ka, k[12 + j], k[16][j], j == 3);
        k[17][0] = st.cOp == GX_TEV_SUB ? -1.f : 1.f; k[17][1] = biasOf[st.cBias & 3]; k[17][2] = scaleOf[st.cScale & 3];
        k[17][3] = toQc[i] ? 1.f : 0.f;
        k[18][0] = st.aOp == GX_TEV_SUB ? -1.f : 1.f; k[18][1] = biasOf[st.aBias & 3]; k[18][2] = scaleOf[st.aScale & 3];
        k[18][3] = toQa[i] ? 1.f : 0.f;
        // Compare modes: GX_TEV_COMP_R8_GT 8 ... RGB8/A8_EQ 15; (op - 8) / 2 the kind, odd EQ.
        float* cm = c[kTevCmp + 3 * i];
        float* cwc = c[kTevCmp + 3 * i + 1];
        float* cwa = c[kTevCmp + 3 * i + 2];
        static const float kW[3][3] = {{1, 0, 0}, {1, 256, 0}, {1, 256, 65536}};
        if (st.cOp >= 8 && st.cOp <= 15) {
            const u32 kind = (st.cOp - 8) / 2;
            cm[0] = 1; cm[2] = (st.cOp & 1) ? 1.f : 0.f;
            if (kind == 3) cwc[3] = 1; else for (int j = 0; j < 3; ++j) cwc[j] = kW[kind][j];
            k[17][0] = 1; k[17][1] = 0; k[17][2] = 1;
        }
        if (st.aOp >= 8 && st.aOp <= 15) {
            const u32 kind = (st.aOp - 8) / 2;
            cm[1] = 1; cm[3] = (st.aOp & 1) ? 1.f : 0.f;
            if (kind == 3) cwa[3] = 1; else for (int j = 0; j < 3; ++j) cwa[j] = kW[kind][j];
            k[18][0] = 1; k[18][1] = 0; k[18][2] = 1;
        }
    }
    // The alpha test, the comparisons that keep the brighter pixels.
    SetAlphaTest(c, s.alphaComp, s.alphaRef, s.alphaComp1, s.alphaRef1, s.alphaOp);
}

// The draw's descriptor for gen_spec.py (its format is documented there); false when the general shader must draw it.
bool g_alphaActive = false;   // the draw's alpha test can discard (AddDraw sets it before SpecFor)
char g_indDesc[96] = "";      // the indirect part of the draw's descriptor, "" for none
u64 g_indKey = 0;             // a hash of it, 0 for none
bool SpecDesc(const float c[][4], u32 n, bool lite, char* out, size_t cap) {
    auto nz = [](float v) { return v != 0.f; };
    auto one = [](float v) { return v == 0.f || v == 1.f; };
    int pos = std::snprintf(out, cap, "n%ul%ut%u", n, lite ? 1u : 0u, g_alphaActive ? 1u : 0u);
    for (u32 s = 0; s < n; ++s) {
        const u32 b = 2 + s * kTevPerStage;
        u32 cm[4], am[4];
        for (u32 j = 0; j < 4; ++j) {
            const float* w0 = c[b + 3 * j];
            const float* w1 = c[b + 3 * j + 1];
            const float* kc = c[b + 3 * j + 2];
            for (int i = 0; i < 4; ++i) if (!one(w0[i]) || !one(w1[i])) return false;
            cm[j] = (nz(w0[0]) ? 1u : 0u) | (nz(w0[1]) ? 2u : 0u) | (nz(w0[2]) ? 4u : 0u) | (nz(w0[3]) ? 8u : 0u) |
                    (nz(w1[0]) ? 16u : 0u) | (nz(w1[1]) ? 32u : 0u) | (nz(w1[2]) ? 64u : 0u) | (nz(w1[3]) ? 128u : 0u) |
                    (nz(kc[0]) || nz(kc[1]) || nz(kc[2]) ? 256u : 0u);
            const float* aw = c[b + 12 + j];
            for (int i = 0; i < 4; ++i) if (!one(aw[i])) return false;
            am[j] = (nz(aw[0]) ? 1u : 0u) | (nz(aw[1]) ? 2u : 0u) | (nz(aw[2]) ? 4u : 0u) | (nz(aw[3]) ? 8u : 0u) | (nz(c[b + 16][j]) ? 16u : 0u);
        }
        // Indirect draws: every constant in, zero or not (the light ramps' descriptors changed with each black light).
        if (g_indDesc[0]) for (u32 j = 0; j < 4; ++j) { cm[j] |= 256u; am[j] |= 16u; }
        auto op = [&](const float* o) { return (o[0] < 0.f ? 1u : 0u) | (o[1] != 0.f ? 2u : 0u) | (o[2] != 1.f ? 4u : 0u) | (o[3] != 0.f ? 8u : 0u); };
        const float* sel = c[kTevUvSel + s];
        u32 uv = 7, cnt = 0;
        for (u32 i = 0; i < 4; ++i) if (sel[i] != 0.f) { ++cnt; uv = sel[i] == 1.f ? i : 7; }
        if (cnt != 1) uv = 7;
        const float* st = c[kTevSwapTex + s];
        const float* sr = c[kTevSwapRas + s];
        const u32 sw = (st[0] != 0.f || st[1] != 1.f || st[2] != 2.f || st[3] != 3.f ? 1u : 0u) |
                       (sr[0] != 0.f || sr[1] != 1.f || sr[2] != 2.f || sr[3] != 3.f ? 2u : 0u);
        const u32 cmp = c[kTevCmp + 3 * s][0] != 0.f || c[kTevCmp + 3 * s][1] != 0.f ? 1u : 0u;
        pos += std::snprintf(out + pos, cap - pos, "|%x.%x.%x.%x.%x.%x.%x.%x.%x.%x.%x.%x.%x", cm[0], cm[1], cm[2], cm[3],
                             am[0], am[1], am[2], am[3], op(c[b + 17]), op(c[b + 18]), uv, sw, cmp);
        if (pos >= (int)cap) return false;
    }
    pos += std::snprintf(out + pos, cap - pos, "%s", g_indDesc);
    return pos < (int)cap;
}
u64 Fnv64(const char* s) {
    u64 h = 0xcbf29ce484222325ull;
    for (; *s; ++s) { h ^= (u8)*s; h *= 0x100000001b3ull; }
    return h;
}
// The specialised shader for the draw (kSpec index), or -1; new descriptors go to the log (for spec_list.txt).
s32 SpecFor(const float c[][4], u32 n, bool lite) {
    static const bool off = [] { FILE* f = std::fopen("game:\\zspec0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off) { ++g_specMiss; return -1; }
    // A memo by the draw's raw inputs to the descriptor (the constants' zero pattern can't change without these):
    // snprintf and the hash per state change were a visible share of the worker's "state" time.
    u64 key = 0xcbf29ce484222325ull ^ (u64)n ^ (lite ? 0x100ull : 0ull) ^ (g_alphaActive ? 0x200ull : 0ull) ^ (g_indKey << 10);
    {
        const u32* w = reinterpret_cast<const u32*>(c);
        const u32 words = (2 + n * kTevPerStage) * 4;   // the used stages' rows (from word 8: PREV and Q don't matter)
        for (u32 i = 8; i < words; ++i) key = (key ^ ((w[i] & 0x7FFFFFFFu) != 0 ? (w[i] == 0x3F800000u ? 2u : 1u) : 0u)) * 0x100000001b3ull;
        for (u32 st = 0; st < n; ++st) {
            const u32* r = reinterpret_cast<const u32*>(c[kTevUvSel + st]);
            const u32* a = reinterpret_cast<const u32*>(c[kTevSwapTex + st]);
            const u32* b = reinterpret_cast<const u32*>(c[kTevSwapRas + st]);
            const u32* m = reinterpret_cast<const u32*>(c[kTevCmp + 3 * st]);
            for (int j = 0; j < 4; ++j) key = (key ^ r[j] ^ (a[j] << 1) ^ (b[j] << 2) ^ (m[j] << 3)) * 0x100000001b3ull;
        }
        // the ops' values matter (sign, bias, scale) beyond zero/one
        for (u32 st = 0; st < n; ++st) {
            const u32* o = reinterpret_cast<const u32*>(c[2 + st * kTevPerStage + 17]);
            for (int j = 0; j < 8; ++j) key = (key ^ o[j]) * 0x100000001b3ull;
        }
    }
    struct Memo { u64 key; s32 spec; };
    static Memo memo[512];
    Memo& me = memo[(key ^ (key >> 29)) & 511];
    if (me.key == key && key) { if (me.spec >= 0) ++g_specHits; else ++g_specMiss; return me.spec; }
    char d[512];
    if (!SpecDesc(c, n, lite, d, sizeof d)) {
        // No descriptor (a weight not 0 or 1, say): the general shader. The first few to the log, with the stage count.
        static u32 told = 0;
        if (told < 24) { ++told; xsdk_log_write("nsmbw360: gx: spec none for n%u l%u (weights not 0/1 or too long)", n, lite ? 1u : 0u); }
        ++g_specMiss; me.key = key; me.spec = -1; return -1;
    }
    const u64 h = Fnv64(d);
    s32 lo = 0, hi = (s32)kSpecCount - 1, found = -1;
    while (lo <= hi) {
        const s32 m = (lo + hi) / 2;
        if (kSpec[m].hash == h) { found = m; break; }
        if (kSpec[m].hash < h) lo = m + 1; else hi = m - 1;
    }
    if (found >= 0 && !g_specOk[found]) found = -1;
    static std::vector<u64> seen;
    if (seen.size() < 4000 && std::find(seen.begin(), seen.end(), h) == seen.end()) {
        seen.push_back(h);
        xsdk_log_write("nsmbw360: gx: spec %s %s", found >= 0 ? "have" : "NEW", d);
    }
    if (found >= 0) ++g_specHits; else ++g_specMiss;
    me.key = key; me.spec = found;
    return found;
}

// gxflat.txt: stage 0 is the rasterised colour, the rest pass it on, nothing is discarded.
void FlatTev(float c[kTevConstants][4]) {
    std::memset(c, 0, sizeof(float) * 4 * kTevConstants);
    for (u32 i = 0; i < kTevStages; ++i)
        for (u32 j = 0; j < 4; ++j) c[kTevSwapTex + i][j] = c[kTevSwapRas + i][j] = (float)j;
    for (u32 i = 0; i < kTevStages; ++i) {
        float (*k)[4] = c + 2 + i * kTevPerStage;
        // zflatwhite.txt: stage 0 is opaque white, whatever the vertices' colour (is the geometry drawn at all?)
        static const bool white = [] { FILE* f = std::fopen("game:\\zflatwhite.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (i == 0 && white) { k[11][0] = k[11][1] = k[11][2] = 1; k[16][3] = 1; }
        else if (i == 0) { k[9][2] = 1; k[15][1] = 1; }
        else { k[10][0] = 1; k[15][2] = 1; }
        k[17][0] = k[17][2] = k[18][0] = k[18][2] = 1;
    }
    SetAlphaTest(c, GX_ALWAYS, 0, GX_ALWAYS, 0, 1);
}

uint32_t BlendFactor(u32 f, bool src) {
    switch (f) {
    case GX_BL_ZERO: return XSDK_BLEND_ZERO;
    case GX_BL_ONE: return XSDK_BLEND_ONE;
    case GX_BL_SRCCLR: return src ? XSDK_BLEND_DST_COLOR : XSDK_BLEND_SRC_COLOR;
    case GX_BL_INVSRCCLR: return src ? XSDK_BLEND_ONE_MINUS_DST_COLOR : XSDK_BLEND_ONE_MINUS_SRC_COLOR;
    case GX_BL_SRCALPHA: return XSDK_BLEND_SRC_ALPHA;
    case GX_BL_INVSRCALPHA: return XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    case GX_BL_DSTALPHA: return XSDK_BLEND_DST_ALPHA;
    default: return XSDK_BLEND_ONE_MINUS_DST_ALPHA;
    }
}

uint32_t Compare(u32 c) {
    static const uint32_t m[8] = {XSDK_COMPARE_NEVER, XSDK_COMPARE_LESS, XSDK_COMPARE_EQUAL, XSDK_COMPARE_LESS_EQUAL,
                                  XSDK_COMPARE_GREATER, XSDK_COMPARE_NOT_EQUAL, XSDK_COMPARE_GREATER_EQUAL, XSDK_COMPARE_ALWAYS};
    return m[c & 7];
}

// Draws that end up with the same GPU state are merged into one (the vertices are already transformed on the CPU,
// so only the TEV constants, textures, blend, depth, cull and scissor have to match).
u32 Bits(u32 v, u32 shift, u32 n) { return v >> shift & ((1u << n) - 1); }
constexpr u32 kIndConstants = 6 + kTevStages + 2;
struct alignas(16) BState {
    float c[kTevConstants][4];   // TevRows(stages) of them, the others are whatever
    const XsdkTexture* xt[kTevStages];
    u32 ws[kTevStages], wt[kTevStages], nf[kTevStages];
    u32 stages, shader, wm, blendType, blendSrc, blendDst, zTest, zWrite, zFunc, cull, flat;
    s32 sc[4];
    float ind[kIndConstants][4];   // indirect texturing's constants (fix_indirect.py) and textures
    const XsdkTexture* xi[2];
    u32 iws[2], iwt[2], inf[2], nind;
    s32 spec;               // specialised shader (kSpec index), -1 the general one
};
constexpr size_t kBTail = offsetof(BState, xt);
inline char* BTail(BState& b) { return reinterpret_cast<char*>(&b) + kBTail; }
inline const char* BTail(const BState& b) { return reinterpret_cast<const char*>(&b) + kBTail; }
inline bool SameRows(const BState& a, const BState& b) {
    if (a.stages != b.stages) return false;
    bool same = true;
    TevRows(a.stages, [&](u32 first, u32 count) { same = same && Same(a.c[first], b.c[first], 16 * count); });
    return same;
}
inline void CopyBState(BState& to, const BState& from) {
    TevRows(from.stages, [&](u32 first, u32 count) { std::memcpy(to.c[first], from.c[first], 16 * count); });
    std::memcpy(BTail(to), BTail(from), sizeof(BState) - kBTail);
}
// Constants' rows as the GPU has them: the changed ones go out, in runs.
template <u32 N> struct SentRows {
    alignas(16) float v[N][4];
    bool have[N] = {};
    void Forget() { std::memset(have, 0, sizeof have); }
    template <typename Send> void Put(const float (*src)[4], u32 first, u32 count, Send&& send) {
        const u32 end = first + count;
        for (u32 i = first; i < end;) {
            if (have[i] && Same(v[i], src[i], 16)) { ++i; continue; }
            u32 last = i;            // through single rows that didn't change: a packet's header costs as much
            for (u32 j = i + 1; j < end && j - last <= 2; ++j) if (!have[j] || !Same(v[j], src[j], 16)) last = j;
            send(i, src[i], last - i + 1);
            std::memcpy(v[i], src[i], 16 * (last - i + 1));
            for (; i <= last; ++i) have[i] = true;
        }
    }
};
// A run of a display list's draws kept decoded in GPU memory (dlcache_core.inc).
struct DlBox { float lo[3], hi[3]; };
struct DlRange { const u8* p; u32 n; };
struct DlRun {
    u32 bytes = 0;                       // of the list; 0: not built
    u32 firstFrame = ~0u, seen = 0;      // the frames it was met in, until built
    u32 nverts = 0, nidx = 0, vpos = 0, checked = ~0u, hits = 0, misses = 0, locals = 0;
    u32 prim = 0, loadLo = ~0u, loadHi = 0;
    bool never = false, boxed = false;
    u64 hash = 0;
    RawFmt fmt;
    std::vector<DlRange> ranges;         // the array entries it reads
    std::vector<DlEvent> events;
    std::vector<DlBox> boxes;            // of each of its matrices' vertices, before the matrix
};
constexpr u32 kDlBytes = 12u << 20;
volatile uint32_t* g_dlMem = nullptr;
u32 g_dlPos = 0, g_dlHold = 0, g_dlResets = 0, g_dlLastReset = 0;
std::unordered_map<u64, DlRun> g_dlRuns;
// what is where in g_dlMem. Full, the cache gave everything up and the W8 map drew uncached for four frames
// (~230 ms) while it was made again; now the oldest place nobody drew in the last frames makes room.
struct DlPlace { u32 bytes; DlRun* run; u32 last; };       // run null: given up at frame `last`
std::map<u32, DlPlace> g_dlPlaces;
u32 g_dlEvicted = 0;
const DlRun* g_stat = nullptr;           // AddDraw: this run instead of g_raw
u32 g_statBase = 0;                      // its first palette entry
struct DlPerf { u32 hits, culled, verts, culledVerts, builds, stale, hashT; };
DlPerf g_dlPerf = {};
struct Batch {
    bool open = false;
    const DlRun* stat = nullptr;         // its vertices and indices are this run's, not the ring's
    u32 nverts = 0, gen = 0;
    u32 vbase = 0;          // ring offset of the batch's vertices (written there by AddDraw as they are transformed)
    alignas(16) float vc[48][4];   // gx.vert's constants: every draw in the batch has these
    std::vector<u32> idx;   // triangle list over them
    BState st;
};
Batch g_b;
// The first four vertices of a batch as gx.vert gets them: position (raw), w and matrix entry; for HalfWanted's box.
float g_quadPos[4][5]; u32 g_quadN = 0;
float g_quadE[4]; u32 g_quadSame = 0;   // the palette entries of a batch's first quads, while each has the first one's positions
HalfBox QuadBox() {
    if (g_quadN != 4 || g_b.nverts != 4 || g_b.stat) return kAllBox;
    HalfBox q = kNoBox;
    const float* const k40 = g_b.vc[40];
    for (u32 i = 0; i < 4; ++i) {
        const float* const f = g_quadPos[i];
        const float p0 = (f[0] - k40[0]) * k40[1], p1 = (f[1] - k40[0]) * k40[1], p2 = (f[2] - k40[0]) * k40[1];
        const float e = f[4] + k40[2] + .5f;
        if (!(e >= 0.f && e < (float)kPal)) return kAllBox;
        const float* const m = g_pal[(u32)e];
        const float w3 = k40[3] != 0.f ? 1.f : f[3];
        float w[3], c[4];
        for (int r = 0; r < 3; ++r) w[r] = m[4 * r] * p0 + m[4 * r + 1] * p1 + m[4 * r + 2] * p2 + m[4 * r + 3];
        for (int r = 0; r < 4; ++r) c[r] = g_b.vc[r][0] * w[0] + g_b.vc[r][1] * w[1] + g_b.vc[r][2] * w[2] + g_b.vc[r][3] * w3;
        if (!(c[3] > 1e-4f)) return kAllBox;              // behind the eye (or not a number)
        const float x = c[0] / c[3], y = c[1] / c[3];
        if (!(x > -1e6f && x < 1e6f && y > -1e6f && y < 1e6f)) return kAllBox;
        q.x0 = std::min(q.x0, x); q.x1 = std::max(q.x1, x); q.y0 = std::min(q.y0, y); q.y1 = std::max(q.y1, y);
    }
    return q;
}

void EmitBatchBody();
#ifdef XN_GPUDRAW
// the GPU's clock around each batch, one frame in ten: which draws the GPU spends its time on (by what they are).
constexpr u32 kBc = 640;
volatile u32* g_bc = nullptr;
struct BcInfo { u32 key, n, frameDraw; const void* tex; };
BcInfo g_bcInfo[3][kBc]; u32 g_bcN[3];
struct BcSum { u64 ticks; u32 n, verts, key; const void* tex; u32 at; };
std::vector<BcSum> g_bcSum; u32 g_bcFrames = 0;
void BcRead(u32 slot) {
    const u32 n = g_bcN[slot]; g_bcN[slot] = 0;
    if (!g_bc || n < 2) return;
    ++g_bcFrames;
    for (u32 i = 0; i + 1 < n; i += 2) {
        const u64 a = xsdk_gpu_clock_value(g_bc + (slot * kBc + i) * 4), b = xsdk_gpu_clock_value(g_bc + (slot * kBc + i + 1) * 4);
        const BcInfo& f = g_bcInfo[slot][i];
        BcSum* s = nullptr;
        for (BcSum& x : g_bcSum) if (x.key == f.key && x.tex == f.tex && (x.at < 4) == (f.n <= 4)) { s = &x; break; }
        if (!s) { g_bcSum.push_back(BcSum{0, 0, 0, f.key, f.tex, f.n <= 4 ? 0u : 9u}); s = &g_bcSum.back(); }
        s->ticks += b > a ? b - a : 0; ++s->n; s->verts += f.n;
    }
    if (g_bcFrames >= 30) {
        std::sort(g_bcSum.begin(), g_bcSum.end(), [](const BcSum& x, const BcSum& y) { return x.ticks > y.ticks; });
        u64 all = 0; for (const BcSum& x : g_bcSum) all += x.ticks;
        const double k = 1.0 / (498.75 * 1000.0 * g_bcFrames);
        xsdk_log_write("nsmbw360: gpudraw: %.2f ms a frame in batches", all * k);
        for (size_t i = 0; i < g_bcSum.size() && i < 16; ++i) {
            const BcSum& x = g_bcSum[i];
            int pool = -1; for (u32 q = 0; q < kAllCopyTextures; ++q) if (x.tex == &g_copyPool[q]) pool = (int)q;
            xsdk_log_write("nsmbw360: gpudraw: %.2f ms in %.1f a frame (%u), key %08X, %u verts, tex %p%s%d", x.ticks * k, (double)x.n / g_bcFrames, x.at, x.key, x.n ? x.verts / x.n : 0, x.tex, pool >= 0 ? " copy pool " : " ", pool);
        }
        g_bcSum.clear(); g_bcFrames = 0;
    }
}
#endif
bool IsCopyTex(const XsdkTexture* x) { return x >= &g_copyPool[0] && x < &g_copyPool[kAllCopyTextures]; }
// The soft puffs' two shaders (n1l1t1|100.100.1.0.0.10.1... and n1l1t1|100.100.1.0.0.0.1...), by descriptor hash: the
// table's indices move whenever a descriptor is added.
bool PuffSpec(s32 i) { return i >= 0 && (kSpec[i].hash == 0xd04093fc716e7e7bull || kSpec[i].hash == 0x8a7b19ab65b10770ull); }
bool HalfWanted() {
    const BState& b = g_b.st;
    // zhalfkey.txt = gpudraw keys (hex, any number): those batches also go to the half-size layer (the lava).
    static const std::vector<u32> kHalfKeys = [] { std::vector<u32> v; if (FILE* f = std::fopen("game:/zhalfkey.txt", "rb")) { unsigned x; while (std::fscanf(f, "%x", &x) == 1) v.push_back(x); std::fclose(f); } return v; }();
    if (!kHalfKeys.empty() && b.blendType == GX_BM_BLEND && !IsCopyTex(b.xt[0])) {
        const u32 key = (u32)(b.spec >= 0 ? 1000 + b.spec : b.shader) << 16 ^ b.blendType << 12 ^ b.blendSrc << 8 ^ b.blendDst << 4 ^ b.stages;
        for (u32 k : kHalfKeys) if (k == key) return true;
    }
    return g_b.nverts == 4 && b.blendType == GX_BM_BLEND && b.blendSrc == GX_BL_SRCALPHA && b.blendDst == GX_BL_INVSRCALPHA &&
           PuffSpec(b.spec) && !IsCopyTex(b.xt[0]);
}
void EmitBatch() {
    if (!g_b.open) return;
    if (g_skip) { g_b.open = false; g_b.idx.clear(); g_b.nverts = 0; g_b.stat = nullptr; return; }
    const u32 t0 = Ticks();
    {
        bool want = g_inFrame && HalfWanted();
        HalfBox box = kAllBox;
        if (want) {
            box = QuadBox();
            // Nothing open and a small puff: cheaper drawn as it is than a layer of its own.
            const float bw = std::min(box.x1, 1.f) - std::max(box.x0, -1.f), bh = std::min(box.y1, 1.f) - std::max(box.y0, -1.f);
            if (!g_halfOpen && (bw <= 0.f || bh <= 0.f || bw * bh * (kTargetW * kTargetRows / 4) < 24000.f)) { want = false; ++g_halfSkipped; }
        }
        {   // what the sand's batches are, the first frames they show up in
            const BState& b = g_b.st;
            static u32 said = 0;
            if (g_b.nverts == 4 && PuffSpec(b.spec) && said < 24) { ++said;
                xsdk_log_write("nsmbw360: gx: half candidate: frame %u want %d blend %u %u %u wm %X z %u/%u stages %u copy %d", g_frame, want, b.blendType, b.blendSrc, b.blendDst, b.wm, b.zTest, b.zWrite, b.stages, IsCopyTex(b.xt[0])); }
        }
        static u32 diagLeft = 3, seenFrame = ~0u, inRun = 0;
        if (want && diagLeft) {
            const BState& b = g_b.st;
            if (seenFrame != g_frame) { seenFrame = g_frame; inRun = 0; }
            if (++inRun <= 6) xsdk_log_write("nsmbw360: gx: half: frame %u spec %d stages %u wm %X z %u/%u/%u tex %p sc %d %d %d %d", g_frame, b.spec, b.stages, b.wm, b.zTest, b.zWrite, b.zFunc, b.xt[0], b.sc[0], b.sc[1], b.sc[2], b.sc[3]);
            else if (inRun == 7) --diagLeft;
        }
        g_sandMark = want;
        if (want) {
            HalfOpen();
            if (g_halfOpen) {
                ++g_halfDraws;
                g_halfBox.x0 = std::min(g_halfBox.x0, box.x0); g_halfBox.y0 = std::min(g_halfBox.y0, box.y0);
                g_halfBox.x1 = std::max(g_halfBox.x1, box.x1); g_halfBox.y1 = std::max(g_halfBox.y1, box.y1);
            }
        }
        else if (g_halfOpen) HalfClose();
    }
    {   // zskipkey.txt = a gpudraw key (hex): those batches are not drawn (to see what they are)
        static const u32 skipKey = [] { u32 v = 0; if (FILE* f = std::fopen("game:/zskipkey.txt", "rb")) { unsigned x; if (std::fscanf(f, "%x", &x) == 1) v = x; std::fclose(f); } return v; }();
        if (skipKey) {
            const BState& b = g_b.st;
            const u32 key = (u32)(b.spec >= 0 ? 1000 + b.spec : b.shader) << 16 ^ b.blendType << 12 ^ b.blendSrc << 8 ^ b.blendDst << 4 ^ b.stages;
            if (key == skipKey && IsCopyTex(b.xt[0])) { g_b.open = false; g_b.nverts = 0; g_b.idx.clear(); g_b.stat = nullptr; return; }
        }
        // zskipany.txt = the same, any texture (measuring: which object a costly key is)
        static const u32 skipAny = [] { u32 v = 0; if (FILE* f = std::fopen("game:/zskipany.txt", "rb")) { unsigned x; if (std::fscanf(f, "%x", &x) == 1) v = x; std::fclose(f); } return v; }();
        if (skipAny) {
            const BState& b = g_b.st;
            const u32 key = (u32)(b.spec >= 0 ? 1000 + b.spec : b.shader) << 16 ^ b.blendType << 12 ^ b.blendSrc << 8 ^ b.blendDst << 4 ^ b.stages;
            if (key == skipAny) { g_b.open = false; g_b.nverts = 0; g_b.idx.clear(); g_b.stat = nullptr; return; }
        }
    }
#ifdef XN_GPUDRAW
    static u32 drawNo = 0, lastFrame = ~0u;
    if (lastFrame != g_frame) { lastFrame = g_frame; drawNo = 0; }
    const u32 slot = g_frame % 3;
    const bool mark = g_gclkCur && g_inFrame && g_bcN[slot] + 2 <= kBc;
    if (!g_bc) g_bc = xsdk_gpu_alloc(3 * kBc * 16);
    if (mark) {
        const BState& b = g_b.st;
        g_bcInfo[slot][g_bcN[slot]] = BcInfo{(u32)(b.spec >= 0 ? 1000 + b.spec : b.shader) << 16 ^ b.blendType << 12 ^ b.blendSrc << 8 ^ b.blendDst << 4 ^ b.stages, g_b.nverts, drawNo, b.xt[0]};
        xsdk_gpu_write_clock(xsdk_gpu_address(g_bc) + (slot * kBc + g_bcN[slot]++) * 16, true);
    }
    ++drawNo;
#endif
    EmitBatchBody();
#ifdef XN_GPUDRAW
    if (mark) xsdk_gpu_write_clock(xsdk_gpu_address(g_bc) + (slot * kBc + g_bcN[slot]++) * 16, true);
#endif
    ++g_perf.emits;
    g_perf.emitT += Ticks() - t0;
}
// the credits' soft shadows. The game adds one screen copy to the picture four times, whole screen quads a pixel
// and a half apart, each through a shader that picks the copy's channel: 5 ms of the GPU's 16. blur4.frag reads the four
// at once: its constants from the quads' matrices. False: not that, or not sure: drawn as it is. zblur40.txt: off.
bool Blur4(float k[5][4]) {
    const BState& b = g_b.st;
    if (g_b.stat || g_b.nverts != 16 || g_b.idx.size() != 24 || g_quadSame != 4 || g_halfOpen || b.flat || b.nind || b.stages != 1 || b.spec < 0 ||
        b.xt[0] != &g_copyPool[kGpuCopyTextures] || b.blendType != GX_BM_BLEND || b.blendSrc != GX_BL_ONE || b.blendDst != GX_BL_ONE ||
        kSpec[b.spec].hash != 0x279ffcb9b877d158ull || g_b.vc[40][3] != 0.f) return false;
    static const bool off = [] { FILE* f = std::fopen("game:/zblur40.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off) return false;
    const float* const sw = b.c[kTevSwapTex];
    if (!(sw[0] >= 0.f && sw[0] <= 3.f) || sw[1] != sw[0] || sw[2] != sw[0] || sw[3] != sw[0]) return false;
    const GpuCopy* copy = nullptr;
    for (const GpuCopy& c : g_gpuCopies) if (c.pool == kGpuCopyTextures && (!copy || c.frame >= copy->frame)) copy = &c;
    if (!copy) return false;
    const float* const k40 = g_b.vc[40];
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (u32 i = 0; i < 4; ++i) {
        const float x = (g_quadPos[i][0] - k40[0]) * k40[1], y = (g_quadPos[i][1] - k40[0]) * k40[1];
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    const float* m[4];
    for (u32 q = 0; q < 4; ++q) {
        const float e = g_quadE[q] + k40[2] + .5f;
        if (!(e >= 0.f && e < (float)kPal)) return false;
        m[q] = g_pal[(u32)e];
        if (m[q][0] != m[0][0] || m[q][5] != m[0][5] || m[q][1] != 0.f || m[q][4] != 0.f) return false;
    }
    const float w = m[0][0] * (x1 - x0), h = m[0][5] * (y1 - y0);
    if (!(w > 100.f && h > 100.f)) return false;
    std::memcpy(k[0], b.c[kTevUv], 16);
    float* const off3[3] = {&k[1][0], &k[1][2], &k[2][0]};
    for (u32 q = 1; q < 4; ++q) {   // a quad further right shows what is further left; further up, what is below
        const float du = -(m[q][3] - m[0][3]) / w, dv = (m[q][7] - m[0][7]) / h;
        if (!(du > -.02f && du < .02f && dv > -.02f && dv < .02f)) return false;
        off3[q - 1][0] = du * k[0][0]; off3[q - 1][1] = dv * k[0][1];
    }
    k[2][2] = k[2][3] = 0.f;
    k[3][0] = copy->u0 + .5f / kTargetW; k[3][1] = copy->v0 + .5f / kTargetRows;
    k[3][2] = copy->u0 + copy->du - .5f / kTargetW; k[3][3] = copy->v0 + copy->dv - .5f / kTargetRows;
    for (u32 j = 0; j < 4; ++j) k[4][j] = j == (u32)(sw[0] + .5f) ? 1.f : 0.f;
    static int have = -1;
    if (have < 0) have = NT_SUCCESS(xsdk_shader_load(&g_blur4Ps, blur4_frag.container, blur4_frag.container_bytes));
    static u32 said;
    if (have && said++ < 1) xsdk_log_write("nsmbw360: gx: shadow blur in one pass: shifts %.5f %.5f, %.5f %.5f, %.5f %.5f; channel %.0f; uv %.4f %.4f %.4f %.4f edges %.4f %.4f %.4f %.4f",
        k[1][0], k[1][1], k[1][2], k[1][3], k[2][0], k[2][1], sw[0], k[0][0], k[0][1], k[0][2], k[0][3], k[3][0], k[3][1], k[3][2], k[3][3]);
    return have == 1;
}
void EmitBatchBody() {
    g_b.open = false;
    const BState& b = g_b.st;
    const DlRun* const stat = g_b.stat;
    const u32 n = g_b.nverts;
    float blurK[5][4];
    const bool blur4 = Blur4(blurK);
    const u32 ni = stat ? stat->nidx : blur4 ? 6u : (u32)g_b.idx.size();
    struct Clear { ~Clear() { g_b.idx.clear(); g_b.nverts = 0; g_b.stat = nullptr; } } clear;
    if (!g_inFrame || n == 0 || ni == 0) return;
    // maxdraws.txt beside the .xex (diagnosis): "<N>" or "<N> <M>": in the frames the dump takes, draw only the Nth up to M-th batch.
    static u32 limLo = 0, limHi = ~0u;
    static bool limRead;
    if (!limRead) { limRead = true; FILE* f = std::fopen("game:\\maxdraws.txt", "rb"); if (f) { unsigned a = 0, b = 0; char buf[64] = {}; std::fread(buf, 1, 63, f); std::fclose(f); int k = std::sscanf(buf, "%u %u", &a, &b); if (k == 1) limHi = a; else if (k == 2) { limLo = a; limHi = b; } } }
    if (g_diagFrame && (g_draws < limLo || g_draws >= limHi)) { ++g_draws; return; }
    const u32 bytes = n * kVertexFloats * 4;
    const u32 ibytes = (ni * 2 + 31) & ~31u;
    const u32 ibase = g_b.vbase + bytes;
    const u32 tv0 = Ticks();
    if (!stat) {
        volatile uint32_t* di = g_ring + ibase / 4;
        const u32* ix = g_b.idx.data();
        for (u32 k = 0; k + 1 < ni; k += 2) di[k / 2] = (ix[k] << 16) | ix[k + 1];
        if (ni & 1) di[ni / 2] = ix[ni - 1] << 16;
    }
    g_perf.vtx += Ticks() - tv0;
    g_perf.idxWrite += Ticks() - tv0;
    const u32 tst0 = Ticks();
    const u32 addr = stat ? xsdk_gpu_address(g_dlMem) + stat->vpos : xsdk_gpu_address(g_ring) + g_b.vbase;
    if (!stat) {
        xsdk_gpu_invalidate(addr, bytes + ibytes);
        g_ringPos = (ibase + ibytes + 31) & ~31u;
    }
    const bool indexed = true;

    const u32 stages = b.stages;
    const bool texPal = g_b.vc[40][3] != 0.f;   // gxt.vert
    const u32 shaderKey = (b.spec >= 0 ? 1000u + (u32)b.spec : b.shader + 1) + (texPal ? 100000u : 0u);
    if (g_stateDirty || shaderKey != g_lastStages) {
        xsdk_gpu_set_shaders(texPal ? &g_vst : &g_vs, b.spec >= 0 ? &g_specPs[b.spec] : &g_ps[b.shader]);
        xsdk_built_shader_set_literals(texPal ? &gxt_vert : &gx_vert);
        xsdk_built_shader_set_literals(b.spec >= 0 ? kSpec[b.spec].shader : kFrag[b.shader]);
        g_lastStages = shaderKey;
    }
    // The samplers are 0 to 3 in each of gx1.frag to gx4.frag (gx_shaders.h); a shader reads only its stages'.
    static const u32 kSamplerSlot[kTevStages] = {GX8_FRAG_SAMPLER_0_0, GX8_FRAG_SAMPLER_0_1, GX8_FRAG_SAMPLER_0_2, GX8_FRAG_SAMPLER_0_3,
                                                 GX8_FRAG_SAMPLER_0_4, GX8_FRAG_SAMPLER_0_5, GX8_FRAG_SAMPLER_0_6, GX8_FRAG_SAMPLER_0_7};
    for (u32 i = 0; i < stages; ++i) xsdk_gpu_set_texture(kSamplerSlot[i], b.xt[i], &g_samplers[b.ws[i]][b.wt[i]][b.nf[i]]);
    // The constants only when they changed since the last batch (or anything may have clobbered them): 115 + 48
    // registers a batch were ~2.6 KB of packets each time.
    {
        static SentRows<kTevConstants> pc;
        static SentRows<48> vc;
        if (g_stateDirty) { pc.Forget(); vc.Forget(); }
        TevRows(stages, [&](u32 first, u32 count) {
            pc.Put(b.c, first, count, [](u32 at, const float* v, u32 rows) { xsdk_gpu_set_pixel_constants(GX8_FRAG_PUSH + at, v, rows); });
        });
        vc.Put(g_b.vc, 0, 48, [](u32 at, const float* v, u32 rows) { xsdk_gpu_set_vertex_constants(GX_VERT_PUSH + at, v, rows); });
    }
    if (b.spec >= 0 && b.nind) {   // always: they sit where the other shaders keep their literals
        xsdk_gpu_set_pixel_constants(GX8_FRAG_PUSH + kTevConstants, &b.ind[0][0], kIndConstants);
        for (u32 j = 0; j < b.nind; ++j) xsdk_gpu_set_texture(b.stages + j, b.xi[j], &g_samplers[b.iws[j]][b.iwt[j]][b.inf[j]]);
        g_lastStages = ~0u;   // so the next shader sets its literals again
    }
    if (g_stateDirty) g_palUp = 0;
    if (g_palUp < g_palN) {
        xsdk_gpu_set_vertex_constants(GX_VERT_PUSH + kPalBase + g_palUp * 3, &g_pal[g_palUp][0], (g_palN - g_palUp) * 3);
        g_palUp = g_palN;
    }

    if (blur4) {
        xsdk_gpu_set_shaders(&g_vs, &g_blur4Ps);
        xsdk_built_shader_set_literals(&gx_vert);
        xsdk_built_shader_set_literals(&blur4_frag);
        xsdk_gpu_set_pixel_constants(BLUR4_FRAG_PUSH, &blurK[0][0], 5);
    }
    XsdkBlend bl = {};
    bl.color_source = bl.alpha_source = XSDK_BLEND_ONE;
    bl.color_dest = bl.alpha_dest = XSDK_BLEND_ZERO;
    bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD;
    bl.write_mask = b.wm;
    if (b.blendType == GX_BM_BLEND) {
        bl.color_source = bl.alpha_source = BlendFactor(b.blendSrc, true);
        bl.color_dest = bl.alpha_dest = BlendFactor(b.blendDst, false);
    } else if (b.blendType == GX_BM_SUBTRACT) {
        bl.color_dest = bl.alpha_dest = XSDK_BLEND_ONE;
        bl.color_op = bl.alpha_op = XSDK_BLEND_OP_REVERSE_SUBTRACT;
    }
    static XsdkBlendState bs;
    const u32 blendKey = b.wm | (b.blendType << 4) | (b.blendSrc << 8) | (b.blendDst << 12);
    if (g_stateDirty || blendKey != g_lastBlendKey) {
        xsdk_gpu_blend_state(&bs, &bl);
        xsdk_gpu_set_blend(&bs);
        g_lastBlendKey = blendKey;
    }
    static const bool sandRed = HalfFlag("game:/zsandopq.txt");
    if (sandRed && g_sandMark) {   // diagnosis: what the layer's batches draw, opaque, where they are
        XsdkBlend hb = {};
        hb.color_source = hb.alpha_source = XSDK_BLEND_ONE; hb.color_dest = hb.alpha_dest = XSDK_BLEND_ZERO;
        hb.color_op = hb.alpha_op = XSDK_BLEND_OP_ADD; hb.write_mask = 0xF;
        xsdk_gpu_blend_state(&bs, &hb); xsdk_gpu_set_blend(&bs); g_lastBlendKey = ~0u;
    }
    static const bool hNoBlend = HalfFlag("game:/zhalfnb.txt"), hNoDepth = HalfFlag("game:/zhalfnd.txt");
    if (g_halfOpen && !hNoBlend) {
        XsdkBlend hb = {};
        hb.color_source = XSDK_BLEND_SRC_ALPHA; hb.color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
        hb.alpha_source = XSDK_BLEND_ONE; hb.alpha_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
        hb.color_op = hb.alpha_op = XSDK_BLEND_OP_ADD; hb.write_mask = 0xF;
        static const bool opaque = [] { FILE* f = std::fopen("game:/zhalfopq.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (opaque) { hb.color_source = hb.alpha_source = XSDK_BLEND_ONE; hb.color_dest = hb.alpha_dest = XSDK_BLEND_ZERO; }
        xsdk_gpu_blend_state(&bs, &hb); xsdk_gpu_set_blend(&bs); g_lastBlendKey = ~0u;
    }
    if (b.flat) { bl = XsdkBlend{}; bl.color_source = bl.alpha_source = XSDK_BLEND_ONE; bl.color_dest = bl.alpha_dest = XSDK_BLEND_ZERO;
                  bl.color_op = bl.alpha_op = XSDK_BLEND_OP_ADD; bl.write_mask = 0xF; xsdk_gpu_blend_state(&bs, &bl); xsdk_gpu_set_blend(&bs); }
    XsdkDepthStencil ds = {};
    ds.depth_test = b.zTest;
    ds.depth_write = b.zTest && b.zWrite;
    ds.depth_compare = Compare(b.zFunc);
    static XsdkDepthStencilState dss;
    if (b.flat || (g_halfOpen && !hNoDepth)) ds = XsdkDepthStencil{};
    const u32 depthKey = (b.zTest ? 1u : 0u) | (b.zWrite ? 2u : 0u) | (b.zFunc << 4) | (b.flat ? 0x100u : 0u) | (g_halfOpen ? 0x200u : 0u);
    if (g_stateDirty || depthKey != g_lastDepthKey || b.flat) {
        xsdk_gpu_depth_stencil_state(&dss, &ds);
        xsdk_gpu_set_depth_stencil(&dss);
        g_lastDepthKey = depthKey;
    }
    // Face culling (GX: counter-clockwise faces are front) and the scissor box, in target pixels.
    static const bool noCull = [] { FILE* f = std::fopen("game:\\nocull.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (g_stateDirty || b.cull != g_lastCull) {
        XsdkRaster rs = {};
        rs.cull = noCull ? XSDK_CULL_NONE : b.cull == 1 ? XSDK_CULL_FRONT : b.cull == 2 ? XSDK_CULL_BACK : XSDK_CULL_NONE;
        rs.front_clockwise = kFrontClockwise;
        rs.fill = XSDK_FILL_SOLID;
        XsdkRasterState rst;
        xsdk_gpu_raster_state(&rst, &rs);
        xsdk_gpu_set_raster(&rst);
        g_lastCull = b.cull;
    }
    if (g_halfOpen) g_lastSc[0] = -99999;
    if (g_stateDirty || b.sc[0] != g_lastSc[0] || b.sc[1] != g_lastSc[1] || b.sc[2] != g_lastSc[2] || b.sc[3] != g_lastSc[3]) {
        static const bool ns = HalfFlag("game:/zhalfns.txt");
        if (g_halfOpen && !ns) xsdk_gpu_set_scissor((u32)b.sc[0] / 2, (u32)b.sc[1] / 2, (u32)(b.sc[2] - b.sc[0] + 1) / 2, (u32)(b.sc[3] - b.sc[1] + 1) / 2);
        else xsdk_gpu_set_scissor((u32)b.sc[0], (u32)b.sc[1], (u32)(b.sc[2] - b.sc[0]), (u32)(b.sc[3] - b.sc[1]));
        for (int i = 0; i < 4; ++i) g_lastSc[i] = b.sc[i];
    }
    g_stateDirty = false;
    g_perf.state += Ticks() - tst0;
    xsdk_gpu_set_vertices(0, addr, bytes);
    if (indexed) xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_LIST, addr + bytes, ni, false);
    else xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, ni);
    if (blur4) { g_stateDirty = true; g_lastStages = ~0u; }   // its constants lie over the other shaders'
    ++g_draws;
}

bool RingLoop() {
    static const bool v = [] { FILE* f = std::fopen("game:\\zringloop.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    return v;
}
void DlFinishRecord();
// draw states kept across frames (the maps rebuilt ~490 a frame, ~10 us each on the GX worker): by a hash of
// the GX state they are built from. The textures are looked up again on every use; a draw with a screen copy or
// indirect texturing is always built. zdscache0.txt: off.
struct DsCache { u64 key; BState st; };
DsCache* g_dsc = nullptr;

u64 HashState(const char* p, size_t bytes, u64 h) {
    const u32* w = reinterpret_cast<const u32*>(p);
    u64 a = h, b = 0x9E3779B97F4A7C15ull;
    size_t n = bytes / 4, i = 0;
    for (; i + 1 < n; i += 2) { a = (a ^ w[i]) * 0x100000001b3ull; b = (b ^ w[i + 1]) * 0xff51afd7ed558ccdull; }
    if (i < n) a = (a ^ w[i]) * 0x100000001b3ull;
    return a ^ (b >> 1) ^ (b << 31);
}
void AddDraw() {
    if (g_recOn) DlFinishRecord();
    struct Timed { u32 t0 = Ticks(); ~Timed() { const u32 d = Ticks() - t0; g_perf.flush += d; if (!g_inDl) g_perf.flushOut += d; } } timed;
    Commit();
    if (g_verts.empty() && !g_rawN) { g_pendIdx.clear(); g_usePend = false; return; }
    if (!g_rawN && g_palN + 16 > kPal) { EmitBatch(); g_palN = 1; g_palUp = 1; std::memset(g_palOf, 0, sizeof g_palOf); }
    ++g_perf.adds;
    if (g_aaOn && !g_aaDone && g_inFrame && s.vpX == 0.f && s.vpY == 0.f && s.vpW > 600.f && s.vpH > 400.f) {
        const bool layout = s.ortho && !s.zTest && std::fabs(s.proj[0] - 1.f / 304.f) < 1e-5f && std::fabs(s.proj[5] - 1.f / 228.f) < 1e-5f;
        if (!layout) g_aaScene = true;
        else if (g_aaScene) { EmitBatch(); AaPass(); }
    }
    BeginFrame();
    struct ClearVerts { ~ClearVerts() { g_verts.clear(); g_rawN = 0; g_pendIdx.clear(); g_usePend = false; } } clearVerts;
    if (!g_inFrame) return;
    // The primitive as a triangle list (lines and points aren't drawn).
    static std::vector<u32> idx;
    idx.clear();
    const u32 n = g_rawN ? g_rawN : (u32)g_verts.size();
    if (g_stat) {}                                       // its indices are in GPU memory
    else if (g_usePend && g_rawN) idx.swap(g_pendIdx);   // merged draws: their lists, built as they were decoded
    else AppendPrimIdx(idx, g_prim, 0, n);
    if ((idx.empty() && !g_stat) || s.cull == 3) return;   // GX_CULL_ALL draws nothing
    static Vtx dbgV;
    if (g_diagFrame && !g_rawN) dbgV = g_verts[0];
    // maxstages.txt beside the .xex (diagnosis): "<N>" caps the TEV stages drawn.
    static const u32 maxStages = [] { FILE* f = std::fopen("game:\\maxstages.txt", "rb"); u32 v = 0; if (f) { char b[16] = {}; std::fread(b, 1, 15, f); std::fclose(f); v = (u32)std::atoi(b); } return v; }();
    struct Cap { u32 saved = s.numTev; ~Cap() { s.numTev = saved; } } cap;
    if (maxStages && s.numTev > maxStages) s.numTev = maxStages;
    const u32 tst0 = Ticks();
    // The GPU state this draw needs: the last draw's when nothing it is built from changed (most draws).
    static BState ns;
    static u32 nsGen = 0, nsFrame = ~0u, nsEpoch = ~0u, nsEfbH = 0;
    alignas(16) static char nsSnap[sizeof(State)], tlSnap[sizeof g_bpTlutFor];
    static bool snBr = false;
    static_assert(offsetof(State, scBrDirty) % 4 == 0 && sizeof g_bpTlutFor % 4 == 0);
    const char* const r0 = reinterpret_cast<const char*>(&s.maps);
    const size_t rl = reinterpret_cast<const char*>(&s.scBrDirty + 1) - r0;
    const size_t ra = reinterpret_cast<const char*>(&s.tev[0]) - r0, rb = reinterpret_cast<const char*>(&s.tev[kTevStages]) - r0,
                 rc = reinterpret_cast<const char*>(&s.numTev) - r0;
    // Indirect texturing's registers: a hash, 0 when the draw doesn't use it.
    u64 indRegs = 0;
    const u32 nind = std::min<u32>(s.bp[0] >> 16 & 7, 4);
    if (nind) {
        bool any = false;
        for (u32 i = 0; i < s.numTev && i < kTevStages; ++i) any |= (s.bp[0x10 + i] & 0x1FFE00) != 0 && (s.bp[0x10 + i] & 3) < nind;
        if (any) {
            indRegs = 0xcbf29ce484222325ull ^ nind;
            auto mix = [&](u32 v) { indRegs = (indRegs ^ v) * 0x100000001b3ull; };
            for (u32 r = 0x06; r <= 0x0E; ++r) mix(s.bp[r]);
            for (u32 i = 0; i < kTevStages; ++i) mix(s.bp[0x10 + i]);
            mix(s.bp[0x25]); mix(s.bp[0x26]); mix(s.bp[0x27]);
            for (u32 r = 0x30; r <= 0x3F; ++r) mix(s.bp[r]);
            indRegs |= 1;
        }
    }
    static u64 nsInd = 0;
    const bool hit = nsInd == indRegs && nsFrame == g_frame && nsEpoch == g_copyEpoch && nsEfbH == s.efbH &&
                     Same(nsSnap + rc, r0 + rc, (rl - rc) & ~size_t(3)) && Same(nsSnap, r0, rb) &&
                     s.scBrDirty == snBr && Same(tlSnap, g_bpTlutFor, sizeof g_bpTlutFor);
    (void)ra;
    if (!hit) {
    static const bool dscOff = [] { FILE* f = std::fopen("game:/zdscache1.txt", "rb"); if (f) std::fclose(f); return f == nullptr; }();   // opt-in (no frame gain seen on the maps)
    DsCache* dce = nullptr; u64 dch = 0; bool dscHit = false;
    static const bool dscAb = [] { FILE* f = std::fopen("game:/zdscab.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();   // A/B: off every other 600 frames
    if (!dscOff && !indRegs && !(dscAb && (g_frame / 600) & 1)) {
        if (!g_dsc) g_dsc = static_cast<DsCache*>(std::calloc(512, sizeof(DsCache)));
        if (g_dsc) {
            dch = HashState(r0, rl & ~size_t(3), 0xcbf29ce484222325ull ^ (s.scBrDirty ? 7u : 0u) ^ ((u64)s.efbH << 40));
            dch = HashState(reinterpret_cast<const char*>(g_bpTlutFor), sizeof g_bpTlutFor, dch) | 1;
            dce = &g_dsc[(dch ^ dch >> 23) & 511];
            if (dce->key == dch) {
                CopyBState(ns, dce->st);
                dscHit = true;
                for (u32 i = 0; i < ns.stages && dscHit; ++i) {
                    const u32 map = i < s.numTev ? s.tev[i].texMap : (u32)GX_TEXMAP_NULL;
                    const TexObj* tex = map < GX_MAX_TEXMAP ? &s.maps[map] : nullptr;
                    float uv[4] = {1.f, 1.f, 0.f, 0.f};
                    bool gc = false; u32 chn = 4;
                    ns.xt[i] = tex ? Texture(*tex, uv, &gc, &chn) : &g_white;
                    if (gc) dscHit = false;   // a copy now: built
                }
            }
        }
    }
    if (dscHit) {
        ++g_dscHits;
        g_alphaActive = AlphaTestActive(s.alphaComp, s.alphaComp1, s.alphaOp);
        g_indDesc[0] = 0; g_indKey = 0; nsInd = indRegs;
        std::memcpy(nsSnap, r0, rl); snBr = s.scBrDirty; std::memcpy(tlSnap, g_bpTlutFor, sizeof g_bpTlutFor);
        nsFrame = g_frame; nsEpoch = g_copyEpoch; nsEfbH = s.efbH; ++nsGen;
    } else {
    ++g_dscMiss;
    std::memset(BTail(ns), 0, sizeof ns - kBTail);
    float (*c)[4] = ns.c;
    { const u32 tb = Ticks(); BuildTev(c); g_bsplit[0] += Ticks() - tb; }
    // gxflat.txt beside the .xex (diagnosis): every draw as its rasterised colour, opaque, no blending or depth.
    static const bool flat = [] { FILE* f = std::fopen("game:\\gxflat.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (flat) {
        static bool said;
        if (!said) { said = true; xsdk_log_write("nsmbw360: gx: flat mode (gxflat.txt)"); }
        FlatTev(c);
    }
    const u32 stages = std::min<u32>(std::max<u32>(s.numTev, 1), kTevStages);
    ns.stages = stages;
    ns.flat = flat;
    {   // a stage that compares: the shader with the compare modes
        bool cmp = false;
        for (u32 i = 0; i < stages && i < s.numTev; ++i) cmp |= s.tev[i].cOp >= 8 || s.tev[i].aOp >= 8;
        ns.shader = stages - 1 + (cmp && !flat ? 8 : 0);
    }
    bool anyCopy = false;
    for (u32 i = 0; i < stages; ++i) {
        const u32 map = i < s.numTev ? s.tev[i].texMap : (u32)GX_TEXMAP_NULL;
        const TexObj* tex = map < GX_MAX_TEXMAP ? &s.maps[map] : nullptr;
        float* uv = c[kTevUv + i];
        uv[0] = uv[1] = 1.f; uv[2] = uv[3] = 0.f;
        bool gpuCopy = false;
        u32 copyChan = 4;
        const u32 tt0 = Ticks();
        const XsdkTexture* xt = tex ? Texture(*tex, uv, &gpuCopy, &copyChan) : &g_white;
        g_bsplit[1] += Ticks() - tt0;
        // A one-channel copy: that channel in all four, as the game's I8 texture reads.
        if (gpuCopy && copyChan < 4) for (u32 j = 0; j < 4; ++j) c[kTevSwapTex + i][j] = (float)copyChan;
        anyCopy |= gpuCopy;
        u32 ws = tex ? std::min<u32>(tex->wrapS, 2) : 0, wt = tex ? std::min<u32>(tex->wrapT, 2) : 0;
        float* sel = c[kTevUvSel + i];
        sel[0] = sel[1] = sel[2] = sel[3] = 0.f;
        sel[i < s.numTev && s.tev[i].texCoord < 4 ? s.tev[i].texCoord : 0] = 1.f;
        float* wrap = c[kTevUvWrap + i];
        wrap[0] = wrap[1] = wrap[2] = 0.f; wrap[3] = 1.f;
        if (gpuCopy) {
            // A rectangle of g_copyTex: the texture's own wrap in the shader, the sampler clamped to the big one.
            (tex->wrapS == GX_REPEAT ? wrap[1] : wrap[0]) = 1.f;
            // The clamp half a target pixel inside the rectangle (uv[0..1] is its size in g_copyTex).
            const float e = tex->w <= 64 && tex->h <= 64 ? 0.5f / std::min(tex->w, tex->h)   // the Wii's outermost texel centres
                                                           : 0.5f / std::max(1.f, std::min(uv[0] * kTargetW, uv[1] * kTargetRows));
            wrap[2] = e; wrap[3] = 1.f - 2.f * e;
            ws = wt = 0;
            float* virt = c[kTevVirt + i];
            virt[0] = tex->w; virt[1] = tex->h;
            const GpuCopy* const gc = FindGpuCopy(tex->data);
            virt[2] = gc && (gc->keep || gc->full) ? 0.f : 1.f;   // a kept copy at the target's own resolution
        }
        static const bool clampAll = [] { FILE* f = std::fopen("game:\\clampall.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (clampAll) ws = wt = 0;
        static const bool clampNrm = [] { FILE* f = std::fopen("game:\\clampnrm.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (clampNrm && i < s.numTev && s.texGen[s.tev[i].texCoord & 7].row == 1) ws = wt = 0;
        if (g_diagFrame && g_frame + 1 == 900 && g_draws >= 440 && tex && tex->w == 32 && tex->h == 32 && tex->fmt == GX_TF_RGBA8) {
            static const void* seen[8]; static u32 nseen;
            bool dup = false; for (u32 k = 0; k < nseen; ++k) dup |= seen[k] == tex->data;
            if (!dup && nseen < 8) {
                seen[nseen] = tex->data;
                static std::vector<u32> tmpDec; Decode(*tex, nullptr, tmpDec);
                char path[64]; std::snprintf(path, sizeof path, "cache:\m32_%u_%p.raw", nseen++, tex->data);
                if (FILE* f = std::fopen(path, "wb")) { std::fwrite(tmpDec.data(), 4, 1024, f); std::fclose(f); }
                xsdk_log_write("nsmbw360: gx: dumped 32x32 texture %s (draw %u, stage %u)", path, g_draws, i);
            }
        }
        ns.xt[i] = xt; ns.ws[i] = ws; ns.wt[i] = wt;
        { static const bool noNear = [] { FILE* f = std::fopen("game:\\znonear.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }(); static const bool allNear = [] { FILE* f = std::fopen("game:\\zallnear.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
          static u32 cnt, cntNear; ++cnt; if (tex && tex->nearest) ++cntNear; if (cnt == 100000) xsdk_log_write("nsmbw360: gx: nearest textures %u of %u uses", cntNear, cnt);
          ns.nf[i] = (tex && !gpuCopy && (tex->nearest || allNear) && !noNear) ? 1u : 0u; }
    }
    static const bool noLite = [] { FILE* f = std::fopen("game:\\znolite.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (!anyCopy && !noLite) ns.shader += 16;
    g_alphaActive = AlphaTestActive(s.alphaComp, s.alphaComp1, s.alphaOp);
    static const bool noInd = [] { FILE* f = std::fopen("game:\\zind0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    g_indDesc[0] = 0;
    g_indKey = 0;
    nsInd = indRegs;
    if (indRegs && !noInd) {
        // The matrices: 11-bit signed elements over 1024, times 2^(scale - 17) texels.
        for (u32 m = 0; m < 3; ++m) {
            const u32 r0 = s.bp[6 + 3 * m], r1 = s.bp[7 + 3 * m], r2 = s.bp[8 + 3 * m];
            const int scale = (int)(Bits(r0, 22, 2) | Bits(r1, 22, 2) << 2 | Bits(r2, 22, 2) << 4) - 17;
            const float k = std::ldexp(1.f / 1024.f, scale);
            auto el = [&](u32 r, u32 sh) { return (float)((s32)(Bits(r, sh, 11) << 21) >> 21) * k; };
            const u32 rr[3] = {r0, r1, r2};
            for (int j = 0; j < 3; ++j) { ns.ind[2 * m][j] = el(rr[j], 0); ns.ind[2 * m + 1][j] = el(rr[j], 11); }
        }
        for (u32 i = 0; i < stages; ++i) {
            const u32 tc = s.tev[i].texCoord & 7, map = s.tev[i].texMap;
            const bool has = i < s.numTev && map < GX_MAX_TEXMAP && s.maps[map].data;
            const float tw = has ? s.maps[map].w : 1.f, th = has ? s.maps[map].h : 1.f;
            ns.ind[6 + i][0] = has ? (float)(Bits(s.bp[0x30 + 2 * tc], 0, 16) + 1) : 1.f;
            ns.ind[6 + i][1] = has ? (float)(Bits(s.bp[0x31 + 2 * tc], 0, 16) + 1) : 1.f;
            ns.ind[6 + i][2] = 1.f / tw; ns.ind[6 + i][3] = 1.f / th;
        }
        int pos = std::snprintf(g_indDesc, sizeof g_indDesc, "#");
        bool used = false;
        for (u32 i = 0; i < stages; ++i) {
            u32 cmd = i < s.numTev ? s.bp[0x10 + i] & 0x1FFFFF : 0;
            if (!(cmd & 0x1FFE00)) cmd = 0;
            if (cmd && (cmd & 3) >= std::min<u32>(nind, 2)) {
                static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: indirect stage %u of %u not drawn", (unsigned)(cmd & 3), (unsigned)nind);
                cmd = 0;
            }
            if (cmd >> 11 & 3) { static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: dynamic indirect matrix not drawn (%06X)", (unsigned)cmd); }
            if (cmd & 0x180) { static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: indirect bump alpha not drawn (%06X)", (unsigned)cmd); }
            used |= cmd != 0;
            pos += std::snprintf(g_indDesc + pos, sizeof g_indDesc - pos, i ? ".%x" : "%x", (unsigned)cmd);
        }
        std::snprintf(g_indDesc + pos, sizeof g_indDesc - pos, ":%x", (unsigned)(s.bp[0x27] & 0xFFF));
        if (!used) g_indDesc[0] = 0;
        else {
            g_indKey = Fnv64(g_indDesc);
            ns.nind = std::min<u32>(nind, 2);
            for (u32 j = 0; j < 2; ++j) {
                const u32 map = Bits(s.bp[0x27], 6 * j, 3), coord = Bits(s.bp[0x27], 6 * j + 3, 3);
                const TexObj& tex = s.maps[map];
                float uv[4] = {1, 1, 0, 0};
                bool copy = false;
                ns.xi[j] = j < nind && tex.data ? Texture(tex, uv, &copy, nullptr) : &g_white;
                ns.iws[j] = copy ? 0 : std::min<u32>(tex.wrapS, 2); ns.iwt[j] = copy ? 0 : std::min<u32>(tex.wrapT, 2);
                ns.inf[j] = !copy && tex.nearest ? 1 : 0;
                // Texels of the regular coordinate, down by the indirect scale, over the indirect texture's size.
                const u32 ss = Bits(s.bp[0x25], 8 * j, 4), ts = Bits(s.bp[0x25], 8 * j + 4, 4);
                const float su = (float)(Bits(s.bp[0x30 + 2 * coord], 0, 16) + 1), sv = (float)(Bits(s.bp[0x31 + 2 * coord], 0, 16) + 1);
                float* k = ns.ind[6 + kTevStages + j];
                k[0] = su / (float)(1u << ss) / std::max<u32>(tex.w, 1) * uv[0];
                k[1] = sv / (float)(1u << ts) / std::max<u32>(tex.h, 1) * uv[1];
                k[2] = uv[2]; k[3] = uv[3];
            }
        }
    }
    { const u32 tsp = Ticks(); ns.spec = flat ? -1 : SpecFor(c, stages, ns.shader >= 16); g_bsplit[2] += Ticks() - tsp; }
    if (ns.spec >= 0 && g_alphaActive) {
        int lo, hi;
        if (AlphaRange(s.alphaComp, s.alphaRef, s.alphaComp1, s.alphaRef1, s.alphaOp, lo, hi)) {
            c[kTevAlphaRef][0] = ((float)lo - 0.5f) / 255.f; c[kTevAlphaRef][1] = ((float)hi + 0.5f) / 255.f;
        } else {
            static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: alpha test %u %u op %u %u %u isn't a range", s.alphaComp, (unsigned)s.alphaRef, s.alphaOp, s.alphaComp1, (unsigned)s.alphaRef1);
            ns.spec = -1;
        }
    }
    const u32 wm = (s.colorUpdate ? 0x7u : 0u) | (s.alphaUpdate ? 0x8u : 0u);
    ns.wm = wm; ns.blendType = s.blendType; ns.blendSrc = s.blendSrc; ns.blendDst = s.blendDst;
    ns.zTest = s.zTest; ns.zWrite = s.zWrite; ns.zFunc = s.zFunc; ns.cull = s.cull;
    static const bool noScissor = [] { FILE* f = std::fopen("game:\\noscissor.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    {
        s32 x0 = (s32)(kEfbOffsetX + kEfbScaleX * s.scX), x1 = (s32)(kEfbOffsetX + kEfbScaleX * (s.scX + s.scW) + 0.5f);
        s32 y0 = (s32)TargetRow((float)s.scY), y1 = (s32)(TargetRow((float)(s.scY + s.scH)) + 0.5f);
        x0 = std::max<s32>(x0, 0); y0 = std::max<s32>(y0, 0);
        x1 = std::min<s32>(x1, kTargetW); y1 = std::min<s32>(y1, kTargetRows);
        if (noScissor || x1 <= x0 || y1 <= y0) { x0 = 0; y0 = 0; x1 = kTargetW; y1 = kTargetRows; }
        ns.sc[0] = x0; ns.sc[1] = y0; ns.sc[2] = x1; ns.sc[3] = y1;
    }
    std::memcpy(nsSnap, r0, rl); snBr = s.scBrDirty; std::memcpy(tlSnap, g_bpTlutFor, sizeof g_bpTlutFor);
    nsFrame = g_frame; nsEpoch = g_copyEpoch; nsEfbH = s.efbH; ++nsGen;
    if (dce && !anyCopy && !ns.flat && !ns.nind) { dce->key = dch; CopyBState(dce->st, ns); }
    ++g_perf.builds;
    g_perf.buildT += Ticks() - tst0;
    }
    }
    g_perf.state += Ticks() - tst0;
    const TevStage& st = s.tev[0];
    const u32 wm = ns.wm;
    (void)st; (void)wm;
    // The transform: on the GPU (gx.vert's constants) unless a texture coordinate needs what the shader lacks.
    SetupViewportConstants();
    g_coordMask = 0;
    for (u32 i = 0; i < s.numTev && i < kTevStages; ++i)
        if (s.tev[i].texMap < GX_MAX_TEXMAP) g_coordMask |= 1u << (s.tev[i].texCoord < 4 ? s.tev[i].texCoord : 0);
    if (indRegs)
        for (u32 j = 0; j < std::min<u32>(nind, 2); ++j) { const u32 tc = Bits(s.bp[0x27], 6 * j + 3, 3); g_coordMask |= 1u << (tc < 4 ? tc : 0); }
    static const bool cpuXfOnly = [] { FILE* f = std::fopen("game:\\zcpuxf.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    bool gpuXf = !cpuXfOnly;
    for (u32 c = 0; c < 4 && gpuXf; ++c) {
        if (!(g_coordMask >> c & 1)) continue;
        const u32 row = s.texGen[c].row;
        if (!(row == 0 || row == 1 || (row >= 5 && row <= 8))) gpuXf = false;
        if (g_rawN) { /* per-vertex texture matrices: TexgenRaw below */ }
        else for (u32 i = 0; i < n && gpuXf; ++i) if (g_verts[i].texMtx[c] != 0xFF) gpuXf = false;
    }
    // Coordinates with a per-vertex texture matrix (raw draws): worked out on the CPU into their own slot, unless
    // another coordinate reads that slot as its source.
    const bool texPal = g_rawN && g_rawFmt.texMtxIdx && g_texGpu && gpuXf;
    u32 cpuCoords = g_rawN && g_rawFmt.texMtxIdx && !texPal ? g_rawFmt.texMtxMask & g_coordMask & 0xFu : 0u;
    if (gpuXf && cpuCoords)
        for (u32 c = 0; c < 4; ++c) {
            if (!(g_coordMask >> c & 1)) continue;
            const u32 row = s.texGen[c].row;
            if (row >= 5 && row <= 8 && (cpuCoords >> (row - 5) & 1) && (row - 5 != c || !(cpuCoords >> c & 1))) gpuXf = false;
            if ((cpuCoords >> c & 1) && row >= 5 && row <= 8 && row - 5 != c) gpuXf = false;
        }
    if (!gpuXf) cpuCoords = 0;
    if (gpuXf) { if (g_rawN) ++g_perf.pathRaw; else ++g_perf.pathFloat; }
    else {
        ++g_perf.pathCpu;
        for (u32 c = 0; c < 4; ++c) if (g_coordMask >> c & 1) { const u32 row = s.texGen[c].row; if (!(row == 0 || row == 1 || (row >= 5 && row <= 8))) ++g_perf.cpuWhy[0]; }
        if (g_rawN ? g_rawFmt.texMtxIdx : false) ++g_perf.cpuWhy[1];
        if (cpuXfOnly) ++g_perf.cpuWhy[2];
    }
    if (!gpuXf && g_stat) { ++g_perf.dropped; return; }   // can't happen: DlCanReplay
    if (!gpuXf && g_rawN) RawToVtx();   // the CPU transform reads floats
    // The rasterised colour: channel 0's material colour, or the vertex's.
    const bool noClr = !(g_rawN ? g_rawFmt.hasClr : g_verts[0].hasClr);
    const bool rgbReg = s.matSrc[0] == GX_SRC_REG || noClr, alphaReg = s.matSrcA == GX_SRC_REG || noClr;
    const bool fromReg[4] = {rgbReg, rgbReg, rgbReg, alphaReg};
    const bool matFromReg = rgbReg || alphaReg;            // some of it
    float matClr[4] = {1, 1, 1, 1};
    if (matFromReg) for (int c = 0; c < 4; ++c) matClr[c] = ColorOf(s.matColor[0], c);
    alignas(16) static float vcNew[48][4];
    std::memset(vcNew, 0, sizeof vcNew);
    if (gpuXf) {
        const float* p = s.proj;
        float q[4][4] = {};
        if (s.ortho) { q[0][0] = p[0]; q[0][3] = p[3]; q[1][1] = p[5]; q[1][3] = p[7]; q[2][2] = p[10]; q[2][3] = p[11]; q[3][3] = 1; }
        else { q[0][0] = p[0]; q[0][2] = p[2]; q[1][1] = p[5]; q[1][2] = p[6]; q[2][2] = p[10]; q[2][3] = p[11]; q[3][2] = -1; }
        for (int j = 0; j < 4; ++j) {
            vcNew[0][j] = q[0][j] * (g_vpSx / 2.f) + q[3][j] * g_vpOx;
            vcNew[1][j] = q[1][j] * g_vpSy + q[3][j] * g_vpOy;
            vcNew[2][j] = q[2][j] + q[3][j];
            vcNew[3][j] = q[3][j];
        }
        for (u32 c = 0; c < 4; ++c) {
            if (!(g_coordMask >> c & 1)) continue;
            float (*k)[4] = vcNew + 4 + 9 * c;
            const TexGen& tg = s.texGen[c];
            if (tg.row == 0) k[0][0] = 1; else if (tg.row == 1) k[0][1] = 1;
            else if (tg.row == 5) k[0][2] = 1; else if (tg.row == 6) k[0][3] = 1;
            else if (tg.row == 7) k[1][0] = 1; else k[1][1] = 1;
            if (tg.mtx < GX_IDENTITY) {
                const float* m = XfMtx(tg.mtx);
                for (int j = 0; j < 4; ++j) { k[2][j] = m[j]; k[3][j] = m[4 + j]; k[4][j] = tg.proj ? m[8 + j] : (j == 3 ? 1.f : 0.f); }
            } else {
                k[2][0] = 1; k[3][1] = 1;
                if (tg.proj) k[4][2] = 1; else k[4][3] = 1;
            }
            const bool post = s.dualTex && tg.post >= GX_PTTEXMTX0 && tg.post < GX_PTIDENTITY;
            k[5][0] = s.dualTex && tg.normalize ? 1.f : 0.f;
            k[5][1] = post ? 1.f : 0.f;
            k[5][2] = tg.proj || post ? 1.f : 0.f;
            if (texPal && (g_rawFmt.texMtxMask >> c & 1)) {   // its rows from each vertex's entry
                k[5][3] = tg.proj ? 2.f : 1.f;
                for (int j = 0; j < 4; ++j) { k[2][j] = k[3][j] = 0.f; k[4][j] = j == 3 ? 1.f : 0.f; }
            }
            if (post) {
                const float* m = &s.xfPost[((tg.post - GX_PTTEXMTX0) * 4) & 0xFF];
                for (int j = 0; j < 4; ++j) { k[6][j] = m[j]; k[7][j] = m[4 + j]; k[8][j] = m[8 + j]; }
            }
        }
    } else {
        // Clip coordinates and finished texture coordinates from the CPU: identity rows, pass-through coordinates.
        vcNew[0][0] = vcNew[1][1] = vcNew[2][2] = vcNew[3][3] = 1;
        for (u32 c = 0; c < 4; ++c) {
            float (*k)[4] = vcNew + 4 + 9 * c;
            if (c < 2) k[0][2 + c] = 1; else k[1][c - 2] = 1;
            k[2][0] = 1; k[3][1] = 1; k[4][3] = 1;
        }
    }
    // The raw components' magic numbers and scales (40-47): the display list's format for raw vertices, else floats.
    {
        float (*k)[4] = vcNew + 40;
        if (g_rawN && gpuXf) {
            const RawFmt& rf = g_rawFmt;
            k[0][0] = rf.pos[0]; k[0][1] = rf.pos[1];
            k[0][3] = texPal ? 1.f : 0.f;   // gxt.vert
            for (int c = 0; c < 4; ++c) { k[1][c] = rf.clrM[c]; k[2][c] = rf.clrS[c]; }
            k[3][0] = rf.nrm[0]; k[3][1] = rf.nrm[1];
            for (int c = 0; c < 4; ++c) { k[4][c] = rf.uvM[c]; k[5][c] = rf.uvS[c]; k[6][c] = rf.uvM[4 + c]; k[7][c] = rf.uvS[4 + c]; }
        } else {
            k[0][1] = 1;
            for (int c = 0; c < 4; ++c) { k[2][c] = 1; k[5][c] = 1; k[7][c] = 1; }
            k[3][1] = 1;
        }
        for (int c = 0; c < 4; ++c) if (fromReg[c]) { k[1][c] = 0; k[2][c] = 1; }   // the material colour, as floats
        static const bool noAmb = [] { FILE* f = std::fopen("game:\\znoamb.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (!noAmb) {
            // Enabled (bit 1), ambient from the register (bit 6 clear). The game loads no lights.
            if ((s.chanCtrl[0] & 0x42) == 2) for (int c = 0; c < 3; ++c) k[2][c] *= (float)(s.ambColor[0] >> (24 - 8 * c) & 0xFF) * (1.f / 255.f);
            if ((s.chanCtrl[2] & 0x42) == 2) k[2][3] *= (float)(s.ambColor[0] & 0xFF) * (1.f / 255.f);
        }
        if (g_stat) {
            k[0][2] = (float)g_statBase;
            if (matFromReg) {            // its vertices keep their own colours: the material's as a constant instead
                float* const add[4] = {&vcNew[5][2], &vcNew[5][3], &vcNew[14][2], &vcNew[14][3]};
                for (int c = 0; c < 4; ++c) if (fromReg[c]) { *add[c] = matClr[c] * k[2][c]; k[2][c] = 0; }
            }
        }
        for (u32 c = 0; c < 4; ++c) {
            if (!(cpuCoords >> c & 1)) continue;
            float (*g)[4] = vcNew + 4 + 9 * c;
            std::memset(g, 0, sizeof(float) * 4 * 9);
            if (c < 2) g[0][2 + c] = 1; else g[1][c - 2] = 1;
            g[2][0] = 1; g[3][1] = 1; g[4][3] = 1;
            float (*m)[4] = vcNew + (c < 2 ? 44 : 46);   // magic, then scale, of that slot's two components
            const u32 j = (c & 1) * 2;
            m[0][j] = m[0][j + 1] = 0.f; m[1][j] = m[1][j + 1] = 1.f;
        }
    }
    if (g_stat) {
        EmitBatch();
        CopyBState(g_b.st, ns);
        std::memcpy(g_b.vc, vcNew, sizeof vcNew);
        g_b.gen = nsGen;
        g_b.open = true;
        g_b.vbase = g_ringPos;
        g_b.nverts = n;
        g_b.stat = g_stat;
        EmitBatch();
        return;
    }
    // Same state as the open batch (and room in it): this draw joins it; else the batch goes out and this one starts the next.
    const bool room = g_b.open && !g_diagFrame && g_b.nverts + n <= 60000 && g_b.idx.size() + idx.size() <= 60000;
    const bool merge = room && (g_b.gen == nsGen || (Same(BTail(g_b.st), BTail(ns), sizeof ns - kBTail) && SameRows(g_b.st, ns))) &&
                       Same(g_b.vc, vcNew, sizeof vcNew);
    if (merge) { g_b.gen = nsGen; ++g_why[8]; }
    else {
        const BState& o = g_b.st;
        u32 w = 8;
        if (!g_b.open) w = 0;
        else if (!SameRows(o, ns)) w = 1;
        else if (std::memcmp(o.xt, ns.xt, sizeof o.xt) || std::memcmp(o.ws, ns.ws, sizeof o.ws) || std::memcmp(o.wt, ns.wt, sizeof o.wt)) w = 2;
        else if (o.wm != ns.wm || o.blendType != ns.blendType || o.blendSrc != ns.blendSrc || o.blendDst != ns.blendDst) w = 3;
        else if (o.zTest != ns.zTest || o.zWrite != ns.zWrite || o.zFunc != ns.zFunc) w = 4;
        else if (o.cull != ns.cull) w = 5;
        else if (std::memcmp(o.sc, ns.sc, sizeof o.sc)) w = 6;
        else w = 7;
        ++g_why[w];
        EmitBatch();
        CopyBState(g_b.st, ns);
        std::memcpy(g_b.vc, vcNew, sizeof vcNew);
        g_b.gen = nsGen;
        g_b.open = true;
        g_b.vbase = g_ringPos;
    }
    // Room in this frame's part of the ring: the batch's vertices, these, and the batch's indices after them.
    const u32 slotEnd = g_frameStart + kRingBytes / 3;
    auto fits = [&] { return g_b.vbase + (g_b.nverts + n) * kVertexFloats * 4 + (u32)(g_b.idx.size() + idx.size()) * 2 + 64 <= slotEnd; };
    if (!fits() && g_b.nverts) { EmitBatch(); g_b.open = true; g_b.vbase = g_ringPos; }
    if (!fits()) { ++g_perf.dropped; return; }
    // Each vertex transformed once (a quad is 4 for its 6 indices), straight into the ring.
    const u32 tv0 = Ticks();
    float* const out = reinterpret_cast<float*>(const_cast<uint32_t*>(g_ring)) + g_b.vbase / 4 + (size_t)g_b.nverts * kVertexFloats;
    const Vtx* vv = g_verts.data();
    static double chunk[64 * kVertexFloats / 2];   // cached: Transform writes here in any order
    float* const cf = reinterpret_cast<float*>(chunk);
    volatile double* const ring = reinterpret_cast<volatile double*>(out);
    if (g_rawN && gpuXf && cpuCoords) {
        const u32 tx0 = Ticks();
        const RawFmt& rf = g_rawFmt;
        const bool dual = s.dualTex;
        float* const wf0 = reinterpret_cast<float*>(g_raw.data());
        const u32* const tmv = g_rawTexMtx.data();
        // A coordinate at a time (none of them reads another's slot: the checks above), its texgen's choices outside
        // the loop, the matrix copied once while it repeats.
        for (u32 c = 0; c < 4; ++c) {
            if (!(cpuCoords >> c & 1)) continue;
            const TexGen tg = s.texGen[c];
            const bool norm = dual && tg.normalize;
            const float* const post = dual && tg.post >= GX_PTTEXMTX0 && tg.post < GX_PTIDENTITY ? &s.xfPost[((tg.post - GX_PTTEXMTX0) * 4) & 0xFF] : nullptr;
            const bool postOne = post && post[8] == 0.f && post[9] == 0.f && post[10] == 0.f && post[11] == 1.f;
            const bool divide = post ? !postOne : tg.proj;
            u32 src = 0, nin = 3;
            float M[3], S[3];
            if (tg.row == 0) { src = 0; for (int j = 0; j < 3; ++j) { M[j] = rf.pos[0]; S[j] = rf.pos[1]; } }
            else if (tg.row == 1) { src = 8; for (int j = 0; j < 3; ++j) { M[j] = rf.nrm[0]; S[j] = rf.nrm[1]; } }
            else { const u32 sl = (tg.row - 5) * 2; src = 12 + sl; nin = 2; M[0] = rf.uvM[sl]; M[1] = rf.uvM[sl + 1]; S[0] = rf.uvS[sl]; S[1] = rf.uvS[sl + 1]; M[2] = 0; S[2] = 0; }
            u32 lastM = ~0u;
            bool ident = true;
            const bool joined = post && !norm;
            static float joinedMtx[64][12];
            u64 joinedHave = 0;
            float m[12] = {};
            for (u32 i = 0; i < n; ++i) {
                float* const wf = wf0 + (size_t)i * kVertexFloats;
                const float i0 = (wf[src] - M[0]) * S[0], i1 = (wf[src + 1] - M[1]) * S[1];
                const float i2 = nin == 3 ? (wf[src + 2] - M[2]) * S[2] : 1.f;
                const u32 tmi = (tmv[i] >> (8 * c)) & 0xFF;
                const u32 mtx = tmi != 0xFF ? tmi : tg.mtx;
                if (joined) {
                    const u32 slot = mtx >= GX_IDENTITY ? 63u : mtx & 63u;
                    const float* const q = joinedMtx[slot];
                    if (!(joinedHave >> slot & 1)) {   // post * m (its third row 0 0 0 1 unless the texgen is projected)
                        joinedHave |= 1ull << slot;
                        float x[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                        if (mtx < GX_IDENTITY) { const float* const y = XfMtx(mtx); for (int j = 0; j < 12; ++j) x[j] = y[j]; }
                        if (!tg.proj) { x[8] = x[9] = x[10] = 0.f; x[11] = 1.f; }
                        for (int r = 0; r < 3; ++r)
                            for (int j = 0; j < 4; ++j)
                                joinedMtx[slot][4 * r + j] = post[4 * r] * x[j] + post[4 * r + 1] * x[4 + j] + post[4 * r + 2] * x[8 + j] + (j == 3 ? post[4 * r + 3] : 0.f);
                    }
                    float o0 = q[0] * i0 + q[1] * i1 + q[2] * i2 + q[3], o1 = q[4] * i0 + q[5] * i1 + q[6] * i2 + q[7];
                    if (divide) {
                        const float o2 = q[8] * i0 + q[9] * i1 + q[10] * i2 + q[11];
                        if (std::fabs(o2) > 1e-6f) { const float r = 1.f / o2; o0 *= r; o1 *= r; }
                    }
                    wf[12 + 2 * c] = o0; wf[13 + 2 * c] = o1;
                    continue;
                }
                if (mtx != lastM) { lastM = mtx; ident = mtx >= GX_IDENTITY; if (!ident) std::memcpy(m, XfMtx(mtx), sizeof m); }
                float s0 = i0, s1 = i1, s2 = tg.proj ? i2 : 1.f;
                if (!ident) {
                    s0 = m[0] * i0 + m[1] * i1 + m[2] * i2 + m[3];
                    s1 = m[4] * i0 + m[5] * i1 + m[6] * i2 + m[7];
                    s2 = tg.proj ? m[8] * i0 + m[9] * i1 + m[10] * i2 + m[11] : 1.f;
                }
                if (norm) { const float l2 = s0 * s0 + s1 * s1 + s2 * s2; if (l2 > 0.f) { const float r = 1.f / std::sqrt(l2); s0 *= r; s1 *= r; s2 *= r; } }
                if (post) {
                    const float a0 = s0, a1 = s1, a2 = s2;
                    s0 = post[0] * a0 + post[1] * a1 + post[2] * a2 + post[3];
                    s1 = post[4] * a0 + post[5] * a1 + post[6] * a2 + post[7];
                    if (!postOne) s2 = post[8] * a0 + post[9] * a1 + post[10] * a2 + post[11];
                }
                if (divide && std::fabs(s2) > 1e-6f) { const float r = 1.f / s2; s0 *= r; s1 *= r; }
                wf[12 + 2 * c] = s0; wf[13 + 2 * c] = s1;
            }
        }
        g_perf.xform += Ticks() - tx0;
    }
    if (g_rawN && gpuXf) {
        const u32 tx0 = Ticks();
        if (matFromReg)
            for (u32 i = 0; i < n; ++i) {   // plain stores: std::memcpy was a call a vertex
                float* const d = reinterpret_cast<float*>(&g_raw[(size_t)i * kVertexFloats + 4]);
                if (rgbReg) { d[0] = matClr[0]; d[1] = matClr[1]; d[2] = matClr[2]; }
                if (alphaReg) d[3] = matClr[3];
            }
        const double* src = reinterpret_cast<const double*>(g_raw.data());
        if (g_b.nverts == 0) {
            g_quadN = n;
            g_quadSame = 0;
            if (n == 4) for (u32 i = 0; i < 4; ++i) { const float* const v = reinterpret_cast<const float*>(src) + (size_t)i * kVertexFloats; float* const q = g_quadPos[i]; q[0] = v[0]; q[1] = v[1]; q[2] = v[2]; q[3] = v[3]; q[4] = v[11]; }
        }
        if (n == 4 && g_quadSame < 4 && g_b.nverts == 4 * g_quadSame) {
            const float* const v = reinterpret_cast<const float*>(src);
            bool same = true;
            for (u32 i = 0; i < 4 && same; ++i) for (u32 j = 0; j < 3; ++j) same &= v[(size_t)i * kVertexFloats + j] == g_quadPos[i][j];
            if (same) g_quadE[g_quadSame++] = v[11];
        }
        const u32 words = n * (kVertexFloats / 2);
        if (RingLoop()) for (u32 k = 0; k < words; ++k) ring[k] = src[k];   // in order, 8 bytes at a time
        else std::memcpy(const_cast<double*>(ring), src, (size_t)words * 8);
        g_perf.ringCopy += Ticks() - tx0;
    }
    for (u32 i0 = 0; i0 < (g_rawN && gpuXf ? 0u : n); i0 += 64) {
        const u32 m = std::min<u32>(64, n - i0);
        const u32 tx0 = Ticks();
        for (u32 i = 0; i < m; ++i) {
            float* o = cf + (size_t)i * kVertexFloats;
            const Vtx& v = vv[i0 + i];
            if (gpuXf) {
                o[0] = v.pos[0]; o[1] = v.pos[1]; o[2] = v.pos[2]; o[3] = 1.f;
                o[4] = v.clr[0]; o[5] = v.clr[1]; o[6] = v.clr[2]; o[7] = v.clr[3];
                o[8] = v.nrm[0]; o[9] = v.nrm[1]; o[10] = v.nrm[2];
                o[11] = (float)((v.pnMtx & 0x80000000u) ? (v.pnMtx & 63) : PalFor(v.pnMtx));
                o[12] = v.uv[0][0]; o[13] = v.uv[0][1]; o[14] = v.uv[1][0]; o[15] = v.uv[1][1];
                o[16] = v.uv[2][0]; o[17] = v.uv[2][1]; o[18] = v.uv[3][0]; o[19] = v.uv[3][1];
            } else {
                float tmp[16];
                Transform(v, tmp);
                for (int j = 0; j < 8; ++j) o[j] = tmp[j];
                o[8] = o[9] = o[10] = o[11] = 0.f;
                for (int j = 0; j < 8; ++j) o[12 + j] = tmp[8 + j];   // o[11] 0: the identity entry
            }
            if (rgbReg) { o[4] = matClr[0]; o[5] = matClr[1]; o[6] = matClr[2]; }
            if (alphaReg) o[7] = matClr[3];
        }
        if (g_b.nverts == 0 && i0 == 0) g_quadN = 0;      // not kept for this path
        const u32 tx1 = Ticks();
        volatile double* d = ring + (size_t)i0 * (kVertexFloats / 2);
        const u32 words = m * (kVertexFloats / 2);
        if (RingLoop()) for (u32 k = 0; k < words; ++k) d[k] = chunk[k];   // in order, 8 bytes at a time
        else std::memcpy(const_cast<double*>(d), chunk, (size_t)words * 8);
        g_perf.xform += tx1 - tx0;
        g_perf.ringCopy += Ticks() - tx1;
    }
    g_perf.vtx += Ticks() - tv0;
    static std::vector<u32> tv;
    if (g_diagFrame) { tv.resize((size_t)n * kVertexFloats); std::memcpy(tv.data(), out, (size_t)n * kVertexFloats * 4); }
    if (g_diagFrame && g_draws < 1500) {   // one short line for every draw
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f, wMin = 1e30f, wMax = -1e30f;
        u32 zFar = 0, zNear = 0;
        for (u32 i = 0; i < n; ++i) {
            // gx.vert's arithmetic on the CPU: raw position to the object's, its matrix rows, then the clip rows.
            float f[kVertexFloats]; std::memcpy(f, &tv[(size_t)i * kVertexFloats], sizeof f);
            const float* k40 = vcNew[40];
            const float p1[4] = {(f[0] - k40[0]) * k40[1], (f[1] - k40[0]) * k40[1], (f[2] - k40[0]) * k40[1], 1.f};
            float w1[4];
            const float* pm = g_pal[(u32)(f[11] + 0.5f) & 63];
            for (int r = 0; r < 3; ++r) w1[r] = pm[4 * r] * p1[0] + pm[4 * r + 1] * p1[1] + pm[4 * r + 2] * p1[2] + pm[4 * r + 3] * p1[3];
            w1[3] = f[3];
            float cl[4];
            for (int r = 0; r < 4; ++r) cl[r] = vcNew[r][0] * w1[0] + vcNew[r][1] * w1[1] + vcNew[r][2] * w1[2] + vcNew[r][3] * w1[3];
            const float w = cl[3] != 0.f ? cl[3] : 1.f, x = cl[0] / w, y = cl[1] / w, z = cl[2] / w;
            wMin = std::min(wMin, cl[3]); wMax = std::max(wMax, cl[3]); if (z > 1.f) ++zFar; if (z < 0.f) ++zNear;
            x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y); z0 = std::min(z0, z); z1 = std::max(z1, z);
        }
        const float* mm = XfMtx(s.currentMtx);
        xsdk_log_write("nsmbw360: gx: M%u mtx[%u] %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f proj %.4f %.4f %.4f %.4f %.4f %.4f ortho %d", g_draws, (unsigned)s.currentMtx,
                       mm[0], mm[1], mm[2], mm[3], mm[4], mm[5], mm[6], mm[7], mm[8], mm[9], mm[10], mm[11], s.proj[0], s.proj[1], s.proj[2], s.proj[3], s.proj[4], s.proj[5], (int)s.ortho);
        xsdk_log_write("nsmbw360: gx: D%u box x %.2f..%.2f y %.2f..%.2f z %.7f..%.7f w %.3g..%.3g far %u near %u of %u p10 %g p11 %g prim %X idx %u vp (%.0f %.0f %.0f %.0f) sc (%d %d %d %d) cull %u ortho %d ntev %u map %u blend %u z %d%d acmp %u mat %u tex %ux%u f%X cu %d%d bl %u/%u zf %u tev0 c%X%X%X%X/%u a%X%X%X%X/%u kc%u ka%u reg0 %02X%02X%02X%02X ref %u bp4F %06X 50 %06X 43 %06X",
                       g_draws, x0, x1, y0, y1, z0, z1, wMin, wMax, zFar, zNear, n, s.proj[10], s.proj[11], (unsigned)g_prim, (unsigned)idx.size(), s.vpX, s.vpY, s.vpW, s.vpH, s.scX, s.scY, s.scW, s.scH, s.cull,
                       (int)s.ortho, s.numTev, s.tev[0].texMap, s.blendType, (int)s.zTest, (int)s.zWrite, s.alphaComp, (unsigned)s.currentMtx,
                       s.tev[0].texMap < 8 ? (unsigned)s.maps[s.tev[0].texMap].w : 0u, s.tev[0].texMap < 8 ? (unsigned)s.maps[s.tev[0].texMap].h : 0u,
                       s.tev[0].texMap < 8 ? (unsigned)s.maps[s.tev[0].texMap].fmt : 0u, (int)s.colorUpdate, (int)s.alphaUpdate, s.blendSrc, s.blendDst, s.zFunc,
                       s.tev[0].colorIn[0], s.tev[0].colorIn[1], s.tev[0].colorIn[2], s.tev[0].colorIn[3], s.tev[0].cOp,
                       s.tev[0].alphaIn[0], s.tev[0].alphaIn[1], s.tev[0].alphaIn[2], s.tev[0].alphaIn[3], s.tev[0].aOp, s.tev[0].kc, s.tev[0].ka,
                       s.tevReg[0].r, s.tevReg[0].g, s.tevReg[0].b, s.tevReg[0].a, (unsigned)s.alphaRef, s.bp[0x4F], s.bp[0x50], s.bp[0x43]);
        xsdk_log_write("nsmbw360: gx: A%u test %u %u op %u %u %u bpF3 %06X spec %d", g_draws, s.alphaComp, (unsigned)s.alphaRef, s.alphaOp,
                       s.alphaComp1, (unsigned)s.alphaRef1, (unsigned)s.bp[0xF3], (int)ns.spec);
        for (u32 i = 0; i < s.numTev && i < kTevStages; ++i) {
            const u32 m = s.tev[i].texMap;
            xsdk_log_write("nsmbw360: gx: A%u st%u c(%u %u %u %u) a(%u %u %u %u)>%u map %u %ux%u f%u coord %u", g_draws, i, s.tev[i].colorIn[0], s.tev[i].colorIn[1],
                           s.tev[i].colorIn[2], s.tev[i].colorIn[3], s.tev[i].alphaIn[0], s.tev[i].alphaIn[1], s.tev[i].alphaIn[2], s.tev[i].alphaIn[3], s.tev[i].aDest, m,
                           m < 8 ? (unsigned)s.maps[m].w : 0u, m < 8 ? (unsigned)s.maps[m].h : 0u, m < 8 ? (unsigned)s.maps[m].fmt : 0u, s.tev[i].texCoord);
        }
        xsdk_log_write("nsmbw360: gx: R%u r1 %d %d %d %d r2 %d %d %d %d r3 %d %d %d %d mat %02X%02X%02X%02X src %u", g_draws, s.tevReg[1].r, s.tevReg[1].g, s.tevReg[1].b, s.tevReg[1].a, s.tevReg[2].r, s.tevReg[2].g, s.tevReg[2].b, s.tevReg[2].a, s.tevReg[3].r, s.tevReg[3].g, s.tevReg[3].b, s.tevReg[3].a, s.matColor[0].r, s.matColor[0].g, s.matColor[0].b, s.matColor[0].a, (unsigned)s.matSrc[0]);
    }
    static const std::vector<u32> kDiagDraws = [] { std::vector<u32> v; if (FILE* f = std::fopen("game:/zdiagdraws.txt", "rb")) { unsigned x; while (std::fscanf(f, "%u", &x) == 1) v.push_back(x); std::fclose(f); } return v; }();
    const bool diagWanted = g_diagFrame && std::find(kDiagDraws.begin(), kDiagDraws.end(), g_draws) != kDiagDraws.end();
    if (diagWanted || (g_diagFrame && (s.vpY < 400 || g_draws < 120) && (g_draws < 30 || (g_draws >= 118 && g_draws < 162) || (g_draws < 700 ? g_draws % 10 == 0 : g_draws % 100 == 0)))) {
        float f[kVertexFloats];
        for (u32 i = 0; i < kVertexFloats; ++i) { u32 w = tv[i]; std::memcpy(&f[i], &w, 4); }
        xsdk_log_write("nsmbw360: gx: draw %u prim 0x%X idx %u clip (%.3f %.3f %.3f %.3f) clr (%.2f %.2f %.2f %.2f) uv (%.3f %.3f)"
                       " ortho %d vp (%.0f %.0f %.0f %.0f) mtx %u", g_draws, (unsigned)g_prim, (unsigned)idx.size(),
                       f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], (int)s.ortho, s.vpX, s.vpY, s.vpW, s.vpH,
                       (unsigned)s.currentMtx);
        xsdk_log_write("nsmbw360: gx:   tev c(%u %u %u %u) a(%u %u %u %u) map %u ntev %u mask 0x%X blend %u %u %u z %d %d %u"
                       " acmp %u ref %u matsrc %u", st.colorIn[0], st.colorIn[1], st.colorIn[2], st.colorIn[3], st.alphaIn[0],
                       st.alphaIn[1], st.alphaIn[2], st.alphaIn[3], st.texMap, s.numTev, wm, s.blendType, s.blendSrc,
                       s.blendDst, (int)s.zTest, (int)s.zWrite, s.zFunc, s.alphaComp, s.alphaRef, s.matSrc[0]);
        for (u32 i = 1; i < s.numTev && i < kTevStages; ++i)
            xsdk_log_write("nsmbw360: gx:   stage %u c(%u %u %u %u) a(%u %u %u %u) map %u dest %u/%u ras0 %d kc %u ka %u", i,
                           s.tev[i].colorIn[0], s.tev[i].colorIn[1], s.tev[i].colorIn[2], s.tev[i].colorIn[3], s.tev[i].alphaIn[0],
                           s.tev[i].alphaIn[1], s.tev[i].alphaIn[2], s.tev[i].alphaIn[3], s.tev[i].texMap, s.tev[i].cDest,
                           s.tev[i].aDest, (int)s.tev[i].rasZero, s.tev[i].kc, s.tev[i].ka);
        for (u32 i = 0; i < s.numTev && i < kTevStages; ++i) {
            const u32 m = s.tev[i].texMap;
            if (m >= GX_MAX_TEXMAP) continue;
            const TexObj& t = s.maps[m];
            u32 first = 0;
            if (t.data) std::memcpy(&first, t.data, 4);
            xsdk_log_write("nsmbw360: gx:   map %u: %ux%u fmt %u ci %d tlut %u data %p first %08X", m, t.w, t.h, t.fmt, (int)t.ci,
                           t.tlut, t.data, first);
            if (diagWanted && t.data && t.w && t.h && t.w <= 1024 && t.h <= 1024) {   // the texture as decoded, ARGB words
                const TlutObj* tl = !t.ci ? nullptr : t.tlut < 20 ? &s.tluts[t.tlut]
                                  : t.tlut >= kBpTlut && t.tlut < kBpTlut + GX_MAX_TEXMAP ? &g_bpTlutFor[t.tlut - kBpTlut] : nullptr;
                std::vector<u32> px;
                Decode(t, tl, px);
                char path[64];
                std::snprintf(path, sizeof path, "game:/ztex_d%u_m%u_%ux%u.raw", g_draws, m, (unsigned)t.w, (unsigned)t.h);
                if (FILE* f = std::fopen(path, "wb")) { std::fwrite(px.data(), 4, px.size(), f); std::fclose(f); }
                // and the raw texels and the palette's first 512 bytes (CI textures)
                std::snprintf(path, sizeof path, "game:/ztexraw_d%u_m%u.bin", g_draws, m);
                if (FILE* f = std::fopen(path, "wb")) { std::fwrite(t.data, 1, Bytes(t), f); std::fclose(f); }
                if (tl && tl->data) {
                    std::snprintf(path, sizeof path, "game:/ztlut_d%u_m%u.bin", g_draws, m);
                    if (FILE* f = std::fopen(path, "wb")) { std::fwrite(tl->data, 1, 512, f); std::fclose(f); }
                }
                xsdk_log_write("nsmbw360: gx:   map %u texgen row %u mtx %u | tlut n %u fmt %u data %p", m, s.texGen[s.tev[i].texCoord & 7].row,
                               s.texGen[s.tev[i].texCoord & 7].mtx, tl ? (unsigned)tl->n : 0u, tl ? (unsigned)tl->fmt : 0u, tl ? tl->data : nullptr);
            }
        }
        {
            const float* m33 = XfMtx(33); const float* m36 = XfMtx(36);
            xsdk_log_write("nsmbw360: gx:   v0 nrm %.3f %.3f %.3f pnMtx %u texMtx %u %u %u | m33 %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | m36 %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f",
                           dbgV.nrm[0], dbgV.nrm[1], dbgV.nrm[2], (unsigned)dbgV.pnMtx, (unsigned)dbgV.texMtx[0], (unsigned)dbgV.texMtx[1], (unsigned)dbgV.texMtx[2],
                           m33[0], m33[1], m33[2], m33[3], m33[4], m33[5], m33[6], m33[7], m33[8], m33[9], m33[10], m33[11],
                           m36[0], m36[1], m36[2], m36[3], m36[4], m36[5], m36[6], m36[7], m36[8], m36[9], m36[10], m36[11]);
        }
        { const float* a = &s.xfPost[(67 - 64) * 4]; const float* c2 = &s.xfPost[(70 - 64) * 4]; const float* c0 = &s.xfPost[0];
          xsdk_log_write("nsmbw360: gx:   post64 %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f  post67 %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f  post70 %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f",
                         c0[0], c0[1], c0[2], c0[3], c0[4], c0[5], c0[6], c0[7], c0[8], c0[9], c0[10], c0[11], a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], c2[0], c2[1], c2[2], c2[3], c2[4], c2[5], c2[6], c2[7]); }
        xsdk_log_write("nsmbw360: gx:   dual %d | tg0 row %u mtx %u proj %d post %u norm %d | tg1 row %u mtx %u proj %d post %u norm %d | tg2 row %u mtx %u proj %d post %u norm %d | uv v0: %.3f %.3f | %.3f %.3f | %.3f %.3f",
                       (int)s.dualTex, s.texGen[0].row, s.texGen[0].mtx, (int)s.texGen[0].proj, s.texGen[0].post, (int)s.texGen[0].normalize,
                       s.texGen[1].row, s.texGen[1].mtx, (int)s.texGen[1].proj, s.texGen[1].post, (int)s.texGen[1].normalize,
                       s.texGen[2].row, s.texGen[2].mtx, (int)s.texGen[2].proj, s.texGen[2].post, (int)s.texGen[2].normalize,
                       *(float*)&tv[8], *(float*)&tv[9], *(float*)&tv[10], *(float*)&tv[11], *(float*)&tv[12], *(float*)&tv[13]);
        xsdk_log_write("nsmbw360: gx:   vtx fmt %u desc: mtxidx %d pos %d nrm %d clr0 %d clr1 %d tex0 %d tex1 %d | clr0 array %p stride %u type %u cnt %u | hasClr %d dbg clr %.2f %.2f %.2f %.2f | matSrc0 %u",
                       (unsigned)g_vfmt, (int)s.desc[GX_VA_PNMTXIDX], (int)s.desc[GX_VA_POS], (int)s.desc[GX_VA_NRM], (int)s.desc[GX_VA_CLR0], (int)s.desc[GX_VA_CLR1], (int)s.desc[GX_VA_TEX0], (int)s.desc[GX_VA_TEX0 + 1],
                       s.arrays[GX_VA_CLR0].data, (unsigned)s.arrays[GX_VA_CLR0].stride, (unsigned)s.fmt[g_vfmt & 7][GX_VA_CLR0].type, (unsigned)s.fmt[g_vfmt & 7][GX_VA_CLR0].cnt, (int)dbgV.hasClr, dbgV.clr[0], dbgV.clr[1], dbgV.clr[2], dbgV.clr[3], (unsigned)s.matSrc[0]);
        xsdk_log_write("nsmbw360: gx:   regs r1 %02X%02X%02X%02X r2 %02X%02X%02X%02X r3 %02X%02X%02X%02X | k0 %02X%02X%02X%02X k1 %02X%02X%02X%02X k2 %02X%02X%02X%02X k3 %02X%02X%02X%02X",
                       s.tevReg[1].r, s.tevReg[1].g, s.tevReg[1].b, s.tevReg[1].a, s.tevReg[2].r, s.tevReg[2].g, s.tevReg[2].b, s.tevReg[2].a, s.tevReg[3].r, s.tevReg[3].g, s.tevReg[3].b, s.tevReg[3].a,
                       s.kColor[0].r, s.kColor[0].g, s.kColor[0].b, s.kColor[0].a, s.kColor[1].r, s.kColor[1].g, s.kColor[1].b, s.kColor[1].a, s.kColor[2].r, s.kColor[2].g, s.kColor[2].b, s.kColor[2].a, s.kColor[3].r, s.kColor[3].g, s.kColor[3].b, s.kColor[3].a);
        for (u32 i = 0; i < s.numTev && i < kTevStages; ++i)
            xsdk_log_write("nsmbw360: gx:   st%u map %u coord %u (row %u mtx %u proj %d) cop %u bias %u scale %u cdest %u | aop %u bias %u scale %u adest %u | kc %u ka %u", i, s.tev[i].texMap, s.tev[i].texCoord,
                           s.texGen[s.tev[i].texCoord & 7].row, s.texGen[s.tev[i].texCoord & 7].mtx, (int)s.texGen[s.tev[i].texCoord & 7].proj, s.tev[i].cOp, s.tev[i].cBias, s.tev[i].cScale, s.tev[i].cDest, s.tev[i].aOp, s.tev[i].aBias, s.tev[i].aScale, s.tev[i].aDest, s.tev[i].kc, s.tev[i].ka);
        xsdk_log_write("nsmbw360: gx:   chans %u ctrl %06X %06X amb %08X mat %02X%02X%02X%02X reg0 %02X%02X%02X%02X k0 %02X%02X%02X%02X dest0 %u ras0 %d",
                       s.numChans, s.chanCtrl[0], s.chanCtrl[2], s.ambColor[0], s.matColor[0].r, s.matColor[0].g, s.matColor[0].b,
                       s.matColor[0].a, s.tevReg[1].r, s.tevReg[1].g, s.tevReg[1].b, s.tevReg[1].a, s.kColor[0].r, s.kColor[0].g,
                       s.kColor[0].b, s.kColor[0].a, s.tev[0].cDest, (int)s.tev[0].rasZero);
    }
    if (g_diagFrame && g_draws < 30 && s.numTev > 1) {
        xsdk_log_write("nsmbw360: gx: LIGHT draw %u: gen %06X iref %06X ss %06X cmds %06X %06X %06X mtx %06X %06X %06X | %06X %06X %06X | %06X %06X %06X", g_draws,
                       s.bp[0], s.bp[0x27], s.bp[0x25], s.bp[0x10], s.bp[0x11], s.bp[0x12], s.bp[6], s.bp[7], s.bp[8], s.bp[9], s.bp[10], s.bp[11], s.bp[12], s.bp[13], s.bp[14]);
        for (u32 i = 0; i < 8; ++i) {
            const TexObj& t = s.maps[i];
            if (!t.data || t.w < 32) continue;
            char line[200]; int at = 0;
            const u8* p = static_cast<const u8*>(t.data);
            for (u32 x = 0; x < 64 && t.fmt == 1 && t.h == 4; x += 2) at += std::snprintf(line + at, sizeof line - at, "%02X ", p[(x / 8) * 32 + (x & 7)]);   // I8: blocks of 8x4
            line[at] = 0;
            xsdk_log_write("nsmbw360: gx: LIGHT   map %u %ux%u f%X wrap %u near %d: %s", i, t.w, t.h, (unsigned)t.fmt, (unsigned)t.wrapS, (int)t.nearest, line);
        }
        for (u32 i = 0; i < 2; ++i) xsdk_log_write("nsmbw360: gx: LIGHT   su%u %06X %06X, stage %u map %u coord %u", i, s.bp[0x30 + 2 * i], s.bp[0x31 + 2 * i], i, s.tev[i].texMap, s.tev[i].texCoord);
    }
    {   // indirect texturing in use: each distinct set-up once
        const u32 nind = s.bp[0] >> 16 & 7;
        static std::vector<u64> seen;
        u64 key = 0xcbf29ce484222325ull;
        auto mixin = [&](u32 v) { key = (key ^ v) * 0x100000001b3ull; };
        mixin(nind); for (u32 i = 0; i < s.numTev; ++i) mixin(s.bp[0x10 + i]);
        mixin(s.bp[0x27]); mixin(s.bp[0x25]); mixin(s.bp[0x26]);
        if (nind && seen.size() < 24 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
            seen.push_back(key);
            xsdk_log_write("nsmbw360: gx: IND frame %u nind %u ntev %u texgens %u vp %.0f %.0f %.0f %.0f iref %06X ss %06X %06X", g_frame, nind, s.numTev, s.bp[0] & 15, s.vpX, s.vpY, s.vpW, s.vpH, s.bp[0x27], s.bp[0x25], s.bp[0x26]);
            xsdk_log_write("nsmbw360: gx: IND  mtx0 %06X %06X %06X mtx1 %06X %06X %06X mtx2 %06X %06X %06X", s.bp[6], s.bp[7], s.bp[8], s.bp[9], s.bp[10], s.bp[11], s.bp[12], s.bp[13], s.bp[14]);
            for (u32 i = 0; i < s.numTev && i < 8; ++i)
                xsdk_log_write("nsmbw360: gx: IND  st%u cmd %06X map %u coord %u c %X%X%X%X a %X%X%X%X", i, s.bp[0x10 + i], s.tev[i].texMap, s.tev[i].texCoord,
                    s.tev[i].colorIn[0], s.tev[i].colorIn[1], s.tev[i].colorIn[2], s.tev[i].colorIn[3], s.tev[i].alphaIn[0], s.tev[i].alphaIn[1], s.tev[i].alphaIn[2], s.tev[i].alphaIn[3]);
            for (u32 i = 0; i < 8; ++i) if (s.maps[i].data)
                xsdk_log_write("nsmbw360: gx: IND  map%u %ux%u fmt %X wrap %u %u near %d; su %06X %06X", i, s.maps[i].w, s.maps[i].h, s.maps[i].fmt, s.maps[i].wrapS, s.maps[i].wrapT, (int)s.maps[i].nearest, s.bp[0x30 + 2 * i], s.bp[0x31 + 2 * i]);
            for (u32 i = 0; i < 4; ++i) {
                const TexGen& tg = s.texGen[i]; const float* m = XfMtx(tg.mtx);
                xsdk_log_write("nsmbw360: gx: IND  tg%u row %u mtx %u proj %d: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f", i, tg.row, tg.mtx, (int)tg.proj, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
            }
        }
    }
    const u32 base = g_b.nverts;
    {
        const size_t at = g_b.idx.size(), add = idx.size();
        if (at + add > g_b.idx.capacity()) g_b.idx.reserve((at + add) * 2);
        g_b.idx.resize(at + add);
        u32* const to = g_b.idx.data() + at;
        const u32* const from = idx.data();
        for (size_t k = 0; k < add; ++k) to[k] = base + from[k];
    }
    g_b.nverts += n;
    if (g_diagFrame) EmitBatch();
}

void Flush() { AddDraw(); }
// Everything drawn so far to the GPU (before the target is read or changed).
void FlushAll() { AddDraw(); EmitBatch(); }

// ---- the command stream ------------------------------------------------------------------------------------------
// What the runtime's HLE hands over as raw GX commands (GXCallDisplayList, GXApplyBPReg): register loads and draws,
// big-endian as the guest wrote them. Decoded as Aurora's command_processor.cpp does on the PC, for the state this
// renderer draws with; the rest is skipped.
u32 Be32(const u8* p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
float BeF32(const u8* p) { const u32 u = Be32(p); float f; std::memcpy(&f, &u, 4); return f; }
u8 Clamp8(u32 v11) { const s32 v = (s32)(v11 << 21) >> 21; return (u8)std::clamp(v, 0, 255); }

void ApplyXfViewport() {
    const float* v = s.xfViewport;
    s.vpW = v[0] * 2.f; s.vpH = -v[1] * 2.f;
    s.vpX = v[3] - 342.f - s.vpW / 2.f; s.vpY = v[4] - 342.f - s.vpH / 2.f;
}
void ApplyXfProjection() {
    const float* r = s.xfProj;
    std::fill(std::begin(s.proj), std::end(s.proj), 0.f);
    s.proj[0] = r[0]; s.proj[5] = r[2]; s.proj[10] = r[4]; s.proj[11] = r[5];
    if (s.ortho) { s.proj[3] = r[1]; s.proj[7] = r[3]; s.proj[15] = 1.f; }
    else { s.proj[2] = r[1]; s.proj[6] = r[3]; s.proj[14] = -1.f; }
}

// count words to XF address addr: matrix memory below 0x100, registers from 0x1000. Normal and post-transform
// matrices and lights aren't used here.
void XfWrite(u32 addr, const u8* data, u32 count) {
    if (g_diagFrame && g_frame + 1 == 900 && addr >= 120 && addr < 200 && addr + count <= 200 && count == 12) {
        static u32 said;
        if (said++ < 300) xsdk_log_write("nsmbw360: gx: XFW draw %u addr %u: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f", g_draws, addr,
            BeF32(data), BeF32(data+4), BeF32(data+8), BeF32(data+12), BeF32(data+16), BeF32(data+20), BeF32(data+24), BeF32(data+28), BeF32(data+32), BeF32(data+36), BeF32(data+40), BeF32(data+44));
    }
    if (addr < 0x100) {
        PalRetire(addr / 4, (std::min<u32>(addr + count, 0x100) + 3) / 4 - addr / 4);
        u32* const d = reinterpret_cast<u32*>(s.xfm);   // the words as they are: big-endian like the host
        for (u32 i = 0; i < count && addr + i < 0x100; ++i) d[addr + i] = Be32(data + i * 4);
        return;
    }
    if (addr >= 0x500 && addr < 0x600) {
        u32* const d = reinterpret_cast<u32*>(s.xfPost);
        for (u32 i = 0; i < count && addr + i < 0x600; ++i) d[addr - 0x500 + i] = Be32(data + i * 4);
        return;
    }
    if (addr >= 0x600 && addr < 0x680) { g_litStats[0] += count; return; }
    if (addr < 0x1000) return;
    bool viewport = false, projection = false;
    for (u32 i = 0; i < count; ++i) {
        const u32 reg = addr - 0x1000 + i, v = Be32(data + i * 4);
        switch (reg) {
        case 0x09: s.numChans = v & 3; break;
        case 0x0C: s.matColor[0] = GXColor{(u8)(v >> 24), (u8)(v >> 16), (u8)(v >> 8), (u8)v}; break;
        case 0x0D: s.matColor[1] = GXColor{(u8)(v >> 24), (u8)(v >> 16), (u8)(v >> 8), (u8)v}; break;
        case 0x0E: s.matSrc[0] = v & 1; s.chanCtrl[0] = v; if (v & 2) ++g_litStats[1]; break;   // colour 0's material source; alpha (0x10) goes with it here
        case 0x0F: s.matSrc[1] = v & 1; s.chanCtrl[1] = v; break;
        case 0x10: s.matSrcA = v & 1; [[fallthrough]];
        case 0x11: s.chanCtrl[reg - 0x0E] = v; if (v & 2) ++g_litStats[1]; break;
        case 0x0A: case 0x0B: s.ambColor[reg - 0x0A] = v; break;
        case 0x18:
            s.currentMtx = Bits(v, 0, 6);
            for (u32 t = 0; t < 4; ++t) s.texGen[t].mtx = Bits(v, 6 + t * 6, 6);
            break;
        case 0x19: for (u32 t = 0; t < 4; ++t) s.texGen[4 + t].mtx = Bits(v, t * 6, 6); break;
        case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
            s.xfViewport[reg - 0x1A] = BeF32(data + i * 4); viewport = true; break;
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
            s.xfProj[reg - 0x20] = BeF32(data + i * 4); projection = true; break;
        case 0x26: s.ortho = v == GX_ORTHOGRAPHIC; projection = true; break;
        case 0x12: s.dualTex = v & 1; break;
        default:
            if (reg >= 0x40 && reg <= 0x47) {
                // Texgen: bit 1 a 3x4 matrix's divide, bits 4-6 the kind (0 a matrix; emboss and colour read TEX0
                // here), bits 7-11 the source row.
                TexGen& tg = s.texGen[reg - 0x40];
                tg.proj = Bits(v, 1, 1);
                tg.row = Bits(v, 4, 3) == 0 ? Bits(v, 7, 5) : 5;
            } else if (reg >= 0x50 && reg <= 0x57) {
                TexGen& tg = s.texGen[reg - 0x50];
                tg.post = Bits(v, 0, 6) + GX_PTTEXMTX0;
                tg.normalize = Bits(v, 8, 1);
            }
            break;
        }
    }
    if (viewport) ApplyXfViewport();
    if (projection) ApplyXfProjection();
}

// A texture map set through its BP registers (mode0, image0, image3, tlut), as the game's material display lists do:
// the image's physical address, size and format, its wrap modes, and the TLUT loaded at its TMEM offset.
void BpTexture(u32 map) {
    const u32 r = map < 4 ? 0x80 + map : 0xA0 + map - 4;
    const u32 mode0 = s.bp[r], image0 = s.bp[r + 0x08], image3 = s.bp[r + 0x14], tlutReg = s.bp[r + 0x18];
    const u32 phys = (image3 & 0xFFFFFF) << 5;
    if (!phys) return;
    TexObj t{};
    t.w = (u16)((image0 & 0x3FF) + 1);
    t.h = (u16)(((image0 >> 10) & 0x3FF) + 1);
    t.fmt = (image0 >> 20) & 0xF;
    t.wrapS = mode0 & 3;
    t.wrapT = (mode0 >> 2) & 3;
    t.nearest = !((mode0 >> 4) & 1);   // BP texmode0 bit 4: magnification filter (1 linear)
    t.ci = t.fmt == GX_TF_C4 || t.fmt == GX_TF_C8 || t.fmt == GX_TF_C14X2;
    t.data = GuestToHostPtr(phys | 0x80000000u, Bytes(t));
    if (t.ci) {
        t.tlut = kBpTlut + map;
        g_bpTlutFor[map] = TlutObj{nullptr, (tlutReg >> 10) & 3, 0};
        static const bool oldTlut = [] { FILE* f = std::fopen("game:/zoldtlut.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (!oldTlut) {
            g_bpTlutFor[map].data = g_tmemTlut + ((tlutReg & 0x3FF) << 9);
            g_bpTlutFor[map].n = t.fmt == GX_TF_C4 ? 16 : t.fmt == GX_TF_C8 ? 256 : 16384;
        } else
        for (const BpTlut& l : g_bpTlutLoads)
            if (l.data && l.tmem == (tlutReg & 0x3FF)) { g_bpTlutFor[map].data = l.data; g_bpTlutFor[map].n = (u16)l.entries; }
    }
    s.maps[map] = t;
}

void BpWrite(u32 reg, u32 value) {
    reg &= 0xFF;
    if (reg == 0xFE) { s.bpMask = value & 0xFFFFFF; return; }
    const u32 wrMask = s.bpMask;
    value = (s.bp[reg] & ~s.bpMask) | (value & s.bpMask);
    s.bpMask = 0xFFFFFF;
    s.bp[reg] = value;
    if (reg >= 0xC0 && reg <= 0xDF) {
        TevStage& st = s.tev[(reg - 0xC0) / 2];
        const u32 bias = Bits(value, 16, 2);
        // Compare modes (bias 3) are drawn as a plain add for now.
        if (bias == 3) { static u32 said; if (said++ < 40) xsdk_log_write("nsmbw360: gx: TEV compare stage %u %s value %06X (target %u, %s)", (unsigned)((reg - 0xC0) / 2), (reg & 1) ? "alpha" : "colour", (unsigned)value, (unsigned)Bits(value, 20, 2), Bits(value, 18, 1) ? "EQ" : "GT"); }
        // Compare (bias 3): GX_TEV_COMP_* = 8 + scale field * 2 + the EQ bit.
        const u32 op = bias == 3 ? 8u + Bits(value, 20, 2) * 2 + Bits(value, 18, 1) : Bits(value, 18, 1);
        const u32 b = bias == 3 ? (u32)GX_TB_ZERO : bias, sc = bias == 3 ? (u32)GX_CS_SCALE_1 : Bits(value, 20, 2);
        if ((reg & 1) == 0) {
            st.colorIn[0] = Bits(value, 12, 4); st.colorIn[1] = Bits(value, 8, 4);
            st.colorIn[2] = Bits(value, 4, 4); st.colorIn[3] = Bits(value, 0, 4);
            st.cOp = op; st.cBias = b; st.cScale = sc; st.cDest = Bits(value, 22, 2);
        } else {
            st.alphaIn[0] = Bits(value, 13, 3); st.alphaIn[1] = Bits(value, 10, 3);
            st.alphaIn[2] = Bits(value, 7, 3); st.alphaIn[3] = Bits(value, 4, 3);
            st.aOp = op; st.aBias = b; st.aScale = sc; st.aDest = Bits(value, 22, 2);
            st.rswap = Bits(value, 0, 2); st.tswap = Bits(value, 2, 2);
            { static u32 said; if ((value & 15) && said++ < 15) xsdk_log_write("nsmbw360: gx: stage %u swap ras %u tex %u", (unsigned)((reg - 0xC0) / 2), (unsigned)(value & 3), (unsigned)((value >> 2) & 3)); }
        }
        return;
    }
    if (reg >= 0x28 && reg <= 0x2F) {
        for (u32 k = 0; k < 2; ++k) {
            TevStage& st = s.tev[(reg - 0x28) * 2 + k];
            const u32 sh = k * 12;
            st.texMap = Bits(value, sh + 6, 1) ? Bits(value, sh, 3) : (u32)GX_TEXMAP_NULL;
            st.texCoord = Bits(value, sh + 3, 3);
            st.rasZero = Bits(value, sh + 7, 3) == 7;
        }
        return;
    }
    if (reg >= 0xE0 && reg <= 0xE7) {
        const u32 idx = (reg - 0xE0) / 2;
        if (g_diagFrame) xsdk_log_write("nsmbw360: gx: BPCOL %02X = %06X before draw %u", (unsigned)reg, (unsigned)value, g_draws);
        if (!Bits(value, 23, 1)) {
            GXColorS10& r = s.tevReg[idx];
            auto s11 = [&](u32 sh) { return (s16)((s32)(Bits(value, sh, 11) << 21) >> 21); };
            if ((reg & 1) == 0) { r.r = s11(0); r.a = s11(12); } else { r.b = s11(0); r.g = s11(12); }
            return;
        }
        GXColor& c = s.kColor[idx];
        if ((reg & 1) == 0) { c.r = Clamp8(Bits(value, 0, 11)); c.a = Clamp8(Bits(value, 12, 11)); }
        else { c.b = Clamp8(Bits(value, 0, 11)); c.g = Clamp8(Bits(value, 12, 11)); }
        return;
    }
    if (reg >= 0xF6 && reg <= 0xFD) {
        const u32 st = (reg - 0xF6) * 2;
        { const u32 tab = (reg - 0xF6) >> 1, hi = (reg - 0xF6) & 1;   // swap table tab: r, g in the even register, b, a in the odd
          if ((wrMask & 15) == 15) { s.swapTab[tab][hi * 2] = Bits(value, 0, 2); s.swapTab[tab][hi * 2 + 1] = Bits(value, 2, 2); } }
        { static u32 said; if ((value & 15) && said++ < 30) xsdk_log_write("nsmbw360: gx: KSEL %02X = %06X mask %06X (swap table %u half %u)", (unsigned)reg, (unsigned)value, (unsigned)wrMask, (unsigned)((reg - 0xF6) >> 1), (unsigned)((reg - 0xF6) & 1)); }
        s.tev[st].kc = Bits(value, 4, 5); s.tev[st].ka = Bits(value, 9, 5);
        s.tev[st + 1].kc = Bits(value, 14, 5); s.tev[st + 1].ka = Bits(value, 19, 5);
        return;
    }
    if ((reg >= 0x80 && reg <= 0x9B) || (reg >= 0xA0 && reg <= 0xBB)) {
        const u32 off = reg - (reg >= 0xA0 ? 0xA0 : 0x80), kind = off / 4;
        if (kind == 0 || kind == 2 || kind == 5 || kind == 6) BpTexture(off % 4 + (reg >= 0xA0 ? 4 : 0));
        return;
    }
    if (reg == 0x65) {
        BpTlut* found = nullptr;
        for (BpTlut& o : g_bpTlutLoads) if (o.data && o.tmem == (value & 0x3FF)) found = &o;
        BpTlut& d = found ? *found : g_bpTlutLoads[g_bpTlutNext++ % 16];
        d.tmem = value & 0x3FF;
        d.entries = Bits(value, 10, 11) * 16;
        const u32 phys = (s.bp[0x64] & 0xFFFFFF) << 5;
        d.data = phys && d.entries ? GuestToHostPtr(phys | 0x80000000u, d.entries * 2) : nullptr;
        if (d.data) {
            u8* const at = g_tmemTlut + (d.tmem << 9);
            const u32 bytes = std::min<u32>(d.entries * 2, 32768u);
            if (std::memcmp(at, d.data, bytes) != 0) { std::memcpy(at, d.data, bytes); ++g_copyEpoch; }   // cached draw states read the old palette
            static const bool logIt = [] { FILE* f = std::fopen("game:/ztlutlog.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
            static u32 told = 0;
            if (logIt && told < 300) { ++told; xsdk_log_write("nsmbw360: tlut bp load tmem %u entries %u frame %u", d.tmem, d.entries, g_frame); }
        }
        return;
    }
    switch (reg) {
    case 0x00: s.numTev = Bits(value, 10, 4) + 1; s.numChans = Bits(value, 4, 3);
        { const u32 hw = Bits(value, 14, 2); s.cull = ((hw & 1) << 1) | (hw >> 1); }   // the register swaps front and back
        break;
    case 0x20: s.scY = (s32)(value & 0x7FF) - 342; s.scX = (s32)((value >> 12) & 0x7FF) - 342; s.scBrDirty = true; break;
    case 0x21: s.scH = (s32)(value & 0x7FF) - 342 - s.scY + 1; s.scW = (s32)((value >> 12) & 0x7FF) - 342 - s.scX + 1; break;
    case 0x40: s.zTest = Bits(value, 0, 1); s.zFunc = Bits(value, 1, 3); s.zWrite = Bits(value, 4, 1); break;
    case 0x41:
        s.colorUpdate = Bits(value, 3, 1); s.alphaUpdate = Bits(value, 4, 1);
        s.blendDst = Bits(value, 5, 3); s.blendSrc = Bits(value, 8, 3);
        s.blendType = Bits(value, 11, 1) ? GX_BM_SUBTRACT : Bits(value, 0, 1) ? GX_BM_BLEND
                    : Bits(value, 1, 1) ? GX_BM_LOGIC : GX_BM_NONE;
        break;
    case 0xF3: s.alphaRef = (u8)Bits(value, 0, 8); s.alphaRef1 = (u8)Bits(value, 8, 8); s.alphaComp = Bits(value, 16, 3);
               s.alphaComp1 = Bits(value, 19, 3); s.alphaOp = Bits(value, 22, 2); break;
    default: break;
    }
}

// A display list or FIFO excerpt. Vertex descriptions, formats and arrays come from the HLE through GXSetVtxDesc,
// GXSetVtxAttrFmt and GXSetArray before it calls this, so CP loads are skipped.
// An indexed XF load between two merged draws: harmless when it writes only position or normal matrices the
// vertices already took (DecodeVerts copies each one's), not one a texture coordinate reads when AddDraw runs.
bool XfLoadKeepsPending(u32 op, u32 addr, u32 len) {
    if (op != 0x20 && op != 0x28 && !(op == 0x30 && g_texGpu && addr + len <= 0x100)) return false;
    if (g_rawFmt.texMtxIdx && !g_texGpu) return false;
    if (addr >= 0x400) return op == 0x28 && addr + len <= 0x500;   // normal matrices: not kept here
    for (u32 c = 0; c < GX_MAX_TEXCOORD; ++c) {
        const u32 m = s.texGen[c].mtx;
        if (m >= GX_IDENTITY || (g_texGpu && (g_rawFmt.texMtxMask >> c & 1))) continue;
        if (addr < m * 4 + 12 && m * 4 < addr + len) return false;
    }
    return true;
}

void RunCommandsList(const u8* p, u32 size);
void RunCommands(const u8* p, u32 size) {
    RunCommandsList(p, size);
    if (g_usePend) Flush();   // the list's last draws: the HLE's calls after it may change any state
}

// ---- the display-list cache (fix_dlcache.py) ---------------------------------------------------------------------
// A run: draws of one vertex format with the position-matrix loads between them, what RunCommandsList merges into one
// AddDraw. Met in three frames, it is recorded as it draws: its vertices (word 11 the number of their matrix among the
// run's), its indices, its loads and where each matrix is taken. Later frames hash the list's bytes and the array
// entries it reads; unchanged, only the loads and matrices are done and the GPU draws the kept copy.
const u8* g_dlSrc = nullptr;             // RunCommandsList's list in the game's memory, or null
const u8* g_recStart = nullptr;
const u8* g_recEnd = nullptr;
size_t g_recKeep = 0;
DlRun* g_recRun = nullptr;

u64 DlHash(const u8* p, u32 n, u64 h) {
    constexpr u64 k = 0x9E3779B97F4A7C15ull;
    while (n && ((uintptr_t)p & 7)) { h = (h ^ *p++) * k; --n; }
    u64 a = h, b = h ^ k;
    const u64* w = reinterpret_cast<const u64*>(p);
    for (; n >= 32; n -= 32, w += 4) {
        __builtin_prefetch(reinterpret_cast<const u8*>(w) + 512);
        a = (a ^ w[0]) * k; b = (b ^ w[1]) * k;
        a ^= a >> 29; b ^= b >> 31;
        a = (a ^ w[2]) * k; b = (b ^ w[3]) * k;
        a ^= a >> 32; b ^= b >> 32;
    }
    h = a ^ (b << 1 | b >> 63);
    p = reinterpret_cast<const u8*>(w);
    while (n--) h = (h ^ *p++) * k;
    return h ^ h >> 32;
}
// The vertex layout, the arrays and the current matrix: what a run's vertices depend on besides its bytes.
u64 DlKey(const u8* src, const VtxPlan& pl, u32 fmt) {
    u64 h = (u64)(uintptr_t)src * 0x9E3779B97F4A7C15ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; h ^= h >> 32; };
    bool hasPn = false;
    for (u32 k = 0; k < pl.steps; ++k) {
        const VtxStep& st = pl.step[k];
        hasPn |= st.attr == GX_VA_PNMTXIDX;
        mix((u64)st.attr << 40 | (u64)st.indexed << 32 | (u64)st.wide << 24 | (u64)st.cnt << 16 | (u64)st.type << 8 | st.frac);
        if (st.indexed) { mix((u64)(uintptr_t)s.arrays[st.attr].data); mix(s.arrays[st.attr].stride); }
    }
    mix(fmt);
    mix(hasPn ? 0xFFFFu : s.currentMtx);
    return h;
}
u64 DlContent(const DlRun& r, const u8* p) {
    u64 h = DlHash(p, r.bytes, 0xcbf29ce484222325ull);
    for (const DlRange& g : r.ranges) h = DlHash(g.p, g.n, h);
    return h;
}
void DlGiveUp(DlRun& r) {                // its bytes may still be read by a frame in flight
    if (r.bytes) { const auto it = g_dlPlaces.find(r.vpos); if (it != g_dlPlaces.end() && it->second.run == &r) { it->second.run = nullptr; it->second.last = g_frame; } }
    r.bytes = 0;
}
// Room for `total` bytes from where the last one ended, past what is in use; ~0: all of it is.
u32 DlRoom(u32 total) {
    u32 pos = g_dlPos, wraps = 0;
    for (;;) {
        if (pos + total > kDlBytes) { if (++wraps > 1) return ~0u; pos = 0; }
        auto first = g_dlPlaces.lower_bound(pos);
        if (first != g_dlPlaces.begin()) { auto before = std::prev(first); if (before->first + before->second.bytes > pos) first = before; }
        auto it = first;
        bool moved = false;
        for (; it != g_dlPlaces.end() && it->first < pos + total; ++it)
            if (g_frame - (it->second.run ? it->second.run->checked : it->second.last) <= 8) { pos = it->first + it->second.bytes; moved = true; break; }
        if (moved) continue;
        for (auto e = first; e != it; ++e) if (e->second.run) { e->second.run->bytes = 0; e->second.run->seen = 0; ++g_dlEvicted; }
        g_dlPlaces.erase(first, it);
        return pos;
    }
}
void DlPrune() {                         // too many runs: those not kept are met again
    for (auto it = g_dlRuns.begin(); it != g_dlRuns.end();) it = !it->second.bytes && (it->second.never || g_frame - it->second.firstFrame > 60) ? g_dlRuns.erase(it) : std::next(it);
}
void DlReset() {
    g_dlPlaces.clear();
    EmitBatch();
    xsdk_gpu_wait(xsdk_gpu_fence(), 1000);               // draws in flight may read it
    g_dlRuns.clear();
    g_dlPos = 0;
    // Full again and again: more than it holds is in use, so building costs more than it saves.
    if (g_frame - g_dlLastReset < 300 && ++g_dlResets >= 3) { g_dlHold = g_frame + 1800; g_dlResets = 0; }
    g_dlLastReset = g_frame;
    xsdk_log_write("nsmbw360: gx: display-list cache emptied at frame %u%s", (unsigned)g_frame, g_dlHold > g_frame ? ", off for a while" : "");
}
// The entries of each indexed array the run's draws read, from its bytes.
bool DlRanges(DlRun& r, const u8* p, const u8* end, const VtxPlan& pl) {
    u32 lo[26], hi[26];
    std::fill(std::begin(lo), std::end(lo), ~0u);
    std::fill(std::begin(hi), std::end(hi), 0u);
    const u32 vs = pl.stride;
    while (p < end) {
        const u8 cmd = *p, op = cmd & 0xF8;
        if (cmd == 0 || op == 0x48) { ++p; continue; }
        if (op >= 0x20 && op <= 0x38) { p += 5; continue; }
        if (cmd < 0x80 || cmd > 0xBF || end - p < 3) return false;
        const u32 count = Be16(p + 1);
        p += 3;
        if ((size_t)(end - p) < (size_t)count * vs) return false;
        for (u32 k = 0; k < pl.steps; ++k) {
            const VtxStep& st = pl.step[k];
            if (!st.indexed) continue;
            const u8* q = p + st.off;
            for (u32 i = 0; i < count; ++i, q += vs) {
                const u32 ix = st.wide ? Be16(q) : *q;
                lo[k] = std::min(lo[k], ix);
                hi[k] = std::max(hi[k], ix);
            }
        }
        p += (size_t)count * vs;
    }
    r.ranges.clear();
    for (u32 k = 0; k < pl.steps; ++k) {
        const VtxStep& st = pl.step[k];
        if (!st.indexed || lo[k] > hi[k]) continue;
        const Array& ar = s.arrays[st.attr];
        if (!ar.data) continue;
        u32 size;
        if (st.attr == GX_VA_POS || st.attr == GX_VA_NRM) size = 3 * CompBytes(st.type);
        else if (st.attr == GX_VA_CLR0 || st.attr == GX_VA_CLR1) size = st.attr == GX_VA_CLR1 ? 0 : st.type == GX_RGB565 || st.type == GX_RGBA4 ? 2 : st.type == GX_RGB8 || st.type == GX_RGBA6 ? 3 : 4;
        else size = 2 * CompBytes(st.type);
        if (size) r.ranges.push_back(DlRange{ar.data + (size_t)lo[k] * ar.stride, (hi[k] - lo[k]) * ar.stride + size});
    }
    return true;
}
// From AddDraw, before it changes g_raw: the run just decoded is complete.
void DlFinishRecord() {
    g_recOn = false;
    DlRun& r = *g_recRun;
    g_recRun = nullptr;
    const u32 n = g_rawN, ni = (u32)g_pendIdx.size();
    const VtxPlan& pl = PlanFor(g_vfmt);
    if (!g_usePend || !g_recEnd || !n || !ni || !g_verts.empty() || (g_rawFmt.texMtxIdx && !g_texGpu) || !pl.stride || pl.stride > 255) { r.never = true; return; }
    if (n < 32 || n > 60000) { r.never = true; return; }   // a batch of its own costs more than decoding a few vertices
    for (u32 k = 0; k < pl.steps; ++k) if (pl.step[k].indexed && pl.step[k].attr <= GX_VA_TEX7MTXIDX) { r.never = true; return; }
    const u32 vbytes = n * kVertexFloats * 4, total = (vbytes + ni * 2 + 4 + 127) & ~127u;
    if (total > kDlBytes / 4) { r.never = true; return; }
    const u32 at = DlRoom(total);
    if (at == ~0u) {                                     // all in use: no more are built for a while
        static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: display-list cache all in use at frame %u", (unsigned)g_frame);
        g_dlHold = g_frame + 600; return;
    }
    r.bytes = (u32)(g_recEnd - g_recStart);
    if (!DlRanges(r, g_recStart, g_recEnd, pl)) { r.bytes = 0; r.never = true; return; }
    r.events.assign(g_recEvents.begin(), g_recEvents.begin() + g_recKeep);
    r.locals = 0;
    r.loadLo = ~0u; r.loadHi = 0;
    for (DlEvent& e : r.events) {
        if (e.op == 0) { r.locals = std::max<u32>(r.locals, e.entry + 1u); continue; }
        const u32 a = e.word & 0xFFF;
        r.loadLo = std::min(r.loadLo, a);
        r.loadHi = std::max(r.loadHi, a + ((e.word >> 12) & 0xF) + 1);
    }
    if (!r.locals || r.locals >= kPal) { r.bytes = 0; r.never = true; return; }
    r.fmt = g_rawFmt;
    r.prim = g_prim;
    r.nverts = n; r.nidx = ni;
    r.boxes.assign(r.locals, DlBox{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}});
    r.boxed = true;
    // Word 11 is the palette entry's float, from 1 on (the recording started with an empty palette): less 1, the run's own.
    volatile u32* const out = g_dlMem + at / 4;
    for (u32 i = 0; i < n; ++i) {
        const u32* const w = &g_raw[(size_t)i * kVertexFloats];
        float e;
        std::memcpy(&e, &w[11], 4);
        const u32 local = (u32)(e + 0.5f) - 1u;
        if (local >= r.locals) { r.bytes = 0; r.never = true; return; }
        DlBox& b = r.boxes[local];
        for (int j = 0; j < 3; ++j) {
            float v;
            std::memcpy(&v, &w[j], 4);
            v = (v - r.fmt.pos[0]) * r.fmt.pos[1];
            if (!(v > -1e6f && v < 1e6f)) r.boxed = false;
            b.lo[j] = std::min(b.lo[j], v);
            b.hi[j] = std::max(b.hi[j], v);
        }
        volatile u32* const o = out + (size_t)i * kVertexFloats;
        u32 w3 = w[3];
        if (r.fmt.texMtxIdx)                             // and the texture matrices' entries
            for (u32 c = 0; c < 4; ++c) {
                if (!(r.fmt.texMtxMask >> c & 1)) continue;
                const u32 te = w3 >> (6 * (c % 3)) & 63;
                if (te < 1 || te > r.locals) { r.bytes = 0; r.never = true; return; }
                w3 -= 1u << (6 * (c % 3));
            }
        for (u32 j = 0; j < kVertexFloats; ++j) o[j] = j == 11 ? kPalBits.v[local] : j == 3 ? w3 : w[j];
    }
    volatile u32* const di = out + vbytes / 4;
    for (u32 k = 0; k < ni; k += 2) di[k / 2] = g_pendIdx[k] << 16 | (k + 1 < ni ? g_pendIdx[k + 1] : 0u);
    r.vpos = at;
    g_dlPos = at + total;
    g_dlPlaces[at] = DlPlace{total, &r, g_frame};
    xsdk_gpu_invalidate(xsdk_gpu_address(g_dlMem) + r.vpos, total);
    r.hash = DlContent(r, g_recStart);
    r.checked = g_frame;
    r.hits = 0;
    ++g_dlPerf.builds;
}
bool TexMtxGpuOk(const RawFmt& rf) {
    static const bool off = [] {
        bool o = false;
        for (const char* n : {"game:\\ztexcpu.txt", "game:\\zcpuxf.txt"}) if (FILE* f = std::fopen(n, "rb")) { std::fclose(f); o = true; }
        return o;
    }();
    static u32 said;
    if (off || rf.texMtxMask > 15 || (rf.texMtxMask & 9) == 9 || g_diagFrame) {
        if (!g_diagFrame && said < 8) { ++said; xsdk_log_write("nsmbw360: gx: texture matrices on the CPU: mask %02X", (unsigned)rf.texMtxMask); }
        return false;
    }
    for (u32 c = 0; c < 4; ++c) {
        const u32 row = s.texGen[c].row;
        bool used = false;
        for (u32 i = 0; i < s.numTev && i < kTevStages; ++i)
            used |= s.tev[i].texMap < GX_MAX_TEXMAP && (s.tev[i].texCoord < 4 ? s.tev[i].texCoord : 0u) == c;
        for (u32 j = 0; j < std::min<u32>(s.bp[0] >> 16 & 7, 2); ++j) { const u32 tc = Bits(s.bp[0x27], 6 * j + 3, 3); used |= (tc < 4 ? tc : 0u) == c; }
        if (used && !(row == 0 || row == 1 || (row >= 5 && row <= 8))) {
            if (said < 8) { ++said; xsdk_log_write("nsmbw360: gx: texture matrices on the CPU: coordinate %u row %u", (unsigned)c, (unsigned)row); }
            return false;
        }
    }
    return true;
}
// Whether AddDraw would transform on the GPU with the state as it is (the rest of its conditions are the run's own),
// and the loads leave the texture coordinates' matrices alone (XfLoadKeepsPending).
bool DlCanReplay(const DlRun& r) {
    static const bool cpuXf = [] { FILE* f = std::fopen("game:/zcpuxf.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (cpuXf || g_diagFrame) return false;
    if (r.fmt.texMtxIdx && !TexMtxGpuOk(r.fmt)) return false;
    for (u32 c = 0; c < 4; ++c) {
        const u32 row = s.texGen[c].row;
        bool used = false;
        for (u32 i = 0; i < s.numTev && i < kTevStages; ++i)
            used |= s.tev[i].texMap < GX_MAX_TEXMAP && (s.tev[i].texCoord < 4 ? s.tev[i].texCoord : 0u) == c;
        for (u32 j = 0; j < std::min<u32>(s.bp[0] >> 16 & 7, 2); ++j) used |= Bits(s.bp[0x27], 6 * j + 3, 3) == c || (c == 0 && Bits(s.bp[0x27], 6 * j + 3, 3) >= 4);
        if (used && !(row == 0 || row == 1 || (row >= 5 && row <= 8))) return false;
    }
    if (r.loadLo < r.loadHi)
        for (u32 c = 0; c < GX_MAX_TEXCOORD; ++c) {
            const u32 m = s.texGen[c].mtx;
            if (m < GX_IDENTITY && !(r.fmt.texMtxIdx && (r.fmt.texMtxMask >> c & 1)) && r.loadLo < m * 4 + 12 && m * 4 < r.loadHi) return false;
        }
    return true;
}
// Every vertex on the outer side of one edge of the target (its sides only, not depth): the GPU would clip it all.
bool DlOutside(const DlRun& r, u32 base) {
    static const bool off = [] { FILE* f = std::fopen("game:/zdlcull1.txt", "rb"); if (f) std::fclose(f); return f == nullptr; }();   // off unless zdlcull1.txt
    if (off || !r.boxed || r.locals > 24) return false;
    SetupViewportConstants();
    const float* p = s.proj;
    float q[4][4] = {}, c[3][4];
    if (s.ortho) { q[0][0] = p[0]; q[0][3] = p[3]; q[1][1] = p[5]; q[1][3] = p[7]; q[3][3] = 1; }
    else { q[0][0] = p[0]; q[0][2] = p[2]; q[1][1] = p[5]; q[1][2] = p[6]; q[3][2] = -1; }
    for (int j = 0; j < 4; ++j) {                        // gx.vert's clip rows for x, y and w, as AddDraw makes them
        c[0][j] = q[0][j] * (g_vpSx / 2.f) + q[3][j] * g_vpOx;
        c[1][j] = q[1][j] * g_vpSy + q[3][j] * g_vpOy;
        c[2][j] = q[3][j];
    }
    bool left = true, right = true, down = true, up = true;
    for (u32 l = 0; l < r.locals; ++l) {
        const DlBox& b = r.boxes[l];
        if (b.lo[0] > b.hi[0]) continue;                 // no vertex uses it
        const float* m = g_pal[base + l];
        float k[3][4];
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 4; ++j) k[i][j] = c[i][0] * m[j] + c[i][1] * m[4 + j] + c[i][2] * m[8 + j];
            k[i][3] += c[i][3];
        }
        for (int v = 0; v < 8; ++v) {
            const float x = v & 1 ? b.hi[0] : b.lo[0], y = v & 2 ? b.hi[1] : b.lo[1], z = v & 4 ? b.hi[2] : b.lo[2];
            const float cx = k[0][0] * x + k[0][1] * y + k[0][2] * z + k[0][3];
            const float cy = k[1][0] * x + k[1][1] * y + k[1][2] * z + k[1][3];
            const float cw = (k[2][0] * x + k[2][1] * y + k[2][2] * z + k[2][3]) * 1.02f;   // a little past the edge
            left &= cx < -cw; right &= cx > cw; down &= cy < -cw; up &= cy > cw;
        }
        if (!(left || right || down || up)) return false;
    }
    return left || right || down || up;
}
// At the first draw of a run (nothing pending): draws it from the cache and returns its bytes, or 0 to decode it,
// having perhaps started a recording.
u32 DlTry(const u8* src, const u8* p, const u8* end, u32 prim, u32 fmt) {
    static const bool off = [] {
        FILE* f = std::fopen("game:/zdlcache0.txt", "rb");
        if (f) std::fclose(f);
        if (!f) g_dlMem = xsdk_gpu_alloc(kDlBytes);
        xsdk_log_write("nsmbw360: gx: display-list cache %s", g_dlMem ? "on" : "off");
        return g_dlMem == nullptr;
    }();
    if (off || !g_ready) return 0;
    if (g_dlRuns.size() > 6000) { DlPrune(); if (g_dlRuns.size() > 5000) DlReset(); }
    const VtxPlan& pl = PlanFor(fmt);
    if (pl.rf->texMtxIdx && !TexMtxGpuOk(*pl.rf)) return 0;
    DlRun& r = g_dlRuns[DlKey(src, pl, fmt)];
    if (r.never) return 0;
    if (r.bytes) {
        bool same = r.bytes <= (u32)(end - p);
        if (same && r.checked != g_frame) {
            const u32 t0 = Ticks();
            same = DlContent(r, p) == r.hash;
            g_dlPerf.hashT += Ticks() - t0;
            r.checked = g_frame;
        }
        if (same) {
            if (!DlCanReplay(r)) return 0;
            if (g_palN + r.locals > kPal) {
                EmitBatch();
                g_palN = 1;
                g_palUp = 1;
                std::memset(g_palOf, 0, sizeof g_palOf);
            }
            const u32 base = g_palN;
            for (const DlEvent& e : r.events) {
                if (e.op == 0) { PalTake(g_pal[base + e.entry], e.pn); continue; }
                const Array& a = s.arrays[GX_POS_MTX_ARRAY + (e.op - 0x20) / 8];
                if (a.data) XfWrite(e.word & 0xFFF, MtxSrc((e.op - 0x20) / 8, a, e.word >> 16, ((e.word >> 12) & 0xF) + 1), ((e.word >> 12) & 0xF) + 1);
            }
            ++r.hits;
            ++g_dlPerf.hits;
            g_prim = r.prim;
            g_vfmt = fmt;
            if (DlOutside(r, base)) {
                ++g_dlPerf.culled;
                g_dlPerf.culledVerts += r.nverts;
                return r.bytes;
            }
            g_palN = base + r.locals;
            g_dlPerf.verts += r.nverts;
            g_stat = &r;
            g_statBase = base;
            g_rawN = r.nverts;
            g_rawFmt = r.fmt;
            g_texGpu = r.fmt.texMtxIdx;
            AddDraw();
            g_stat = nullptr;
            return r.bytes;
        }
        ++g_dlPerf.stale;
        if (r.hits > 120) r.misses = 0;                  // it seldom changes
        if (++r.misses >= 3) r.never = true;
        DlGiveUp(r); r.seen = 0;
        return 0;
    }
    if (r.firstFrame != g_frame) { r.firstFrame = g_frame; ++r.seen; }
    static const u32 need = [] { u32 v = 3; if (FILE* f = std::fopen("game:/zdlseen.txt", "rb")) { unsigned x; if (std::fscanf(f, "%u", &x) == 1) v = x; std::fclose(f); } return v; }();
    if (r.seen < need || g_frame < g_dlHold || g_diagFrame) return 0;
    // Recorded with an empty palette, so every matrix it uses is taken during it.
    EmitBatch();
    g_palN = 1;
    g_palUp = 1;
    std::memset(g_palOf, 0, sizeof g_palOf);
    g_recEvents.clear();
    g_recRun = &r;
    g_recStart = p;
    g_recEnd = nullptr;
    g_recKeep = 0;
    g_recOn = true;
    (void)prim;
    return 0;
}
void DlLog() {
    const float f = 1.f / 300.f;
    xsdk_log_write("nsmbw360: gx: cached lists per frame: %.1f drawn or skipped (%.0f verts drawn), %.1f of them off screen (%.0f verts), "
                   "hashing %.2f ms; %u built, %u changed, %u KB, %u evicted so far, %u runs",
                   g_dlPerf.hits * f, g_dlPerf.verts * f, g_dlPerf.culled * f, g_dlPerf.culledVerts * f,
                   g_dlPerf.hashT / 49875.f * f, (unsigned)g_dlPerf.builds, (unsigned)g_dlPerf.stale, (unsigned)(g_dlPos >> 10), (unsigned)g_dlEvicted, (unsigned)g_dlRuns.size());
    g_dlPerf = DlPerf{};
}

void RunCommandsList(const u8* p, u32 size) {
    const u8* const end = p + size;
    const u8* const start = p;           // a copy, if the list went through the worker's queue
    const u8* const src = g_dlSrc;       // the list in the game's memory
    g_dlSrc = nullptr;
    static const bool noMerge = [] { FILE* f = std::fopen("game:\\znomerge.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    while (p < end) {
        const u8 cmd = *p++;
        const u8 op = cmd & 0xF8;
        if (cmd == 0x00 || op == 0x48) continue;                                  // NOP, invalidate vertex cache
        // Anything but a draw or a matrix load ends the merged draws.
        if (g_usePend && !(cmd >= 0x80 && cmd <= 0xBF) && !(op >= 0x20 && op <= 0x38)) Flush();
        if (op == 0x60) { if (end - p < 4) return; const u32 tr = Ticks(); BpWrite(p[0], Be32(p) & 0xFFFFFF); g_perf.reg += Ticks() - tr; p += 4; continue; }
        if (op == 0x08) { if (end - p < 5) return; p += 5; continue; }
        if (op == 0x10) {
            if (end - p < 4) return;
            const u32 head = Be32(p), count = (head >> 16) + 1;
            p += 4;
            if ((u32)(end - p) < count * 4) return;
            { const u32 tr = Ticks(); XfWrite(head & 0xFFFF, p, count); g_perf.reg += Ticks() - tr; }
            p += count * 4;
            continue;
        }
        if (op >= 0x20 && op <= 0x38) {                                          // indexed XF loads A-D
            if (end - p < 4) return;
            const u32 v = Be32(p);
            p += 4;
            if (g_usePend && !XfLoadKeepsPending(op, v & 0xFFF, ((v >> 12) & 0xF) + 1)) Flush();
            const Array& a = s.arrays[GX_POS_MTX_ARRAY + (op - 0x20) / 8];
            { static u32 said, nul; if ((op != 0x20) && said++ < 20) xsdk_log_write("nsmbw360: gx: indexed XF load op %02X addr %03X len %u idx %u array %p stride %u", (unsigned)op, (unsigned)(v & 0xFFF), (unsigned)(((v >> 12) & 0xF) + 1), (unsigned)(v >> 16), a.data, (unsigned)a.stride); if (!a.data && nul++ < 5) xsdk_log_write("nsmbw360: gx: indexed XF load %02X with no array", (unsigned)op); }
            if (g_recOn) g_recEvents.push_back(DlEvent{op, 0, 0, v});
            if (a.data) XfWrite(v & 0xFFF, MtxSrc((op - 0x20) / 8, a, v >> 16, ((v >> 12) & 0xF) + 1), ((v >> 12) & 0xF) + 1);
            continue;
        }
        if (op == 0x40) { p += 8; continue; }                                    // nested CALL_DL: not followed
        if (cmd >= 0x80 && cmd <= 0xBF) {
            if (end - p < 2) return;
            const u16 count = Be16(p);
            p += 2;
            const u32 prim = op == 0x88 ? (u32)GX_QUADS : op, fmt = cmd & 7;
            PalRoom(PlanFor(fmt).rf->texMtxIdx ? 24 : 16);
            // The next draw of the list in the same format joins the pending ones (one AddDraw for them all).
            // Up to ~4k vertices a batch (512 KB of g_raw, which then stays in the Xenon's 1 MB L2 until AddDraw copies it out;
            // at 20000, 2.5 MB, every write and the copy's reads went to memory).
            static const u32 joinCap = [] { u32 v = 4096; if (FILE* f = std::fopen("game:\\zjoincap.txt", "rb")) { unsigned x; if (std::fscanf(f, "%u", &x) == 1 && x >= 64) v = x; std::fclose(f); } return v; }();
            const bool join = !noMerge && g_usePend && fmt == g_vfmt && g_rawN < joinCap && g_verts.empty();
            if (!join) {
                Flush();
                const u32 done = src && !noMerge ? DlTry(src + (p - 3 - start), p - 3, end, prim, fmt) : 0;
                if (done) { p = p - 3 + done; continue; }
            } else ++g_perf.merged;
            g_prim = prim;
            g_vfmt = fmt;
            const u32 base = g_rawN;
            static u32 sample = 0;
            if ((++sample & 15) == 0) {   // the time base read costs too: one primitive in 16 timed
                const u32 td = Ticks();
                p = DecodeVerts(p, end, count, g_vfmt);
                g_perf.dec += (Ticks() - td) * 16u;
            } else p = DecodeVerts(p, end, count, g_vfmt);
            g_perf.verts += count;
            if (noMerge) { Flush(); continue; }
            AppendPrimIdx(g_pendIdx, prim, base, g_rawN - base);
            g_usePend = true;
            if (g_recOn) { g_recEnd = p; g_recKeep = g_recEvents.size(); }
            continue;
        }
        static u32 unknown;
        if (unknown++ < 8) xsdk_log_write("nsmbw360: gx: unknown command 0x%02X, rest of the list skipped", cmd);
        return;
    }
}


// ---- texture copies ----------------------------------------------------------------------------------------------
// GXCopyTex: the EFB rectangle (in the target, at Transform's scale) resolved into g_copyTex, read back once the GPU
// is done, point-sampled to the destination's size and written to guest memory in the Wii's texture layout, where
// the game's texture objects then find it like any texture.
struct CopyState { u16 left = 0, top = 0, w = 0, h = 0, dstW = 0, dstH = 0; u32 fmt = GX_TF_RGBA8; bool mip = false; };
CopyState g_copy;

// The target pixel's 8-bit r, g, b, a: an A8R8G8B8 texture's texel, its bytes in memory A, R, G, B (the CPU's order;
// a resolve to an address instead, as EndFrame's, leaves B, G, R, A).
void CopyPixel(const XsdkTexture& tex, u32 x, u32 y, u8 out[4]) {
    // One 32-bit read: the texels are uncached GPU memory, where each access costs.
    const u32 o = xsdk_tiled_2d(std::min(x, kTargetW - 1), std::min(y, kTargetRows - 1), tex.pitch, 2);
    const u32 v = tex.texels[o / 4];
    out[0] = (u8)(v >> 16); out[1] = (u8)(v >> 8); out[2] = (u8)v; out[3] = (u8)(v >> 24);
}

// The copied texels (w by h, 0xRRGGBBAA) in the Wii's layout for fmt: blocks of bw by bh texels, rows of blocks
// strideW texels apart (GXSetTexCopyDst's width: a copy can land inside a bigger texture, a tileset atlas).
void EncodeCopy(u8* dst, u32 w, u32 h, u32 strideW, u32 fmt, const std::vector<u32>& rgba) {
    auto px = [&](u32 x, u32 y) { return x < w && y < h ? rgba[(size_t)y * w + x] : 0u; };
    auto ch = [](u32 c, int i) { return (u8)(c >> (24 - 8 * i)); };             // 0 r, 1 g, 2 b, 3 a
    auto lum = [&](u32 c) { return (u8)((ch(c, 0) * 77 + ch(c, 1) * 150 + ch(c, 2) * 29) >> 8); };
    u32 bw = 4, bh = 4, blockBytes = 32;
    switch (fmt) {
    case GX_TF_RGBA8: blockBytes = 64; break;
    case GX_TF_I4: bw = 8; bh = 8; break;
    case GX_TF_IA4: case GX_CTF_R8: case GX_CTF_G8: case GX_CTF_B8: case GX_CTF_A8: bw = 8; break;
    case GX_TF_RGB565: case GX_TF_RGB5A3: case GX_TF_IA8: case GX_CTF_RA8: case GX_CTF_RG8: case GX_CTF_GB8: break;
    default: fmt = GX_TF_I8; bw = 8; break;                                     // I8, and anything else as intensity
    }
    const u32 rowBlocks = (std::max(strideW, w) + bw - 1) / bw;
    for (u32 by = 0; by < h; by += bh)
        for (u32 bx = 0; bx < w; bx += bw) {
            u8* d = dst + ((by / bh) * rowBlocks + bx / bw) * blockBytes;
            auto put16 = [&](u16 v) { *d++ = (u8)(v >> 8); *d++ = (u8)v; };
            if (fmt == GX_TF_RGBA8) {
                for (u32 i = 0; i < 16; ++i) {
                    const u32 c = px(bx + (i & 3), by + (i >> 2));
                    d[i * 2] = ch(c, 3); d[i * 2 + 1] = ch(c, 0); d[32 + i * 2] = ch(c, 1); d[32 + i * 2 + 1] = ch(c, 2);
                }
                continue;
            }
            for (u32 y = 0; y < bh; ++y)
                for (u32 x = 0; x < bw; ++x) {
                    const u32 c = px(bx + x, by + y);
                    switch (fmt) {
                    case GX_TF_RGB565: put16((u16)((ch(c, 0) >> 3) << 11 | (ch(c, 1) >> 2) << 5 | ch(c, 2) >> 3)); break;
                    case GX_TF_RGB5A3:
                        if (ch(c, 3) >= 0xE0) put16((u16)(0x8000 | (ch(c, 0) >> 3) << 10 | (ch(c, 1) >> 3) << 5 | ch(c, 2) >> 3));
                        else put16((u16)((ch(c, 3) >> 5) << 12 | (ch(c, 0) >> 4) << 8 | (ch(c, 1) >> 4) << 4 | ch(c, 2) >> 4));
                        break;
                    case GX_TF_IA8: *d++ = ch(c, 3); *d++ = lum(c); break;
                    case GX_CTF_RA8: *d++ = ch(c, 3); *d++ = ch(c, 0); break;
                    case GX_CTF_RG8: *d++ = ch(c, 1); *d++ = ch(c, 0); break;
                    case GX_CTF_GB8: *d++ = ch(c, 2); *d++ = ch(c, 1); break;
                    case GX_TF_IA4: *d++ = (u8)((ch(c, 3) & 0xF0) | lum(c) >> 4); break;
                    case GX_TF_I4: if (x & 1) { *d = (u8)(*d | lum(c) >> 4); ++d; } else *d = (u8)(lum(c) & 0xF0); break;
                    case GX_CTF_R8: *d++ = ch(c, 0); break;
                    case GX_CTF_G8: *d++ = ch(c, 1); break;
                    case GX_CTF_B8: *d++ = ch(c, 2); break;
                    case GX_CTF_A8: *d++ = ch(c, 3); break;
                    default: *d++ = lum(c); break;
                    }
                }
        }
}

// A copy resolved into g_copyTex but not yet read back: done once the GPU has passed its fence, when a texture over
// its destination is about to be drawn, a copy is about to reuse its rectangle, or the frame ends. So the ~20 light
// textures a frame cost one wait, not twenty.
// lazy: a copy into part of a bigger texture (a tile animation into its atlas) isn't read back when the atlas is
// drawn, only at the frame's end, so it shows a frame late instead of stalling.
struct PendingCopy { void* dest; u32 bytes, x0, y0, x1, y1, fence, staging; CopyState c; float yScale, yStart; bool lazy; u32 pixelFmt = 1; };
std::vector<PendingCopy> g_pending;

bool CopyPendingAt(const void* data, u32 bytes) {
    const u8* p = static_cast<const u8*>(data);
    for (const PendingCopy& c : g_pending) {
        if (c.lazy) continue;
        const u8* d = static_cast<const u8*>(c.dest);
        if (p < d + c.bytes && d < p + bytes) return true;
    }
    return false;
}

// The cache's lines over a small copy's rows, dropped so that its reads see what the GPU wrote.
void FlushStaging(const PendingCopy& pc) {
    if (pc.staging < kCpuCopyTextures) return;
    const XsdkTexture& tex = StagingTex(pc.staging);
    for (u32 ty = pc.y0 / 32; ty <= (pc.y1 - 1) / 32; ++ty)
        for (u32 tx = pc.x0 / 32; tx <= (pc.x1 - 1) / 32; ++tx) {
            const char* p = reinterpret_cast<const char*>(const_cast<const uint32_t*>(tex.texels)) + (size_t)(ty * (tex.pitch / 32) + tx) * 4096;
            for (u32 k = 0; k < 4096; k += 128) asm volatile("dcbf 0,%0" : : "r"(p + k) : "memory");
        }
    asm volatile("sync" ::: "memory");
}
u32 Mix(u32 a, u32 b, u32 wb) {   // wb sixteenths of b
    const u32 wa = 16 - wb;
    return (((a & 0xFF00FF) * wa + (b & 0xFF00FF) * wb) >> 4 & 0xFF00FF) |
           (((a >> 8 & 0xFF00FF) * wa + (b >> 8 & 0xFF00FF) * wb) << 4 & 0xFF00FF00);
}
void ReadBackCopy(const PendingCopy& pc) {
    const CopyState& g = pc.c;
    FlushStaging(pc);
    // The source's size, halved by a mipmap copy's box filter (sampled here); GXSetTexCopyDst's width is the stride.
    const u32 w = std::max(1, g.w >> (g.mip ? 1 : 0)), h = std::max(1, g.h >> (g.mip ? 1 : 0));
    static std::vector<u32> rgba;
    rgba.resize((size_t)w * h);
    // The source pixels each destination texel stands for, sampled at its centre.
    const float fx = kEfbScaleX * g.w / w, fy = pc.yScale * g.h / h;
    const float sx = kEfbOffsetX + kEfbScaleX * g.left, sy = pc.yStart;
    // An EFB without alpha (BP 0x43 pixel format RGB8_Z24 or RGB565_Z16) copies alpha as 255 on the Wii; the
    // target here keeps whatever alpha the clears left (0), and the tile animations came out transparent.
    const u32 pf = pc.pixelFmt;
    const bool noAlpha = pf == 0 || pf == 2;
    {
        const XsdkTexture& src = StagingTex(pc.staging);
        static const int shiftX = [] { FILE* f = std::fopen("game:/zshift.txt", "rb"); int v = 0; if (f) { if (std::fscanf(f, "%d", &v) != 1) v = 0; std::fclose(f); } return v; }();
        const float xx = (w == 32 && h == 32) ? (float)shiftX : 0.f;
        static std::vector<u32> cols, rows;
        cols.resize(w);
        rows.resize(h);
        for (u32 x = 0; x < w; ++x) cols[x] = std::min((u32)(sx + (x + 0.5f + xx) * fx), kTargetW - 1);
        for (u32 y = 0; y < h; ++y) rows[y] = std::min((u32)(sy + (y + 0.5f) * fy), kTargetRows - 1);
        const u32 alpha = noAlpha ? 0xFFu : 0u;
        for (u32 y = 0; y < h; ++y) {
            const u32 ry = rows[y];
            u32* const line = &rgba[(size_t)y * w];
            u32 group = ~0u, base = 0;
            for (u32 x = 0; x < w; ++x) {
                const u32 cx = cols[x];
                if (cx >> 2 != group) { group = cx >> 2; base = xsdk_tiled_2d(cx & ~3u, ry, src.pitch, 2) / 4; }
                const u32 v = src.texels[base + (cx & 3)];       // ARGB; one 32-bit read (CopyPixel)
                line[x] = v << 8 | v >> 24 | alpha;
            }
        }
    }
    EncodeCopy(static_cast<u8*>(pc.dest), w, h, g.dstW, g.fmt, rgba);
    for (GpuCopy& o : g_gpuCopies)
        if (o.keep && o.dest == pc.dest) { o.hash = QuickHash(o.dest, o.keep); o.ready = true; }
    if (g_copyWritten[0].size() < 512) g_copyWritten[0].push_back(WrittenRange{static_cast<const u8*>(pc.dest), pc.bytes});
    if (pc.lazy) {
        const void* const dst = pc.dest;
        g_dirty.erase(std::remove_if(g_dirty.begin(), g_dirty.end(), [&](const DirtyRect& d) { return d.dest == dst; }), g_dirty.end());
        if (g_dirty.size() >= 256) g_dirty.erase(g_dirty.begin());
    }
    if (pc.lazy) {
        g_dirty.push_back(DirtyRect{static_cast<const u8*>(pc.dest), w, h, {}});
        if (w == 32 && h == 32 && pc.staging >= kCpuCopyTextures) {
            // The target has it at 64 across already; down, its ~50 whole rows become 64.
            std::vector<u32>& hi = g_dirty.back().hi;
            hi.resize(64 * 64);
            const XsdkTexture& tex = StagingTex(pc.staging);
            const u32 bx = (u32)sx, by = (u32)sy, rows = std::min<u32>((u32)(pc.yScale * 32), 64);
            static u32 src[64][64];
            for (u32 y = 0; y < rows; ++y)
                for (u32 x = 0, group = ~0u, base = 0; x < 64; ++x) {
                    const u32 cx = bx + x;
                    if (cx >> 2 != group) { group = cx >> 2; base = xsdk_tiled_2d(cx & ~3u, by + y, tex.pitch, 2) / 4; }
                    src[y][x] = tex.texels[base + (cx & 3)] | (noAlpha ? 0xFF000000u : 0u);
                }
            for (u32 y = 0; y < 64; ++y) {
                const float v = std::clamp((y + .5f) * rows / 64.f - .5f, 0.f, (float)(rows - 1));
                const u32 ya = (u32)v, yb = std::min(ya + 1, rows - 1), f = (u32)((v - ya) * 16.f);
                if (f == 0 || ya == yb) { std::memcpy(&hi[y * 64], src[ya], sizeof src[0]); continue; }
                for (u32 x = 0; x < 64; ++x) hi[y * 64 + x] = src[ya][x] == src[yb][x] ? src[ya][x] : Mix(src[ya][x], src[yb][x], f);
            }
        }
    }
    static std::vector<u64> seen;
    const u64 key = (u64)(uintptr_t)pc.dest << 24 ^ (u64)w << 12 ^ h ^ (u64)g.fmt << 56;
    if (seen.size() < 64 && std::find(seen.begin(), seen.end(), key) == seen.end() && (seen.push_back(key), true))
        xsdk_log_write("nsmbw360: gx: copy tex (%u,%u %ux%u) -> %ux%u fmt 0x%X at %p, target (%u,%u)-(%u,%u), texels %08X %08X %08X",
                       g.left, g.top, g.w, g.h, w, h, g.fmt, pc.dest, pc.x0, pc.y0, pc.x1, pc.y1, rgba[0],
                       rgba[rgba.size() / 2 + w / 2], rgba.back());
}

// The copies whose GPU work is done, in order (their fences land in order): read back without waiting. The game then
// sees a copy's texels from the next frame on, instead of stalling the CPU on the GPU in the middle of every frame
// (an earlier build on the console: ~28 ms a frame waiting, ~10 reading).
bool SyncCopies() {
    static const bool sync = [] { FILE* f = std::fopen("game:\\zsynccopy.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    return sync;
}
void ProcessDoneCopies() {
    size_t k = 0;
    while (k < g_pending.size() && xsdk_gpu_fence_done(g_pending[k].fence)) ++k;
    if (!k) return;
    const u32 t1 = Ticks();
    for (size_t i = 0; i < k; ++i) ReadBackCopy(g_pending[i]);
    g_pending.erase(g_pending.begin(), g_pending.begin() + k);
    g_perf.copyCpu += Ticks() - t1;
    ++g_copyEpoch;
}

void ProcessPendingCopies() {
    EmitBatch();   // the draws so far are in the target the copies read
    ++g_copyEpoch;
    if (g_pending.empty()) return;
    const u32 t0 = Ticks();
    xsdk_gpu_wait(g_pending.back().fence, 1000);   // fences land in order: the last covers them all
    const u32 t1 = Ticks();
    for (const PendingCopy& pc : g_pending) ReadBackCopy(pc);
    g_perf.copyWait += t1 - t0;
    g_perf.copyCpu += Ticks() - t1;
    g_pending.clear();
}

void CopyTex(void* dest, bool clear) {
    EmitBatch();
    HalfClose();
    FlushAll();
    // GXSetCopyClear: BP 0x4F holds A (bits 8-15) and R, 0x50 G (8-15) and B: what the EFB is cleared to after the copy.
    const u32 clearArgb = (s.bp[0x4F] >> 8 & 0xFF) << 24 | (s.bp[0x4F] & 0xFF) << 16 | (s.bp[0x50] >> 8 & 0xFF) << 8 | (s.bp[0x50] & 0xFF);
    { static u32 said; if (clear && said++ < 12) xsdk_log_write("nsmbw360: gx: copy clear colour %08X", clearArgb); }
    if (g_diagFrame) xsdk_log_write("nsmbw360: gx: C after draw %u: copy (%u,%u %ux%u) fmt 0x%X dst %ux%u clear %d argb %08X bp43 %06X", g_draws,
                                    g_copy.left, g_copy.top, g_copy.w, g_copy.h, g_copy.fmt, g_copy.dstW, g_copy.dstH, (int)clear, clearArgb, s.bp[0x43]);
    if (!dest || !g_inFrame || g_skip || g_copy.w == 0 || g_copy.h == 0) return;
    // The clear after a copy obeys the update masks, as on the Wii (Dolphin's ClearScreen): the world map copies the
    // EFB's alpha with colour updates off, and clearing the colour there wiped the map it had just drawn. Alpha alone
    // can't be cleared by a resolve, so it is left as it is. zcopyclearall.txt (diagnosis): the old clear of both.
    static const bool clearAll = [] { FILE* f = std::fopen("game:\\zcopyclearall.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    const bool clrClear = clear && (clearAll || s.colorUpdate), zClear = clear && (clearAll || s.zWrite);
    const float yScale = RowScale((float)g_copy.top), yStart = TargetRow((float)g_copy.top);
    auto align = [](float v) { return (u32)v & ~7u; };
    const u32 x0 = align(kEfbOffsetX + kEfbScaleX * g_copy.left), y0 = align(yStart);
    const u32 x1 = std::min<u32>(kTargetW, ((u32)std::ceil(kEfbOffsetX + kEfbScaleX * (g_copy.left + g_copy.w)) + 7) & ~7u);
    const u32 y1 = std::min<u32>(kTargetRows, ((u32)std::ceil(yStart + yScale * g_copy.h) + 7) & ~7u);
    if (x1 <= x0 || y1 <= y0) return;
    const u32 w = std::max(1, g_copy.w >> (g_copy.mip ? 1 : 0)), h = std::max(1, g_copy.h >> (g_copy.mip ? 1 : 0));
    ++g_perf.copies;
    const bool depth = (g_copy.fmt & 0x30) == 0x10;
    g_perf.copyPix += (u64)(x1 - x0) * (y1 - y0);
    if ((x1 - x0) * (y1 - y0) >= kTargetW * kTargetH / 4) ++g_perf.copyBig;
    if (depth) ++g_perf.copyDepth;
    GClock(1);
    struct CopyEnd { ~CopyEnd() { GClock(2); } } copyEnd;
    if (depth) {          // depth (GX_TF_Z8, Z16, Z24X8...)
        static const int value = [] { int v = 0; if (FILE* f = std::fopen("game:/zdepth.txt", "rb")) { if (std::fscanf(f, "%d", &v) != 1) v = 0; std::fclose(f); } return v; }();
        const u32 bytes = Bytes(TexObj{nullptr, (u16)std::max(w, (u32)g_copy.dstW), (u16)h, g_copy.fmt == GX_TF_Z8 ? GX_TF_I8 : g_copy.fmt == GX_TF_Z16 ? GX_TF_IA8 : GX_TF_RGBA8, 0, 0, 0, false});
        struct Set { const void* dest; u32 bytes, hash; };
        static Set set[4]; static u32 nset;
        Set* e = nullptr;
        for (Set& k : set) if (k.dest == dest && k.bytes == bytes) e = &k;
        if (!e || QuickHash(dest, bytes) != e->hash) {
            std::memset(dest, value, bytes);
            if (!e) { e = &set[nset++ % 4]; xsdk_log_write("nsmbw360: gx: depth copy %ux%u fmt 0x%X at %p: %d everywhere", w, h, g_copy.fmt, dest, value); }
            *e = Set{dest, bytes, QuickHash(dest, bytes)};
        }
        if (!clear) return;
    }
    auto overlaps = [&](u32 ax0, u32 ay0, u32 ax1, u32 ay1) { return x0 < ax1 && ax0 < x1 && y0 < ay1 && ay0 < y1; };
    // On the GPU: a colour copy into a rectangle of a pool texture no other copy of this frame or the last uses (a draw
    // may still sample last frame's), sampled there by the textures over its destination. zcpucopy.txt: read all back.
    static const bool cpuOnly = [] { FILE* f = std::fopen("game:\\zcpucopy.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    const bool colour = g_copy.fmt == GX_TF_RGBA8 || g_copy.fmt == GX_TF_RGB565 || g_copy.fmt == GX_TF_RGB5A3 ||
                        g_copy.fmt == GX_CTF_A8 || g_copy.fmt == GX_CTF_R8 || g_copy.fmt == GX_CTF_G8 || g_copy.fmt == GX_CTF_B8;
    const u32 copyChan = g_copy.fmt == GX_CTF_A8 ? 3u : g_copy.fmt == GX_CTF_R8 ? 0u : g_copy.fmt == GX_CTF_G8 ? 1u : g_copy.fmt == GX_CTF_B8 ? 2u : 4u;
    std::vector<PoolRect>& poolRects = g_poolRects;
    poolRects.erase(std::remove_if(poolRects.begin(), poolRects.end(), [&](const PoolRect& r) { return r.frame + 1 < g_frame || r.dest == dest; }),
                    poolRects.end());
    g_gpuCopies.erase(std::remove_if(g_gpuCopies.begin(), g_gpuCopies.end(), [&](const GpuCopy& o) { return o.dest == dest; }),
                      g_gpuCopies.end());
    int pool = -1;
    if (!cpuOnly && colour && !g_copy.mip && g_copy.dstW <= w)
        for (u32 k = 0; k < kAllCopyTextures && pool < 0; ++k) {
            if (k == kGpuCopyTextures) continue;          // the kept copy's
            if (k > kGpuCopyTextures) {
                static int more[kMoreCopyTextures];       // 0 not made, 1 made, -1 no memory
                int& m = more[k - kGpuCopyTextures - 1];
                if (m == 0) {
                    m = NT_SUCCESS(xsdk_texture_create(&g_copyPool[k], XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetRows, 1, true)) ? 1 : -1;
                    xsdk_log_write("nsmbw360: gx: another texture for copies: %s", m > 0 ? "made" : "no memory");
                }
                if (m < 0) continue;
            }
            bool free = true;
            for (const PoolRect& r : poolRects) if (r.pool == k && overlaps(r.x0, r.y0, r.x1, r.y1)) free = false;
            if (free) pool = (int)k;
        }
    if (pool >= 0) {
        // A read back still pending into this destination is older: drop it.
        g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(), [&](const PendingCopy& o) { return o.dest == dest; }), g_pending.end());
        xsdk_gpu_set_resolve_clears(clrClear, zClear);
        xsdk_gpu_resolve_texture_rect(&g_copyPool[pool], x0, y0, x1 - x0, y1 - y0, clearArgb);
        xsdk_gpu_set_resolve_clears(true, true);
        SetTallTarget();                                  // a resolve undoes the target
        poolRects.push_back(PoolRect{x0, y0, x1, y1, g_frame, (u32)pool, dest});
        if (g_gpuCopies.size() >= 256) g_gpuCopies.erase(g_gpuCopies.begin());
        g_gpuCopies.push_back(GpuCopy{dest, (kEfbOffsetX + kEfbScaleX * g_copy.left) / kTargetW, yStart / kTargetRows,
                                      kEfbScaleX * g_copy.w / kTargetW, yScale * g_copy.h / kTargetRows, g_frame, (u32)pool, copyChan});
        ++g_copyEpoch;   // the draw state cached for this destination's texture is stale
        return;
    }
    // Made at the same place last frame or the one before: an effect's, used at once. The texture alone, for this frame
    // and the next.
    struct Often { const void* dest; u32 frame, run; };
    static Often often[8]; static u32 nOften;
    bool repeated = false;
    if (g_copy.mip && g_copy.w >= 512 && colour) {
        Often* e = nullptr;
        for (Often& k : often) if (k.dest == dest) e = &k;
        if (!e) { e = &often[nOften++ % 8]; *e = Often{dest, g_frame, 0}; }
        else { e->run = g_frame - e->frame <= 2 ? e->run + 1 : 0; e->frame = g_frame; }
        repeated = e->run >= 3;
    }
    if (!cpuOnly && g_copy.mip && g_copy.w >= 512 && (g_copy.fmt == GX_TF_RGBA8 || repeated)) {
        static int have = -1;
        if (have < 0) have = NT_SUCCESS(xsdk_texture_create(&g_copyPool[kGpuCopyTextures], XSDK_FORMAT_A8R8G8B8, kTargetW, kTargetRows, 1, true));
        if (have == 1) {
            xsdk_gpu_set_resolve_clears(repeated && clrClear, repeated && zClear);
            xsdk_gpu_resolve_texture_rect(&g_copyPool[kGpuCopyTextures], x0, y0, x1 - x0, y1 - y0, repeated ? clearArgb : 0);
            xsdk_gpu_set_resolve_clears(true, true);
            SetTallTarget();
            for (GpuCopy& o : g_gpuCopies) if (o.keep || o.full) { o.keep = 0; o.frame = 0; }
            GpuCopy c{dest, (kEfbOffsetX + kEfbScaleX * g_copy.left) / kTargetW, yStart / kTargetRows,
                      kEfbScaleX * g_copy.w / kTargetW, yScale * g_copy.h / kTargetRows, g_frame, kGpuCopyTextures, copyChan};
            c.full = true;
            if (!repeated) c.keep = Bytes(TexObj{nullptr, (u16)w, (u16)h, g_copy.fmt, 0, 0, 0, false});
            g_gpuCopies.push_back(c);
            ++g_copyEpoch;
            if (repeated) {
                g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(), [&](const PendingCopy& o) { return o.dest == dest; }), g_pending.end());
                return;
            }
        }
    }
    if (!depth) {   // Which copies take the read back, for the log: format, size, mip, stride, 300 frames at a time.
        struct K { u32 fmt, w, h, dstW, mip, n; };
        static K seen[16]; static u32 nseen, lastLog;
        u32 i = 0;
        for (; i < nseen; ++i) if (seen[i].fmt == g_copy.fmt && seen[i].w == w && seen[i].h == h && seen[i].dstW == g_copy.dstW && seen[i].mip == g_copy.mip) break;
        if (i == nseen && nseen < 16) seen[nseen++] = K{g_copy.fmt, w, h, g_copy.dstW, g_copy.mip, 0};
        if (i < 16) ++seen[i].n;
        if (g_frame / 300 != lastLog) {
            lastLog = g_frame / 300;
            for (u32 j = 0; j < nseen; ++j)
                xsdk_log_write("nsmbw360: gx: read-back copies: fmt 0x%X %ux%u dstW %u mip %u: %u", seen[j].fmt, seen[j].w, seen[j].h, seen[j].dstW, seen[j].mip, seen[j].n);
            nseen = 0;
        }
    }
    // Read back, into a staging texture no pending copy uses. A pending copy to the same destination stays: they land
    // in order, and dropping it could starve a tile copied every frame.
    ProcessDoneCopies();
    u32 staging = ~0u;
    if (g_haveSmallCopy && x1 <= kSmallCopyW)
        for (u32 k = 0; k < kSmallCopyTextures && staging == ~0u; ++k) {
            const u32 cand = kCpuCopyTextures + (g_smallCopyNext + k) % kSmallCopyTextures;
            bool busy = false;
            for (const PendingCopy& pc : g_pending) if (pc.staging == cand) busy = true;
            if (!busy) { staging = cand; g_smallCopyNext = (cand - kCpuCopyTextures + 1) % kSmallCopyTextures; }
        }
    if (staging == ~0u) staging = g_cpuCopyNext++ % kCpuCopyTextures;
    for (u32 k = 0; k < kCpuCopyTextures && staging < kCpuCopyTextures; ++k) {
        const u32 cand = (staging + k) % kCpuCopyTextures;
        bool busy = false;
        for (const PendingCopy& pc : g_pending) if (pc.staging == cand && overlaps(pc.x0, pc.y0, pc.x1, pc.y1)) busy = true;
        if (!busy) { staging = cand; break; }
    }
    for (const PendingCopy& pc : g_pending)
        if (pc.staging == staging && overlaps(pc.x0, pc.y0, pc.x1, pc.y1)) { ProcessPendingCopies(); break; }
    xsdk_gpu_set_resolve_clears(clrClear, zClear);
    xsdk_gpu_resolve_texture_rect(&StagingTex(staging), x0, y0, x1 - x0, y1 - y0, clearArgb);
    xsdk_gpu_set_resolve_clears(true, true);
    SetTallTarget();                                      // a resolve undoes the target
    if (depth) return;                                    // only the clear was wanted
    if (g_copy.dstW > w) {
        // A tile animation: its picture lasts several frames, so each tile is read back every third one.
        struct Last { const void* dest; u32 frame; };
        static Last last[64]; static u32 lastN = 0;
        static const u32 every = [] { u32 v = 3; if (FILE* f = std::fopen("game:/zcopyevery.txt", "rb")) { unsigned x; if (std::fscanf(f, "%u", &x) == 1 && x) v = x; std::fclose(f); } return v; }();
        Last* e = nullptr;
        for (u32 i = 0; i < std::min(lastN, 64u) && !e; ++i) if (last[i].dest == dest) e = &last[i];
        if (e && g_frame - e->frame < every) return;
        if (!e) { e = &last[lastN++ % 64]; e->dest = dest; e->frame = g_frame - lastN % every; }   // spread over the frames
        else e->frame = g_frame;
    }
    TexObj sized{nullptr, (u16)std::max(w, (u32)g_copy.dstW), (u16)h, g_copy.fmt, 0, 0, 0, false};
    g_pending.push_back(PendingCopy{dest, Bytes(sized), x0, y0, x1, y1, xsdk_gpu_fence(), staging, g_copy, yScale, yStart,
                                    g_copy.dstW > w, s.bp[0x43] & 7});
}

void Matrix34(const void* mtx, float out[12]) { std::memcpy(out, mtx, 12 * sizeof(float)); }

} // namespace

extern "C" { unsigned long long g_hleDlTicks = 0, g_hleFifoTicks = 0; }   // the HLE's GX work on the game thread (gx_dl.cpp, gx_fifo.cpp)

// ---- the GX API --------------------------------------------------------------------------------------------------
#define GXQ(call) do { if (GxThreaded()) { GxPost([=]() { call; }); return; } call; } while (0)
namespace {

// ---- the GX worker (fix_gxthread.py) -------------------------------------------------------------------------------
// One producer (the game thread: its fibers all run on it) and one consumer (the worker). A record: its runner, its
// size, the call's lambda, then any data copied with it; a runner of nullptr skips to the ring's start.
struct GxRec { void (*run)(GxRec*); u32 size, dataBytes; };
constexpr u32 kGxRing = 8u << 20;            // the map peaked at ~3.3 MB
u8* g_gxRing = nullptr;
std::atomic<u32> g_gxHead{0}, g_gxTail{0};
std::atomic<u32> g_gxPosted{0}, g_gxDone{0};          // frames the game ended, frames the worker finished
std::atomic<bool> g_gxSleeping{false}, g_gameSleeping{false};
std::mutex g_gxMutex;
std::condition_variable g_gxWake, g_gameWake;
GXAttrType g_descMirror[GX_VA_MAX_ATTR] = {};          // the wanted descriptor (GXGetVtxDesc's answers), on the game thread
// What the worker has (or will, after the records queued), and the formats wanted; all start as State's (VtxSync).
GXAttrType g_descSent[GX_VA_MAX_ATTR] = {};
AttrFmt g_fmtWant[GX_MAX_VTXFMT][GX_VA_MAX_ATTR], g_fmtSent[GX_MAX_VTXFMT][GX_VA_MAX_ATTR];
bool g_descDirty = false;
u32 g_fmtDirty = 0;
u32 g_gxHeadLocal = 0;

uint32_t GxWorkerMain(void*);
bool GxThreaded() {
    if (g_gxMode >= 0) return g_gxMode == 1;
    FILE* f = std::fopen("game:\\zgxthread0.txt", "rb");
    if (f) std::fclose(f);
    g_gxMode = 0;
    if (f) { xsdk_log_write("nsmbw360: gx: worker thread off (zgxthread0.txt)"); return false; }
    g_gxRing = static_cast<u8*>(std::malloc(kGxRing + 128));
    if (!g_gxRing) { xsdk_log_write("nsmbw360: gx: no memory for the worker's queue"); return false; }
    g_gxRing = reinterpret_cast<u8*>((reinterpret_cast<uintptr_t>(g_gxRing) + 127) & ~uintptr_t(127));
    HANDLE h = 0;
    // on 4 the worker shared the game's own hardware thread (time-sliced, not in
    // parallel). 5 is the same core's other thread, nearly idle (IO and the log). zgx4.txt: 4.
    unsigned hw = 5;
    if (FILE* g = std::fopen("game:/zgx4.txt", "rb")) { std::fclose(g); hw = 4; }
    if (!NT_SUCCESS(xsdk_thread_create_on(&h, 1u << 20, GxWorkerMain, nullptr, hw))) {
        xsdk_log_write("nsmbw360: gx: worker thread failed to start");
        return false;
    }
    g_gxMode = 1;
    xsdk_log_write("nsmbw360: gx: worker thread on hardware thread %u", hw);
    return true;
}
inline void GxPause() { asm volatile("or 1,1,1\n\tor 2,2,2" ::: "memory"); }   // low then medium thread priority: a spin's hint
void GxWakeGame() {
    if (g_gameSleeping.load(std::memory_order_seq_cst)) { std::lock_guard<std::mutex> lk(g_gxMutex); g_gameWake.notify_all(); }
}
// Waits on the game thread until pred(), spinning briefly first.
void GxFlushHead();
template <class P> void GxGameWait(P pred) {
    if (pred()) return;
    GxFlushHead();                                     // what the worker hasn't seen yet first
    const u32 t0 = Ticks();
    for (int i = 0; i < 2000 && !pred(); ++i) GxPause();
    while (!pred()) {
        std::unique_lock<std::mutex> lk(g_gxMutex);
        g_gameSleeping.store(true, std::memory_order_seq_cst);
        if (!pred()) g_gameWake.wait_for(lk, std::chrono::milliseconds(2));
        g_gameSleeping.store(false, std::memory_order_seq_cst);
    }
    { const u32 w = Ticks() - t0; g_gameWaitTicks.fetch_add(w, std::memory_order_relaxed); g_gameWaitAll.fetch_add(w, std::memory_order_relaxed); }
}
// Room for `bytes` (a multiple of 16) at the head, wrapping with a skip record if the ring's end is too near.
u32 g_gxTailSeen = 0;        // the worker's tail when last read: what is free by it is free
u32 g_gxZeroed = 0;          // the lines up to here are in the cache (a multiple of 128)
inline void GxRoom(u32 bytes) {
    if (g_gxHeadLocal + bytes - g_gxTailSeen <= kGxRing) return;
    GxGameWait([&] { g_gxTailSeen = g_gxTail.load(std::memory_order_acquire); return g_gxHeadLocal + bytes - g_gxTailSeen <= kGxRing; });
}
// A run of BP registers being written at the head, not published yet: anything else that goes into the queue, or
// shows the head to the worker, ends it first.
u8* g_bpRun = nullptr;
u32 g_bpRunN = 0;
void GxEndBpRun();
u8* GxReserve(u32 bytes) {
    if (g_bpRun) GxEndBpRun();
    u32 off = g_gxHeadLocal % kGxRing;
    if (kGxRing - off < bytes) {
        const u32 skip = kGxRing - off;
        GxRoom(skip);
        GxRec* r = reinterpret_cast<GxRec*>(g_gxRing + off);
        r->run = nullptr; r->size = skip; r->dataBytes = 0;
        g_gxHeadLocal += skip;
        off = 0;
    }
    GxRoom(bytes);
    static const bool noZero = [] { FILE* f = std::fopen("game:/zdcbz0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    // Lines from the first one nothing has been written to: never the one the head is in the middle of.
    const u32 first = (g_gxHeadLocal + 127) & ~127u;
    if ((s32)(first - g_gxZeroed) > 0) g_gxZeroed = first;
    for (; (s32)(g_gxHeadLocal + bytes - g_gxZeroed) > 0; g_gxZeroed += 128) {
        if (noZero || g_gxZeroed + 128 - g_gxTailSeen > kGxRing) continue;   // the worker may still read some of it
        u8* const line = g_gxRing + g_gxZeroed % kGxRing;
        asm volatile("dcbzl 0,%0" ::"r"(line) : "memory");
    }
    return g_gxRing + off;
}
// Records reach the worker in groups (a seq_cst store is a full sync on the Xenon): every 64 records or 256 KB, at
// display lists, at the frame's end, and before the game waits on the worker.
u32 g_gxPublished = 0, g_gxUnpub = 0;
void GxFlushHead() {
    if (g_bpRun) GxEndBpRun();
    if (g_gxPublished == g_gxHeadLocal) return;
    g_gxPublished = g_gxHeadLocal;
    g_gxUnpub = 0;
    g_gxHead.store(g_gxHeadLocal, std::memory_order_seq_cst);
    const u32 used = g_gxHeadLocal - g_gxTail.load(std::memory_order_relaxed);
    if (used > g_gxQueuePeak.load(std::memory_order_relaxed)) g_gxQueuePeak.store(used, std::memory_order_relaxed);
    if (g_gxSleeping.load(std::memory_order_seq_cst)) { std::lock_guard<std::mutex> lk(g_gxMutex); g_gxWake.notify_one(); }
}
void GxPublish(u32 bytes) {
    g_gxHeadLocal += bytes;
    if (++g_gxUnpub >= 64 || g_gxHeadLocal - g_gxPublished >= (256u << 10)) GxFlushHead();
}
// a display list published the head every call (two full syncs, and a mutex + notify when the worker slept):
// 748 lists a frame on the W4 map. Every 8th now; GxPublish still flushes at 64 records / 256 KB.
void GxFlushHeadDl() { static u32 n; if ((++n & 7u) == 0) GxFlushHead(); }
constexpr u32 kBpRunMax = 60, kBpRunHead = (u32)((sizeof(GxRec) + 15) & ~15u);
void GxEndBpRun() {
    u8* const at = g_bpRun;
    g_bpRun = nullptr;
    GxRec* const r = reinterpret_cast<GxRec*>(at);
    r->run = [](GxRec* rec) {
        const u32* const w = reinterpret_cast<const u32*>(reinterpret_cast<u8*>(rec) + kBpRunHead);
        for (u32 i = 0; i < rec->dataBytes; ++i) BpWrite(w[i] >> 24, w[i] & 0xFFFFFF);
    };
    r->size = kBpRunHead + ((g_bpRunN * 4 + 15) & ~15u);
    r->dataBytes = g_bpRunN;
    GxPublish(r->size);
}
inline void GxPostBp(u32 word) {
#ifdef XN_PTCHECK
    { u32 at = word >> 24; if (at >= 0xE0 && at <= 0xE7 && (word & 0x800000)) at += 0x20; g_ptBp[at & 255] = word & 0xFFFFFF; }
#endif
    if (!g_bpRun) {
        g_bpRun = GxReserve(kBpRunHead + kBpRunMax * 4);
        g_bpRunN = 0;
    }
    reinterpret_cast<u32*>(g_bpRun + kBpRunHead)[g_bpRunN] = word;
    if (++g_bpRunN == kBpRunMax) GxEndBpRun();
}
template <class F> void GxPost(F&& fn) {
    using Fn = std::decay_t<F>;
    static_assert(sizeof(Fn) <= 96, "a GX call's arguments");
    const u32 bytes = (u32)((sizeof(GxRec) + 15) & ~15u) + (u32)((sizeof(Fn) + 15) & ~15u);
    u8* at = GxReserve(bytes);
    GxRec* r = reinterpret_cast<GxRec*>(at);
    new (at + ((sizeof(GxRec) + 15) & ~15u)) Fn(std::forward<F>(fn));
    r->run = [](GxRec* rec) {
        Fn* f = reinterpret_cast<Fn*>(reinterpret_cast<u8*>(rec) + ((sizeof(GxRec) + 15) & ~15u));
        (*f)();
        f->~Fn();
    };
    r->size = bytes; r->dataBytes = 0;
    GxPublish(bytes);
}
// The same with `n` bytes from src copied into the record, handed to fn(copy, n).
template <class F> void GxPostData(const void* src, u32 n, F&& fn) {
    using Fn = std::decay_t<F>;
    static_assert(sizeof(Fn) <= 96, "a GX call's arguments");
    constexpr u32 hdr = (u32)((sizeof(GxRec) + 15) & ~15u), fnb = (u32)((sizeof(Fn) + 15) & ~15u);
    const u32 bytes = hdr + fnb + ((n + 15) & ~15u);
    if (bytes > kGxRing / 4) { GxDrainThen([&] { fn(static_cast<const u8*>(src), n); }); return; }
    u8* at = GxReserve(bytes);
    GxRec* r = reinterpret_cast<GxRec*>(at);
    new (at + hdr) Fn(std::forward<F>(fn));
    if (n) std::memcpy(at + hdr + fnb, src, n);
    r->run = [](GxRec* rec) {
        u8* base = reinterpret_cast<u8*>(rec);
        Fn* f = reinterpret_cast<Fn*>(base + hdr);
        (*f)(base + hdr + fnb, rec->dataBytes);
        f->~Fn();
    };
    r->size = bytes; r->dataBytes = n;
    GxPublish(bytes);
}
// Everything queued done (the worker idle at the head).
void GxDrain() {
    if (g_gxMode != 1) return;
    GxFlushHead();
    const u32 h = g_gxHeadLocal;
    GxGameWait([&] { return g_gxTail.load(std::memory_order_acquire) == h; });
}
template <class F> void GxDrainThen(F&& fn) { GxDrain(); fn(); }
// At a frame's end: wait while the worker is more than one frame behind.
void GxPace(u32 posted) {
    static const u32 behind = [] { FILE* f = std::fopen("game:/zpace2.txt", "rb"); if (f) std::fclose(f); return f ? 2u : 1u; }();
    GxGameWait([&] { return posted - g_gxDone.load(std::memory_order_acquire) <= behind; });
}
struct GxProf { uintptr_t fn; u64 ticks; u32 n; };
std::vector<GxProf> g_gxProf;
void GxProfAdd(uintptr_t fn, u32 ticks) {
    for (GxProf& p : g_gxProf) if (p.fn == fn) { p.ticks += ticks; ++p.n; return; }
    g_gxProf.push_back(GxProf{fn, ticks, 1});
}
void GxProfLog() {
    std::sort(g_gxProf.begin(), g_gxProf.end(), [](const GxProf& a, const GxProf& b) { return a.ticks > b.ticks; });
    for (size_t i = 0; i < g_gxProf.size() && i < 12; ++i)
        xsdk_log_write("nsmbw360: gxprof: %08X %.2f ms a frame, %.0f calls", (unsigned)g_gxProf[i].fn, g_gxProf[i].ticks / 49875.0 / 300.0, g_gxProf[i].n / 300.0);
    g_gxProf.clear();
}
uint32_t GxWorkerMain(void*) {
    u32 tail = g_gxTail.load(std::memory_order_relaxed);
    for (;;) {
        u32 head = g_gxHead.load(std::memory_order_acquire);
        if (head == tail) {
            for (int i = 0; i < 4000 && (head = g_gxHead.load(std::memory_order_acquire)) == tail; ++i) GxPause();
            if (head == tail) {
                std::unique_lock<std::mutex> lk(g_gxMutex);
                g_gxSleeping.store(true, std::memory_order_seq_cst);
                while ((head = g_gxHead.load(std::memory_order_seq_cst)) == tail) g_gxWake.wait_for(lk, std::chrono::milliseconds(5));
                g_gxSleeping.store(false, std::memory_order_seq_cst);
            }
        }
        static const bool prof = [] { FILE* f = std::fopen("game:/zgxprof.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        const u32 busy0 = Ticks();
        struct Busy { u32 t0; ~Busy() { g_workerBusy += Ticks() - t0; } } busy{busy0};
        while (tail != head) {
            GxRec* r = reinterpret_cast<GxRec*>(g_gxRing + tail % kGxRing);
            const u32 size = r->size; __builtin_prefetch(reinterpret_cast<u8*>(r) + size + 256);
            ++g_workerRecs;
            if (g_rawOpen && reinterpret_cast<void (*)(void*)>(r->run) != g_rawRun && r->run) { g_rawOpen = false; Flush(); }
            g_curRun = reinterpret_cast<void (*)(void*)>(r->run);
            if (r->run) {
                if (prof) {
                    auto* const fn = r->run;
                    const u32 tp = Ticks();
                    fn(r);
                    GxProfAdd(reinterpret_cast<uintptr_t>(fn), Ticks() - tp);
                } else r->run(r);
            }
            tail += size;
            g_gxTail.store(tail, std::memory_order_release);
            if (g_gameSleeping.load(std::memory_order_relaxed)) GxWakeGame();
        }
    }
    return 0;
}

} // namespace

extern "C" {
void GXInitShadowRegisterIds() {}
GXFifoObj* Q_GXInit(void*, u32) { Init(); return nullptr; }
void Q_GXSetVtxDesc(GXAttr attr, GXAttrType type) { ++g_vtxGen; if (attr < GX_VA_MAX_ATTR) s.desc[attr] = type; }
void Q_GXClearVtxDesc() { ++g_vtxGen; std::fill(std::begin(s.desc), std::end(s.desc), GX_NONE); s.desc[GX_VA_POS] = GX_DIRECT; }
void Q_GXGetVtxDesc(GXAttr attr, GXAttrType* type) { *type = attr < GX_VA_MAX_ATTR ? s.desc[attr] : GX_NONE; }
void Q_GXSetVtxAttrFmt(GXVtxFmt f, GXAttr attr, GXCompCnt cnt, GXCompType type, u8 frac) {
    ++g_vtxGen;
    if (f < GX_MAX_VTXFMT && attr < GX_VA_MAX_ATTR) s.fmt[f][attr] = AttrFmt{(u8)cnt, (u8)type, frac};
}
void Q_GXSetArray(GXAttr attr, const void* data, u32, u8 stride, bool) {
    if (attr >= GX_POS_MTX_ARRAY && attr < GX_POS_MTX_ARRAY + 3) g_mtxSnap[attr - GX_POS_MTX_ARRAY].bytes = 0;
    if (attr < GX_VA_MAX_ATTR) s.arrays[attr] = Array{static_cast<const u8*>(data), stride};
}
void Q_GXBegin(GXPrimitive type, GXVtxFmt fmt, u16) { Flush(); g_prim = type; g_vfmt = fmt; g_curOpen = false; }
void Q_GXEnd() { Flush(); }
void Q_GXPosition3f32(f32 x, f32 y, f32 z) { StartVertex(); g_cur.pos[0] = x; g_cur.pos[1] = y; g_cur.pos[2] = z; }
void Q_GXPosition2f32(f32 x, f32 y) { Q_GXPosition3f32(x, y, 0); }
#define POS3(name, T) void name(T x, T y, T z) { const float k = Scale(s.fmt[g_vfmt][GX_VA_POS].frac); Q_GXPosition3f32(x * k, y * k, z * k); }
#define POS2(name, T) void name(T x, T y) { const float k = Scale(s.fmt[g_vfmt][GX_VA_POS].frac); Q_GXPosition3f32(x * k, y * k, 0); }
POS3(Q_GXPosition3s16, s16) POS3(Q_GXPosition3u16, u16) POS3(Q_GXPosition3s8, s8) POS3(Q_GXPosition3u8, u8)
POS2(Q_GXPosition2s16, s16) POS2(Q_GXPosition2u16, u16) POS2(Q_GXPosition2s8, s8) POS2(Q_GXPosition2u8, u8)
void Q_GXNormal3f32(f32 x, f32 y, f32 z) { g_cur.nrm[0] = x; g_cur.nrm[1] = y; g_cur.nrm[2] = z; }
void Q_GXNormal3s16(s16 x, s16 y, s16 z) { Q_GXNormal3f32(x / 16384.f, y / 16384.f, z / 16384.f); }
void Q_GXNormal3u16(u16 x, u16 y, u16 z) { Q_GXNormal3f32(x / 16384.f, y / 16384.f, z / 16384.f); }
void Q_GXNormal3s8(s8 x, s8 y, s8 z) { Q_GXNormal3f32(x / 64.f, y / 64.f, z / 64.f); }
void Q_GXNormal3u8(u8 x, u8 y, u8 z) { Q_GXNormal3f32(x / 64.f, y / 64.f, z / 64.f); }
void Q_GXColor4u8(u8 r, u8 g, u8 b, u8 a) { g_cur.clr[0] = r * (1.f / 255.f); g_cur.clr[1] = g * (1.f / 255.f); g_cur.clr[2] = b * (1.f / 255.f); g_cur.clr[3] = a * (1.f / 255.f); g_cur.hasClr = true; }
void Q_GXColor3u8(u8 r, u8 g, u8 b) { Q_GXColor4u8(r, g, b, 255); }
void Q_GXTexCoord2f32(f32 u, f32 v) { const u32 i = g_tcIndex++ & 7; g_cur.uv[i][0] = u; g_cur.uv[i][1] = v; }
void Q_GXTexCoord1f32(f32 u) { Q_GXTexCoord2f32(u, 0); }
#define TC2(name, T) void name(T u, T v) { const float k = Scale(s.fmt[g_vfmt][GX_VA_TEX0 + (g_tcIndex & 7)].frac); Q_GXTexCoord2f32(u * k, v * k); }
#define TC1(name, T) void name(T u) { const float k = Scale(s.fmt[g_vfmt][GX_VA_TEX0 + (g_tcIndex & 7)].frac); Q_GXTexCoord2f32(u * k, 0); }
TC2(Q_GXTexCoord2s16, s16) TC2(Q_GXTexCoord2u16, u16) TC2(Q_GXTexCoord2s8, s8) TC2(Q_GXTexCoord2u8, u8)
TC1(Q_GXTexCoord1s16, s16) TC1(Q_GXTexCoord1u16, u16) TC1(Q_GXTexCoord1s8, s8) TC1(Q_GXTexCoord1u8, u8)
void Q_GXMatrixIndex1u8(GXAttr, u8 index) { StartVertex(); g_cur.pnMtx = index; g_curOpen = true; }

void Q_GXLoadPosMtxImm(const void* mtx, u32 id) { PalRetire(id & 0x3F, 3); Matrix34(mtx, XfMtx(id)); }
void GXLoadNrmMtxImm(const void*, u32) {}
void Q_GXLoadTexMtxImm(const void* mtx, u32 id, GXTexMtxType type) {
    { static u32 said; if (said++ < 30) xsdk_log_write("nsmbw360: gx: GXLoadTexMtxImm id %u type %u", (unsigned)id, (unsigned)type); }
    // A 2x4 matrix is 8 words: the next matrix starts right after it, so nothing past them is touched.
    float* m = XfMtx(id);
    PalRetire(id & 0x3F, 3);
    if (type == GX_MTX2x4) std::memcpy(m, mtx, 8 * sizeof(float));
    else Matrix34(mtx, m);
}
void Q_GXSetCurrentMtx(u32 id) { s.currentMtx = id; }
void Q_GXSetProjection(const void* mtx, GXProjectionType type) { std::memcpy(s.proj, mtx, 16 * sizeof(float)); s.ortho = type == GX_ORTHOGRAPHIC; }
void Q_GXSetViewport(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) { s.vpX = left; s.vpY = top; s.vpW = wd; s.vpH = ht; s.vpNear = nearz; s.vpFar = farz; }
void Q_GXSetViewportJitter(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz, u32) { Q_GXSetViewport(left, top, wd, ht, nearz, farz); }
void Q_GXSetScissor(u32 l, u32 t, u32 w, u32 h) { s.scX = (s32)l; s.scY = (s32)t; s.scW = (s32)w; s.scH = (s32)h; }
void GXSetScissorBoxOffset(s32, s32) {}
void GXSetClipMode(GXClipMode) {}

void GXInitTexObj(GXTexObj* obj, const void* data, u16 w, u16 h, GXTexFmt fmt, GXTexWrapMode ws, GXTexWrapMode wt, GXBool) {
    TexObj t{data, w, h, (u32)fmt, (u32)ws, (u32)wt, 0, false};
    std::memcpy(obj, &t, sizeof t);
}
void GXInitTexObjCI(GXTexObj* obj, const void* data, u16 w, u16 h, GXCITexFmt fmt, GXTexWrapMode ws, GXTexWrapMode wt, GXBool, u32 tlut) {
    TexObj t{data, w, h, (u32)fmt, (u32)ws, (u32)wt, tlut, true};
    std::memcpy(obj, &t, sizeof t);
}
void GXInitTexObjData(GXTexObj* obj, const void* data) { TexObj t; std::memcpy(&t, obj, sizeof t); t.data = data; std::memcpy(obj, &t, sizeof t); }
void GXInitTexObjWrapMode(GXTexObj* obj, GXTexWrapMode ws, GXTexWrapMode wt) { TexObj t; std::memcpy(&t, obj, sizeof t); t.wrapS = ws; t.wrapT = wt; std::memcpy(obj, &t, sizeof t); }
void GXInitTexObjTlut(GXTexObj* obj, u32 tlut) { TexObj t; std::memcpy(&t, obj, sizeof t); t.tlut = tlut; std::memcpy(obj, &t, sizeof t); }
void GXInitTexObjLOD(GXTexObj* obj, GXTexFilter, GXTexFilter mag, f32, f32, f32, GXBool, GXBool, GXAnisotropy) { TexObj t; std::memcpy(&t, obj, sizeof t); t.nearest = mag == GX_NEAR; std::memcpy(obj, &t, sizeof t); }
void GXInitTexObjUserData(GXTexObj*, void*) {}
void Q_GXLoadTexObj(GXTexObj* obj, GXTexMapID id) { if (id < GX_MAX_TEXMAP) std::memcpy(&s.maps[id], obj, sizeof(TexObj)); }
void GXInitTlutObj(GXTlutObj* obj, const void* lut, GXTlutFmt fmt, u16 n) { TlutObj t{lut, (u32)fmt, n}; std::memcpy(obj, &t, sizeof t); }
void Q_GXLoadTlut(const GXTlutObj* obj, u32 name) { if (name < 20) std::memcpy(&s.tluts[name], obj, sizeof(TlutObj)); }
// GXLoadTlut as the SDK does it, with the region the game's tlutRegionCallback gives the name (its BP 0x65 value: TMEM
// offset in 512-byte units, load count in 16-entry units): the region's count of entries from the palette go into the
// TMEM copy, and a CI texture reads TMEM from the region's offset on. Texels past a small palette's entries read what
// other loads left there: the World 2 map backdrop's C8 strata use them (taken as transparent black, black stripes).
u16 g_tmemGen = 0;
void Q_GXLoadTlutRegion(const GXTlutObj* obj, u32 name, u32 bp) {
    if (name >= 20) return;
    TlutObj t;
    std::memcpy(&t, obj, sizeof t);
    const u32 off = (bp & 0x3FF) << 9, count = ((bp >> 10) & 0x7FF) * 16;
    if (off >= sizeof g_tmemTlut) { s.tluts[name] = t; return; }
    const u32 room = (u32)sizeof g_tmemTlut - off;
    u8* const at = g_tmemTlut + off;
    if (t.data && count) {
        // zregioncount.txt: the region's count of entries (reads past the palette: TEX0 bytes, green); else the object's
        static const bool regionCount = [] { FILE* f = std::fopen("game:/zregioncount.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        const u32 bytes = std::min<u32>((regionCount ? count : std::min<u32>(count, t.n)) * 2u, room);
        if (std::memcmp(at, t.data, bytes) != 0) { std::memcpy(at, t.data, bytes); ++g_tmemGen; }
    }
    TlutObj r{at, t.fmt, (u16)std::min<u32>(std::max<u32>(count, 256u), room / 2u)};
    r.gen = g_tmemGen;
    s.tluts[name] = r;
}
void GXInvalidateTexAll() {}
void GXDestroyTexObj(GXTexObj*) {}
void GXDestroyTlutObj(GXTlutObj*) {}
void GXDestroyCopyTex(void*) {}
u32 GXGetTexBufferSize(u16 w, u16 h, u32 fmt, GXBool, u8) { TexObj t{nullptr, w, h, fmt, 0, 0, 0, false}; return Bytes(t); }

void Q_GXSetNumTevStages(u8 n) { s.numTev = n; }
void Q_GXSetTevOrder(GXTevStageID st, GXTexCoordID coord, GXTexMapID map, GXChannelID chan) {
    if (st < GX_MAX_TEVSTAGE) {
        s.tev[st].texCoord = coord; s.tev[st].texMap = map & 0xFF;
        s.tev[st].rasZero = chan == GX_COLOR_ZERO || chan == GX_COLOR_NULL;
    }
}
void Q_GXSetTevColorIn(GXTevStageID st, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d) {
    if (st < GX_MAX_TEVSTAGE) { auto& t = s.tev[st]; t.colorIn[0] = a; t.colorIn[1] = b; t.colorIn[2] = c; t.colorIn[3] = d; }
}
void Q_GXSetTevAlphaIn(GXTevStageID st, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d) {
    if (st < GX_MAX_TEVSTAGE) { auto& t = s.tev[st]; t.alphaIn[0] = a; t.alphaIn[1] = b; t.alphaIn[2] = c; t.alphaIn[3] = d; }
}
void Q_GXSetTevColorOp(GXTevStageID st, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool, GXTevRegID) {
    if (st < GX_MAX_TEVSTAGE) { s.tev[st].cOp = op; s.tev[st].cBias = bias; s.tev[st].cScale = scale; }
}
void Q_GXSetTevAlphaOp(GXTevStageID st, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool, GXTevRegID) {
    if (st < GX_MAX_TEVSTAGE) { s.tev[st].aOp = op; s.tev[st].aBias = bias; s.tev[st].aScale = scale; }
}
void Q_GXSetTevOp(GXTevStageID st, GXTevMode mode) {
    const bool first = st == GX_TEVSTAGE0;
    const GXTevColorArg cprev = first ? GX_CC_RASC : GX_CC_CPREV;
    const GXTevAlphaArg aprev = first ? GX_CA_RASA : GX_CA_APREV;
    switch (mode) {
    case GX_MODULATE: Q_GXSetTevColorIn(st, GX_CC_ZERO, GX_CC_TEXC, cprev, GX_CC_ZERO); Q_GXSetTevAlphaIn(st, GX_CA_ZERO, GX_CA_TEXA, aprev, GX_CA_ZERO); break;
    case GX_DECAL: Q_GXSetTevColorIn(st, cprev, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO); Q_GXSetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, aprev); break;
    case GX_BLEND: Q_GXSetTevColorIn(st, cprev, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO); Q_GXSetTevAlphaIn(st, GX_CA_ZERO, GX_CA_TEXA, aprev, GX_CA_ZERO); break;
    case GX_REPLACE: Q_GXSetTevColorIn(st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC); Q_GXSetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA); break;
    default: Q_GXSetTevColorIn(st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, cprev); Q_GXSetTevAlphaIn(st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, aprev); break;
    }
    Q_GXSetTevColorOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
    Q_GXSetTevAlphaOp(st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}
void Q_GXSetTevColor(GXTevRegID id, GXColor c) { if (g_diagFrame) xsdk_log_write("nsmbw360: gx: APICOL %u = %02X%02X%02X%02X before draw %u", (unsigned)id, c.r, c.g, c.b, c.a, g_draws); s.tevReg[id & 3] = GXColorS10{c.r, c.g, c.b, c.a}; }
void Q_GXSetTevColorS10(GXTevRegID id, GXColorS10 c) {
    if (g_diagFrame) xsdk_log_write("nsmbw360: gx: APICOL10 %u = %d %d %d %d before draw %u", (unsigned)id, c.r, c.g, c.b, c.a, g_draws);
    s.tevReg[id & 3] = c;
}
void Q_GXSetTevKColor(GXTevKColorID id, GXColor c) { s.kColor[id & 3] = c; }
void Q_GXSetTevKColorSel(GXTevStageID st, GXTevKColorSel sel) { if (st < GX_MAX_TEVSTAGE) s.tev[st].kc = sel; }
void Q_GXSetTevKAlphaSel(GXTevStageID st, GXTevKAlphaSel sel) { if (st < GX_MAX_TEVSTAGE) s.tev[st].ka = sel; }
void Q_GXSetTevSwapMode(GXTevStageID st, GXTevSwapSel ras, GXTevSwapSel tex) { if (st < GX_MAX_TEVSTAGE) { s.tev[st].rswap = (u32)ras; s.tev[st].tswap = (u32)tex; } }
void Q_GXSetTevSwapModeTable(GXTevSwapSel tab, GXTevColorChan r, GXTevColorChan g, GXTevColorChan b, GXTevColorChan a) { if ((u32)tab < 4) { s.swapTab[tab][0] = (u32)r; s.swapTab[tab][1] = (u32)g; s.swapTab[tab][2] = (u32)b; s.swapTab[tab][3] = (u32)a; } }
void GXSetTevDirect(GXTevStageID) {}
void GXSetTevIndirect(GXTevStageID, GXIndTexStageID, GXIndTexFormat, GXIndTexBiasSel, GXIndTexMtxID, GXIndTexWrap, GXIndTexWrap, GXBool, GXBool, GXIndTexAlphaSel) {}
void GXSetTevIndWarp(GXTevStageID, GXIndTexStageID, GXBool, GXBool, GXIndTexMtxID) {}
void GXSetNumIndStages(u8) {}
void GXSetIndTexOrder(GXIndTexStageID, GXTexCoordID, GXTexMapID) {}
void GXSetIndTexCoordScale(GXIndTexStageID, GXIndTexScale, GXIndTexScale) {}
void GXSetIndTexMtx(GXIndTexMtxID, const void*, s8) {}

void GXSetNumTexGens(u8) {}
void Q_GXSetTexCoordGen2(GXTexCoordID dst, GXTexGenType func, GXTexGenSrc src, u32 mtx, GXBool normalize, u32 post) {
    if (dst >= GX_MAX_TEXCOORD) return;
    // GXTexGenSrc to XF's source row: position 0, normal 1, TEX0-TEX7 5-12; others read TEX0.
    const u32 row = src == GX_TG_POS ? 0u : src == GX_TG_NRM ? 1u
                  : src >= GX_TG_TEX0 && src <= GX_TG_TEX7 ? 5u + (src - GX_TG_TEX0) : 5u;
    s.texGen[dst] = TexGen{func == GX_TG_MTX2x4 || func == GX_TG_MTX3x4 ? row : 5u, mtx, func == GX_TG_MTX3x4, post,
                           (bool)normalize};
}
void GXSetTexCoordScaleManually(GXTexCoordID, GXBool, u16, u16) {}
void GXSetTexCoordBias(GXTexCoordID, GXBool, GXBool) {}
void GXEnableTexOffsets(GXTexCoordID, GXBool, GXBool) {}
void Q_GXSetNumChans(u8 n) { s.numChans = n; }
void Q_GXSetChanCtrl(GXChannelID chan, GXBool en, GXColorSrc, GXColorSrc mat, u32, GXDiffuseFn, GXAttnFn) {
    if (en) ++g_litStats[2];
    if (chan == GX_COLOR0 || chan == GX_COLOR0A0) s.matSrc[0] = mat;
    if (chan == GX_ALPHA0 || chan == GX_COLOR0A0) s.matSrcA = mat;
    if (chan == GX_COLOR1 || chan == GX_COLOR1A1 || chan == GX_ALPHA1) s.matSrc[1] = mat;
}
void Q_GXSetChanMatColor(GXChannelID chan, GXColor c) {
    if (chan == GX_COLOR0 || chan == GX_COLOR0A0) s.matColor[0] = c;
    else if (chan == GX_ALPHA0) s.matColor[0].a = c.a;
}
void GXSetChanAmbColor(GXChannelID, GXColor) {}
void GXInitLightAttn(GXLightObj*, f32, f32, f32, f32, f32, f32) {}
void GXInitLightColor(GXLightObj*, GXColor) {}
void GXInitLightDir(GXLightObj*, f32, f32, f32) {}
void GXInitLightPos(GXLightObj*, f32, f32, f32) { ++g_litStats[4]; }
void GXLoadLightObjImm(GXLightObj*, GXLightID) { ++g_litStats[3]; }

void Q_GXSetBlendMode(GXBlendMode type, GXBlendFactor src, GXBlendFactor dst, GXLogicOp) { s.blendType = type; s.blendSrc = src; s.blendDst = dst; SyncPeBp(); }
void Q_GXSetAlphaCompare(GXCompare c0, u8 r0, GXAlphaOp op, GXCompare c1, u8 r1) { s.alphaComp = c0; s.alphaRef = r0; s.alphaOp = op; s.alphaComp1 = c1; s.alphaRef1 = r1; }
void Q_GXSetZMode(GXBool test, GXCompare func, GXBool update) { s.zTest = test; s.zFunc = func; s.zWrite = update; SyncPeBp(); }
void Q_GXSetColorUpdate(GXBool on) { s.colorUpdate = on; SyncPeBp(); }
void Q_GXSetAlphaUpdate(GXBool on) { s.alphaUpdate = on; SyncPeBp(); }
void Q_GXSetCullMode(GXCullMode m) { s.cull = (u32)m; }
void GXSetCoPlanar(GXBool) {}
void GXSetDither(GXBool) {}
void GXSetDstAlpha(GXBool, u8) {}
void GXSetFog(GXFogType, f32, f32, f32, f32, GXColor) {}
void GXSetZCompLoc(GXBool) {}
void GXSetZTexture(GXZTexOp, GXTexFmt, u32) {}
void GXSetPixelFmt(GXPixelFmt pf, GXZFmt16) { const u32 v = (u32)pf & 7; GXQ(s.bp[0x43] = (s.bp[0x43] & ~7u) | v); }
void GXSetLineWidth(u8, GXTexOffset) {}
void GXSetPointSize(u8, GXTexOffset) {}
void GXSetZScaleOffset(f32, f32) {}
void GXSetClipModeNone() {}

void Q_GXSetDispCopySrc(u16, u16, u16, u16 ht) { if (ht >= 200 && ht <= 600) s.efbH = ht; }
void GXSetDispCopyDst(u16, u16) {}
void GXSetDispCopyFrame2Field(u32) {}
void GXSetDispCopyGamma(GXGamma) {}
void GXSetCopyClamp(GXFBClamp) {}
void GXSetCopyFilter(GXBool, u8[12][2], GXBool, u8[7]) {}
void Q_GXCopyDisp(void*, GXBool clear) { FlushAll(); EndFrame(clear); }
void Q_GXSetTexCopySrc(u16 left, u16 top, u16 wd, u16 ht) { g_copy.left = left; g_copy.top = top; g_copy.w = wd; g_copy.h = ht; }
void Q_GXSetTexCopyDst(u16 wd, u16 ht, GXTexFmt fmt, GXBool mip) { g_copy.dstW = wd; g_copy.dstH = ht; g_copy.fmt = fmt; g_copy.mip = mip; }
void Q_GXCopyTex(void* dest, GXBool clear) { const u32 t0 = Ticks(); CopyTex(dest, clear); g_perf.copyGx += Ticks() - t0; }
void GXClearBoundingBox() {}
void GXPixModeSync() {}
void Q_GXDrawDone() { FlushAll(); }
void Q_GXFlush() { FlushAll(); }
void Q_GXApplyBPReg(u8 reg, u32 value) { BpWrite(reg, value); }
void GXInsertDebugMarker(const char*) {}
unsigned XenonGxFrame() { return g_frame; }
// The profiler thread, every millisecond: the frames whose end fence has landed since.
void XenonGpuPoll() {
    static u32 lastDone = 0;
    for (;;) {
        const u32 tl = g_gpuTail.load(std::memory_order_relaxed);
        if (tl == g_gpuHead.load(std::memory_order_acquire)) return;
        const GpuFrame f = g_gpuFrames[tl % 64];
        if (!xsdk_gpu_fence_done(f.fence)) return;
        const u32 now = Ticks();
        const u32 from = (s32)(lastDone - f.start) > 0 ? lastDone : f.start;
        g_gpuBusyTicks.fetch_add(now - from, std::memory_order_relaxed);
        g_gpuLagTicks.fetch_add(now - f.submit, std::memory_order_relaxed);
        g_gpuFramesDone.fetch_add(1, std::memory_order_relaxed);
        lastDone = now;
        g_gpuTail.store(tl + 1, std::memory_order_release);
    }
}
unsigned XenonGxDraws() { return g_draws; }
unsigned XenonGxTexMB() { return (unsigned)(g_texBytes >> 20); }
void Q_GXCallDisplayList(const void* list, u32 bytes, const void* src = nullptr) { const u32 t0 = Ticks(); g_dlSrc = static_cast<const u8*>(src); ++g_inDl; RunCommands(static_cast<const u8*>(list), bytes); --g_inDl; g_perf.dl += Ticks() - t0; }
// Queues what changed in the vertex descriptor and formats since the last draw queued (fix_vtxlazy.py).
extern "C" { uint32_t g_gxVtxEpoch = 1; }
static void VtxSync() {
    if (g_descDirty) {
        g_descDirty = false;
        for (u32 a = 0; a < GX_VA_MAX_ATTR; ++a) {
            const GXAttrType type = g_descMirror[a];
            if (type == g_descSent[a]) continue;
            g_descSent[a] = type;
            GxPost([=] { Q_GXSetVtxDesc((GXAttr)a, type); });
        }
    }
    for (u32 f = 0; g_fmtDirty; ++f, g_fmtDirty >>= 1) {
        if (!(g_fmtDirty & 1)) continue;
        for (u32 a = 0; a < GX_VA_MAX_ATTR; ++a) {
            const AttrFmt w = g_fmtWant[f][a];
            AttrFmt& h = g_fmtSent[f][a];
            if (w.cnt == h.cnt && w.type == h.type && w.frac == h.frac) continue;
            h = w;
            GxPost([=] { Q_GXSetVtxAttrFmt((GXVtxFmt)f, (GXAttr)a, (GXCompCnt)w.cnt, (GXCompType)w.type, w.frac); });
        }
    }
}
void GXSetVtxAttrFmt(GXVtxFmt f, GXAttr attr, GXCompCnt cnt, GXCompType type, u8 frac) {
    if (!GxThreaded()) { Q_GXSetVtxAttrFmt(f, attr, cnt, type, frac); return; }
    if (f >= GX_MAX_VTXFMT || attr >= GX_VA_MAX_ATTR) return;
    AttrFmt& w = g_fmtWant[f][attr];
    if (w.cnt == (u8)cnt && w.type == (u8)type && w.frac == frac) return;
    ++g_gxVtxEpoch;
    w = AttrFmt{(u8)cnt, (u8)type, frac};
    g_fmtDirty |= 1u << f;
}
// Game thread: the matrix arrays it last set, and the frame each was copied in.
struct MtxArraySet { const void* data; u8 stride; u32 frame; };
static MtxArraySet g_mtxSet[3];
static u32 g_gameFrameNo = 0;
static void PostMtxArray(u32 k) {
    MtxArraySet& m = g_mtxSet[k];
    m.frame = g_gameFrameNo;
    const void* const data = m.data;
    const u8 stride = m.stride;
    const MtxUse& use = MtxUseOf(data);
    const u32 n = use.data.load(std::memory_order_relaxed) == data ? use.count.load(std::memory_order_relaxed) : kMtxFirst;
    GxPostData(data, n * stride, [=](const u8* d, u32 bytes) {
        s.arrays[GX_POS_MTX_ARRAY + k] = Array{static_cast<const u8*>(data), stride};
        MtxSnap& sn = g_mtxSnap[k];
        if (sn.copy.size() < bytes) sn.copy.resize(bytes);
        std::memcpy(sn.copy.data(), d, bytes);
        sn.bytes = bytes;
    });
}
static void RefreshMtxArrays() {   // before a display list: an array set in an earlier frame may hold new matrices
    for (u32 k = 0; k < 3; ++k) if (g_mtxSet[k].data && g_mtxSet[k].frame != g_gameFrameNo) PostMtxArray(k);
}
void GXSetArray(GXAttr attr, const void* data, u32 a2, u8 stride, bool a4) {
    if (attr >= GX_POS_MTX_ARRAY && attr < GX_POS_MTX_ARRAY + 3) {
        static const bool off = [] { FILE* f = std::fopen("game:/zmtxsnap0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        const u32 k = attr - GX_POS_MTX_ARRAY;
        if (GxThreaded() && !off && data && stride && stride <= 64) { g_mtxSet[k] = MtxArraySet{data, stride, 0}; PostMtxArray(k); return; }
        g_mtxSet[k].data = nullptr;
    }
    GXQ(Q_GXSetArray(attr, data, a2, stride, a4));
}
void GXBegin(GXPrimitive type, GXVtxFmt fmt, u16 a2) { VtxSync(); GXQ(Q_GXBegin(type, fmt, a2)); }
void GXEnd() { GXQ(Q_GXEnd()); }
void GXPosition3f32(f32 x, f32 y, f32 z) { GXQ(Q_GXPosition3f32(x, y, z)); }
void GXPosition2f32(f32 x, f32 y) { GXQ(Q_GXPosition2f32(x, y)); }
void GXNormal3f32(f32 x, f32 y, f32 z) { GXQ(Q_GXNormal3f32(x, y, z)); }
void GXNormal3s16(s16 x, s16 y, s16 z) { GXQ(Q_GXNormal3s16(x, y, z)); }
void GXNormal3u16(u16 x, u16 y, u16 z) { GXQ(Q_GXNormal3u16(x, y, z)); }
void GXNormal3s8(s8 x, s8 y, s8 z) { GXQ(Q_GXNormal3s8(x, y, z)); }
void GXNormal3u8(u8 x, u8 y, u8 z) { GXQ(Q_GXNormal3u8(x, y, z)); }
void GXColor4u8(u8 r, u8 g, u8 b, u8 a) { GXQ(Q_GXColor4u8(r, g, b, a)); }
void GXColor3u8(u8 r, u8 g, u8 b) { GXQ(Q_GXColor3u8(r, g, b)); }
void GXTexCoord2f32(f32 u, f32 v) { GXQ(Q_GXTexCoord2f32(u, v)); }
void GXTexCoord1f32(f32 u) { GXQ(Q_GXTexCoord1f32(u)); }
void GXMatrixIndex1u8(GXAttr a0, u8 index) { GXQ(Q_GXMatrixIndex1u8(a0, index)); }
void GXSetCurrentMtx(u32 id) { GXQ(Q_GXSetCurrentMtx(id)); }
void GXSetViewport(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) { GXQ(Q_GXSetViewport(left, top, wd, ht, nearz, farz)); }
void GXSetViewportJitter(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz, u32 a6) { GXQ(Q_GXSetViewportJitter(left, top, wd, ht, nearz, farz, a6)); }
void GXSetScissor(u32 l, u32 t, u32 w, u32 h) { GXQ(Q_GXSetScissor(l, t, w, h)); }
void GXSetNumTevStages(u8 n) { GXQ(Q_GXSetNumTevStages(n)); }
void GXSetTevOrder(GXTevStageID st, GXTexCoordID coord, GXTexMapID map, GXChannelID chan) { GXQ(Q_GXSetTevOrder(st, coord, map, chan)); }
void GXSetTevColorIn(GXTevStageID st, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d) { GXQ(Q_GXSetTevColorIn(st, a, b, c, d)); }
void GXSetTevAlphaIn(GXTevStageID st, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d) { GXQ(Q_GXSetTevAlphaIn(st, a, b, c, d)); }
void GXSetTevColorOp(GXTevStageID st, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool a4, GXTevRegID a5) { GXQ(Q_GXSetTevColorOp(st, op, bias, scale, a4, a5)); }
void GXSetTevAlphaOp(GXTevStageID st, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool a4, GXTevRegID a5) { GXQ(Q_GXSetTevAlphaOp(st, op, bias, scale, a4, a5)); }
void GXSetTevOp(GXTevStageID st, GXTevMode mode) { GXQ(Q_GXSetTevOp(st, mode)); }
void GXSetTevColor(GXTevRegID id, GXColor c) { PTSEE(PtCol(0xE0 + 2 * (id & 3), 0, c.r, c.g, c.b, c.a);) GXQ(Q_GXSetTevColor(id, c)); }
void GXSetTevColorS10(GXTevRegID id, GXColorS10 c) { GXQ(Q_GXSetTevColorS10(id, c)); }
void GXSetTevKColor(GXTevKColorID id, GXColor c) { PTSEE(PtCol(0xE0 + 2 * (id & 3), 0x800000, c.r, c.g, c.b, c.a);) GXQ(Q_GXSetTevKColor(id, c)); }
void GXSetTevKColorSel(GXTevStageID st, GXTevKColorSel sel) { GXQ(Q_GXSetTevKColorSel(st, sel)); }
void GXSetTevKAlphaSel(GXTevStageID st, GXTevKAlphaSel sel) { GXQ(Q_GXSetTevKAlphaSel(st, sel)); }
void GXSetTevSwapMode(GXTevStageID st, GXTevSwapSel ras, GXTevSwapSel tex) { GXQ(Q_GXSetTevSwapMode(st, ras, tex)); }
void GXSetTevSwapModeTable(GXTevSwapSel tab, GXTevColorChan r, GXTevColorChan g, GXTevColorChan b, GXTevColorChan a) { GXQ(Q_GXSetTevSwapModeTable(tab, r, g, b, a)); }
void GXSetTexCoordGen2(GXTexCoordID dst, GXTexGenType func, GXTexGenSrc src, u32 mtx, GXBool normalize, u32 post) { GXQ(Q_GXSetTexCoordGen2(dst, func, src, mtx, normalize, post)); }
void GXSetNumChans(u8 n) { GXQ(Q_GXSetNumChans(n)); }
void GXSetChanCtrl(GXChannelID chan, GXBool a1, GXColorSrc a2, GXColorSrc mat, u32 a4, GXDiffuseFn a5, GXAttnFn a6) { GXQ(Q_GXSetChanCtrl(chan, a1, a2, mat, a4, a5, a6)); }
void GXSetChanMatColor(GXChannelID chan, GXColor c) { GXQ(Q_GXSetChanMatColor(chan, c)); }
void GXSetBlendMode(GXBlendMode type, GXBlendFactor src, GXBlendFactor dst, GXLogicOp a3) { GXQ(Q_GXSetBlendMode(type, src, dst, a3)); }
void GXSetAlphaCompare(GXCompare c0, u8 r0, GXAlphaOp a2, GXCompare a3, u8 a4) { PTSEE(g_ptBp[0xF3] = (u32)r0 | (u32)a4 << 8 | (u32)c0 << 16 | (u32)a3 << 19 | (u32)a2 << 22;) GXQ(Q_GXSetAlphaCompare(c0, r0, a2, a3, a4)); }
void GXSetZMode(GXBool test, GXCompare func, GXBool update) { GXQ(Q_GXSetZMode(test, func, update)); }
void GXSetColorUpdate(GXBool on) { GXQ(Q_GXSetColorUpdate(on)); }
void GXSetAlphaUpdate(GXBool on) { GXQ(Q_GXSetAlphaUpdate(on)); }
void GXSetCullMode(GXCullMode m) { GXQ(Q_GXSetCullMode(m)); }
void GXSetDispCopySrc(u16 a0, u16 a1, u16 a2, u16 ht) { GXQ(Q_GXSetDispCopySrc(a0, a1, a2, ht)); }
void GXSetTexCopySrc(u16 left, u16 top, u16 wd, u16 ht) { GXQ(Q_GXSetTexCopySrc(left, top, wd, ht)); }
void GXSetTexCopyDst(u16 wd, u16 ht, GXTexFmt fmt, GXBool mip) { GXQ(Q_GXSetTexCopyDst(wd, ht, fmt, mip)); }
extern "C" { extern uint32_t g_ltRecord, g_ltCount; extern const void* g_ltDest[64]; }   // xenon_lt.cpp
void GXCopyTex(void* dest, GXBool clear) {
    if (g_ltRecord == 2) return;
    if (g_ltRecord) { if (g_ltCount < 64u) g_ltDest[g_ltCount] = dest; ++g_ltCount; }
    GXQ(Q_GXCopyTex(dest, clear));
}
// Last frame's copies into these, not made again this frame: as good as if they were.
static void KeepCopy(const void* dest) {
    static u32 lost = 0;
    bool found = false;
    for (GpuCopy& c : g_gpuCopies) if (c.dest == dest && !c.keep && c.frame + 1 >= g_frame) { c.frame = g_frame; found = true; }
    for (PoolRect& r : g_poolRects) if (r.dest == dest) r.frame = g_frame;
#ifdef XN_LTDIAG
    static const void* d3[6]; static u32 nd, n3[6], tot = 0;
    u32 k = 0; while (k < nd && d3[k] != dest) ++k;
    if (k == nd && nd < 6) d3[nd++] = dest;
    if (k < 6 && k < nd) {
        ++n3[k];
        if (tot < 400 && (n3[k] <= 4 || n3[k] % 100 == 0)) for (PoolRect& r : g_poolRects) if (r.dest == dest) {
            ++tot;
            const XsdkTexture& p = g_copyPool[r.pool];
            auto px = [&](u32 x, u32 y) { return (unsigned)p.texels[xsdk_tiled_2d(x, y, p.pitch, 2) / 4]; };
            const u32 cx = (r.x0 + r.x1) / 2, cy = (r.y0 + r.y1) / 2;
            xsdk_log_write("nsmbw360: lt: %p kept %u frame %u pool %u rect %u %u %u %u: %08X %08X %08X", dest, n3[k], g_frame, r.pool, r.x0, r.y0, r.x1, r.y1, px(r.x0 + 1, r.y0 + 1), px(cx, cy), px(r.x1 - 2, cy));
        }
    }
#endif
    if (!found && lost++ < 8) xsdk_log_write("nsmbw360: gx: a kept copy was not there: %p, frame %u", dest, g_frame);
}
static void QKeepCopy(const void* d) { GXQ(KeepCopy(d)); }   // GXQ returns
extern "C" void XnKeepCopies(const void* const* dest, uint32_t n) { for (uint32_t i = 0; i < n; ++i) QKeepCopy(dest[i]); }
void GXFlush() { GXQ(Q_GXFlush()); }
void GXApplyBPReg(u8 reg, u32 value) {
    static const bool off = [] { FILE* f = std::fopen("game:/zbprun0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (off || !GxThreaded()) { GXQ(Q_GXApplyBPReg(reg, value)); return; }
    GxPostBp((u32)reg << 24 | (value & 0xFFFFFF));
}
void GXPosition3s16(s16 x, s16 y, s16 z) { GXQ(Q_GXPosition3s16(x, y, z)); }
void GXPosition3u16(u16 x, u16 y, u16 z) { GXQ(Q_GXPosition3u16(x, y, z)); }
void GXPosition3s8(s8 x, s8 y, s8 z) { GXQ(Q_GXPosition3s8(x, y, z)); }
void GXPosition3u8(u8 x, u8 y, u8 z) { GXQ(Q_GXPosition3u8(x, y, z)); }
void GXPosition2s16(s16 x, s16 y) { GXQ(Q_GXPosition2s16(x, y)); }
void GXPosition2u16(u16 x, u16 y) { GXQ(Q_GXPosition2u16(x, y)); }
void GXPosition2s8(s8 x, s8 y) { GXQ(Q_GXPosition2s8(x, y)); }
void GXPosition2u8(u8 x, u8 y) { GXQ(Q_GXPosition2u8(x, y)); }
void GXTexCoord2s16(s16 u, s16 v) { GXQ(Q_GXTexCoord2s16(u, v)); }
void GXTexCoord2u16(u16 u, u16 v) { GXQ(Q_GXTexCoord2u16(u, v)); }
void GXTexCoord2s8(s8 u, s8 v) { GXQ(Q_GXTexCoord2s8(u, v)); }
void GXTexCoord2u8(u8 u, u8 v) { GXQ(Q_GXTexCoord2u8(u, v)); }
void GXTexCoord1s16(s16 u) { GXQ(Q_GXTexCoord1s16(u)); }
void GXTexCoord1u16(u16 u) { GXQ(Q_GXTexCoord1u16(u)); }
void GXTexCoord1s8(s8 u) { GXQ(Q_GXTexCoord1s8(u)); }
void GXTexCoord1u8(u8 u) { GXQ(Q_GXTexCoord1u8(u)); }

// ---- the GX worker's side of the game's calls (fix_gxthread.py) ---------------------------------------------------
GXFifoObj* GXInit(void* a0, u32 a1) { if (!GxThreaded()) return Q_GXInit(a0, a1); GxPost([=] { Q_GXInit(a0, a1); }); return nullptr; }
void GXGetVtxDesc(GXAttr attr, GXAttrType* type) { *type = attr < GX_VA_MAX_ATTR ? g_descMirror[attr] : GX_NONE; }
void GXSetVtxDesc(GXAttr attr, GXAttrType type) {
    if (attr >= GX_VA_MAX_ATTR) return;
    if (!GxThreaded()) { g_descMirror[attr] = type; Q_GXSetVtxDesc(attr, type); ++g_gxVtxEpoch; return; }
    if (g_descMirror[attr] == type) return;
    g_descMirror[attr] = type;
    ++g_gxVtxEpoch;
    g_descDirty = true;
}
void GXClearVtxDesc() { ++g_gxVtxEpoch; std::fill(std::begin(g_descMirror), std::end(g_descMirror), GX_NONE); g_descMirror[GX_VA_POS] = GX_DIRECT;
    if (!GxThreaded()) { Q_GXClearVtxDesc(); return; }
    g_descDirty = true;
}
void GXLoadPosMtxImm(const void* mtx, u32 id) {
    if (!GxThreaded()) { Q_GXLoadPosMtxImm(mtx, id); return; }
    GxPostData(mtx, 12 * sizeof(float), [id](const u8* d, u32) { Q_GXLoadPosMtxImm(d, id); });
}
void GXLoadTexMtxImm(const void* mtx, u32 id, GXTexMtxType type) {
    if (!GxThreaded()) { Q_GXLoadTexMtxImm(mtx, id, type); return; }
    GxPostData(mtx, (type == GX_MTX2x4 ? 8 : 12) * sizeof(float), [id, type](const u8* d, u32) { Q_GXLoadTexMtxImm(d, id, type); });
}
void GXSetProjection(const void* mtx, GXProjectionType type) {
    if (!GxThreaded()) { Q_GXSetProjection(mtx, type); return; }
    GxPostData(mtx, 16 * sizeof(float), [type](const u8* d, u32) { Q_GXSetProjection(d, type); });
}
void GXLoadTexObj(GXTexObj* obj, GXTexMapID id) {
    PTSEE({ TexObj t; std::memcpy(&t, obj, sizeof t); XnPtSeeTex(id, t.data, t.w, t.h, t.fmt, t.wrapS, t.wrapT, t.nearest); })
    {   // zlogtex.txt "<from> <to>" (diagnosis): each distinct texture bound in those game frames, once a frame
        static int from = -2, to = 0;
        if (from == -2) { from = -1; if (FILE* f = std::fopen("game:/zlogtex.txt", "rb")) { if (std::fscanf(f, "%d %d", &from, &to) != 2) from = -1; std::fclose(f); } }
        if (from >= 0 && (int)g_gameFrameNo >= from && (int)g_gameFrameNo <= to) {
            static const void* seen[512]; static u32 n, frame;
            if (frame != g_gameFrameNo) { frame = g_gameFrameNo; n = 0; }
            TexObj t; std::memcpy(&t, obj, sizeof t);
            bool dup = false;
            for (u32 i = 0; i < n; ++i) if (seen[i] == t.data) dup = true;
            if (!dup && n < 512) { seen[n++] = t.data; xsdk_log_write("nsmbw360: tex frame %u map %u data %p %ux%u fmt %u", g_gameFrameNo, (u32)id, t.data, t.w, t.h, t.fmt); }
        }
    }
    if (!GxThreaded()) { Q_GXLoadTexObj(obj, id); return; }
    GxPostData(obj, sizeof(TexObj), [id](const u8* d, u32) { Q_GXLoadTexObj(reinterpret_cast<GXTexObj*>(const_cast<u8*>(d)), id); });
}
extern "C" void XenonGXLoadTlutRegion(const void* obj, u32 name, u32 bp) {
    if (!GxThreaded()) { Q_GXLoadTlutRegion(static_cast<const GXTlutObj*>(obj), name, bp); return; }
    GxPostData(obj, sizeof(TlutObj), [name, bp](const u8* d, u32) { Q_GXLoadTlutRegion(reinterpret_cast<const GXTlutObj*>(d), name, bp); });
}
void GXLoadTlut(const GXTlutObj* obj, u32 name) {
    if (!GxThreaded()) { Q_GXLoadTlut(obj, name); return; }
    GxPostData(obj, sizeof(TlutObj), [name](const u8* d, u32) { Q_GXLoadTlut(reinterpret_cast<const GXTlutObj*>(d), name); });
}
extern "C" void XenonActorCensus(unsigned frame);
extern "C" void XnProfFrame();
extern "C" void XenonHideBushes(unsigned frame);
extern "C" void XnLogTimes(unsigned frames);
static bool Census() {
    static const bool on = [] { FILE* f = std::fopen("game:/zcensus.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    return on;
}
struct DlStat { const void* list; u32 bytes, calls, verts; };
static std::vector<DlStat> g_dlStats;
static void CensusList(const void* list, u32 n, u32 verts) {
    for (DlStat& d : g_dlStats) if (d.list == list) { ++d.calls; d.verts += verts; return; }
    g_dlStats.push_back(DlStat{list, n, 1, verts});
}
static void CensusLists() {   // on the worker, at each frame's end
    if (g_frame % 100 == 0) {
        std::sort(g_dlStats.begin(), g_dlStats.end(), [](const DlStat& a, const DlStat& b) { return a.verts > b.verts; });
        u32 all = 0;
        for (const DlStat& d : g_dlStats) all += d.verts;
        xsdk_log_write("nsmbw360: census frame %u lists %u, verts in lists %u", (unsigned)g_frame, (unsigned)g_dlStats.size(), (unsigned)all);
        for (size_t i = 0; i < g_dlStats.size() && i < 14; ++i)
            xsdk_log_write("nsmbw360: census   list %p %u bytes: %u calls, %u verts", g_dlStats[i].list,
                           (unsigned)g_dlStats[i].bytes, (unsigned)g_dlStats[i].calls, (unsigned)g_dlStats[i].verts);
    }
    g_dlStats.clear();
}
}  // extern "C"
void Audio_HLE_PollDeferred();   // C++ (audio.cpp)
extern uint32_t g_audioPollGap;
void Audio_HLE_PollMid();
extern "C" {
// The audio between the frame's GX calls (fix_usb40.py), at most every 2 ms.
void XnAudioMid() {
    static const bool off = [] { FILE* f = std::fopen("game:/zaudiomid0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    static const bool old = [] { FILE* f = std::fopen("game:/zpollold.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    static u32 last = 0;
    const u32 now = Ticks();
    if (off || now - last < g_audioPollGap) return;
    last = now;
    if (old) Audio_HLE_PollDeferred(); else Audio_HLE_PollMid();
}
void GXCallDisplayList(const void* list, u32 bytes) {
    XnAudioMid();
    if (!GxThreaded()) { Q_GXCallDisplayList(list, bytes, list); return; }
    RefreshMtxArrays();
    VtxSync();
    if (Census()) {
        GxPostData(list, bytes, [list](const u8* d, u32 n) {
            const auto v = g_perf.verts;
            Q_GXCallDisplayList(d, n, list);
            CensusList(list, n, (u32)(g_perf.verts - v));
        });
        GxFlushHead();
        return;
    }
    GxPostData(list, bytes, [list](const u8* d, u32 n) { Q_GXCallDisplayList(d, n, list); });
    GxFlushHeadDl();
}
// One that only sets registers (gx_dl.cpp): no vertex state to send first.
extern "C" void XnCallRegList(const void* list, uint32_t bytes) {
    if (!GxThreaded() || Census()) { GXCallDisplayList(list, bytes); return; }
    RefreshMtxArrays();
    GxPostData(list, bytes, [list](const u8* d, u32 n) { Q_GXCallDisplayList(d, n, list); });
}
// An immediate XF load from the FIFO decoder (GXLoadTexMtxImm, GXLoadPosMtxImm, __GXSetDirtyState's matrices):
// [0x10][count-1:16 addr:16][words], queued as data for the worker's XfWrite. Before an earlier build each went through
// GXCallDisplayList (matrix arrays, vertex state, the audio poll and a flush, ~4 us). zxfold.txt: that way again.
void XnXfLoad(const unsigned char* pkt, uint32_t bytes) {
    static const bool old = [] { FILE* f = std::fopen("game:/zxfold.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (old || !GxThreaded() || bytes < 9) { GXCallDisplayList(pkt, bytes); return; }
    const u32 head = Be32(pkt + 1), count = (head >> 16) + 1;
    if (bytes < 5 + count * 4) { GXCallDisplayList(pkt, bytes); return; }
#ifdef XN_PTCHECK
    for (u32 i = 0; i < count && (head & 0xFFFF) + i < 0x600; ++i) g_ptXf[(head & 0xFFFF) + i] = Be32(pkt + 5 + i * 4);
#endif
    GxPostData(pkt + 5, count * 4, [head, count](const u8* d, u32) {
        if (g_usePend) Flush();
        XfWrite(head & 0xFFFF, d, count);
    });
}
// The same from where the words are.
extern "C" void XnXfWords(uint32_t head, const void* words, uint32_t count) {
    if (!GxThreaded()) {
        unsigned char b[5 + 64]; b[0] = 0x10; std::memcpy(b + 1, &head, 4); std::memcpy(b + 5, words, count * 4);
        GXCallDisplayList(b, 5 + count * 4);
        return;
    }
#ifdef XN_PTCHECK
    for (u32 i = 0; i < count && (head & 0xFFFF) + i < 0x600; ++i) g_ptXf[(head & 0xFFFF) + i] = static_cast<const u32*>(words)[i];
#endif
    GxPostData(words, count * 4, [head, count](const u8* d, u32) {
        if (g_usePend) Flush();
        XfWrite(head & 0xFFFF, d, count);
    });
}
// A big list that has stayed the same (gx_dl.cpp): the worker reads it where it is, if it is still the same.
extern "C" bool XnDlUnchanged(const void* list, uint32_t nbytes, uint64_t digest);
void XnCallStableDisplayList(const void* list, uint32_t bytes, uint64_t digest) {
    if (!GxThreaded() || Census()) { GXCallDisplayList(list, bytes); return; }
    RefreshMtxArrays();
    VtxSync();
    GxPost([=] {
        if (XnDlUnchanged(list, bytes, digest)) Q_GXCallDisplayList(list, bytes, list);
        else { static u32 said; if (said++ < 8) xsdk_log_write("nsmbw360: gx: list %p changed before it was drawn", list); }
    });
    GxFlushHeadDl();
}
// The frame's end: queued, then the game waits only if the worker is more than a frame behind.
#ifdef XN_WORDSRC
void XnWordSrcLog(unsigned);
#endif
void GXCopyDisp(void* a0, GXBool clear) {
    if (!GxThreaded()) { Q_GXCopyDisp(a0, clear); return; }
    if (Census()) {
        static u32 n;
        if (++n % 100 == 0) XenonActorCensus(n);
        GxPost([] { CensusLists(); });
    }
    GxPost([=] { Q_GXCopyDisp(a0, clear); g_gxDone.fetch_add(1, std::memory_order_release); GxWakeGame(); });
    {
        static bool was = false;
        const bool skip = SkipLate();
        if (skip != was) GxPost([skip] { g_skipReq = skip; });
        was = skip;
        XnPainter(skip);
    }
    GxFlushHead();
    XnPtFrame();
    GxPace(g_gxPosted.fetch_add(1, std::memory_order_relaxed) + 1);
#if defined(XN_FNPROF)
    XnProfFrame();
#endif
    static u32 gameFrame = 0;
    ++g_gameFrameNo;
    if (g_gameFrameNo == 2) xsdk_log_write("nsmbw360: gx: the game's own thread is on hardware thread %u", xsdk_thread_hardware_thread());
    if (g_gameFrameNo % 15 == 1) {   // what each Wii button is on the pad, where the player is (course, map, menu)
        static const bool off = [] { FILE* f = std::fopen("game:/zwiiicons.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        static const u32 kWpad[7] = {1u << 1, 1u << 11, 1u << 10, 1u << 4, 1u << 12, 1u << 9, 1u << 8};
        u32 sig = 0;
        for (u32 k = 0; k < 7 && !off; ++k) {
            const std::string name = nsmbw_controls::GamepadGlyphFor(kWpad[k]);
            u32 g = 0;
            while (g < kGlyphCount && name != kGlyphNames[g]) ++g;
            sig |= (g < kGlyphCount ? g : 15u) << (4 * k);
        }
        g_iconSig.store(off ? 0 : sig | 0x80000000u, std::memory_order_relaxed);
    }
    XenonHideBushes(++gameFrame);
    if (gameFrame % 300 == 0) XnLogTimes(300);
    if (gameFrame % 300 == 150) { std::fflush(stdout); std::fflush(stderr); }
#ifdef XN_WORDSRC
    if (gameFrame % 300 == 0) XnWordSrcLog(0);
#endif
    static u32 last = 0;
    const u32 now = Ticks();
    if (last) { g_gameFrameTicks.fetch_add(now - last, std::memory_order_relaxed); g_gameFrames.fetch_add(1, std::memory_order_relaxed); }
    {   // Hitches: every game frame of 25 ms or more, with what grew in it (zhitch0.txt: off). The stutters the averages hide.
        static const bool on = [] { FILE* f = std::fopen("game:/zhitch0.txt", "rb"); if (f) std::fclose(f); return f == nullptr; }();
        static u64 io0 = 0; const u64 io = XenonIoUsAll();
        static u64 w0 = 0, a0 = 0; static u32 u0 = 0, m0 = 0, e0 = 0, logged = 0, count = 0;
        const u64 w = g_gameWaitAll.load(std::memory_order_relaxed), a = g_pollNanosAll.load(std::memory_order_relaxed);
        const u32 u = g_uploadsAll.load(std::memory_order_relaxed), m = g_texMadeAll.load(std::memory_order_relaxed), e = g_texEvicted;
        static const double msPerTick = 1000.0 / (double)KeQueryPerformanceFrequency();
        const double frameMs = last ? (now - last) * msPerTick : 0.0;
        if (on && last && frameMs >= 25.0 && gameFrame > 120) {
            ++count;
            if (logged < 400) {
                ++logged;
                xsdk_log_write("nsmbw360: hitch: game frame %u %.1f ms: waiting for the worker %.1f, audio poll %.1f, textures uploaded %u (new %u, evicted %u), tex %u MB, the rest %.1f",
                               gameFrame, frameMs, (w - w0) * msPerTick, (a - a0) / 1e6, u - u0, m - m0, e - e0, (unsigned)(g_texBytes >> 20),
                               frameMs - (w - w0) * msPerTick - (a - a0) / 1e6);
            }
            if (logged <= 400) xsdk_log_write("nsmbw360: hitch: frame %u disc reads %.1f ms", gameFrame, (io - io0) / 1000.0);
        }
        if (gameFrame % 3000 == 0 && on) { xsdk_log_write("nsmbw360: hitch: %u game frames of 25 ms or more so far", count); }
        io0 = io; w0 = w; a0 = a; u0 = u; m0 = m; e0 = e;
    }
    last = now;
    g_gameFrameStartTb = now;
}
void GXDrawDone() {
    if (!GxThreaded()) { Q_GXDrawDone(); return; }
    GxPost([] { Q_GXDrawDone(); });
    GxFlushHead();
    static const bool wait = [] { FILE* f = std::fopen("game:\\zgxdrawdone.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (wait) GxDrain();
}
void GXInitFifoBase(GXFifoObj*, void*, u32) {}
void GXSetCPUFifo(GXFifoObj*) {}
void GXSetGPFifo(GXFifoObj*) {}
GXFifoObj* GXGetCPUFifo() { static GXFifoObj fifo; return &fifo; }
void GXSaveCPUFifo(GXFifoObj*) {}

void VIConfigure(const GXRenderModeObj*) {}
void VISetFrameBufferScale(float) {}
void VILockAspectRatio(int, int) {}
void VIUnlockAspectRatio() {}

} // extern "C"

// The runtime's raw draws: vertices as the FIFO had them, direct attributes in GX's order.
namespace aurora::gx::fifo {
bool Q_submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t count, uint32_t bytes);
bool submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t count, uint32_t bytes) {
    if (!GxThreaded()) return Q_submit_raw_draw(prim, fmt, vertices, count, bytes);
    VtxSync();
    if (count == 4 && bytes <= 160) {   // the last quad, for xenon_pt.cpp: its layout
        alignas(16) static uint8_t last[160];
        std::memcpy(last, vertices, bytes); g_ptRawAt = last; ++g_ptRawSeq; g_ptRawCount = 4; g_ptRawBytes = bytes; g_ptRawPrim = prim; g_ptRawFmt = fmt;
    }
    GxPostData(vertices, bytes, [prim, fmt, count](const u8* d, u32 n) { Q_submit_raw_draw(prim, fmt, d, count, n); });
    return true;
}
bool Q_submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t count, uint32_t bytes) {
    const u8* p = vertices;
    const u8* end = vertices + bytes;
    static const bool noJoin = [] { FILE* f = std::fopen("game:/znorawjoin.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (GxThreaded() && !noJoin && !g_recOn && count < 1000) {
        // On the worker: left open for the next record, which either joins or flushes it (GxWorkerMain).
        PalRoom();
        g_rawRun = g_curRun;
        if (!(g_rawOpen && g_usePend && fmt == g_vfmt && g_rawN < 4096 && g_verts.empty())) Flush();
        else ++g_rawJoined;
        g_prim = prim;
        g_vfmt = fmt;
        const u32 base = g_rawN;
        DecodeVerts(p, end, count, fmt);
        g_perf.verts += count;
        if (!g_verts.empty() || g_rawN < base) { g_rawOpen = false; Flush(); return true; }   // decoded as floats
        AppendPrimIdx(g_pendIdx, prim, base, g_rawN - base);
        g_usePend = true;
        g_rawOpen = true;
        return true;
    }
    Flush();
    PalRoom();
    g_prim = prim;
    g_vfmt = fmt;
    // The same layout as a display list's vertices: the raw path to the GPU (DecodeVerts), not floats one by one.
    const u32 td = Ticks();
    DecodeVerts(p, end, count, fmt);
    g_perf.dec += Ticks() - td; g_perf.verts += count;
    Flush();
    return true;
}
} // namespace aurora::gx::fifo
// an earlier build, xenon_pt.cpp: an emitter's particles, worked out on another core while the ones before were being drawn.
struct XnPtOut { std::atomic<uint32_t> done; const uint32_t* at; uint32_t count, prim, fmt, vtxBytes; };
u32 g_ptWaitTicks = 0;
extern "C" bool GxThreadedC() { return GxThreaded(); }
void XnPtPost(XnPtOut* out) {
    VtxSync();
    GxPost([out] {
        if (out->done.load(std::memory_order_acquire) != 1u) {
            const u32 t0 = Ticks();
            while (out->done.load(std::memory_order_acquire) != 1u) GxPause();
            g_ptWaitTicks += Ticks() - t0;
        }
        const u32* r = out->at;
        for (u32 n = out->count; n; --n) {
            const u32 bp = *r & 255u, mtx = *r >> 8; ++r;
            if (bp | mtx) { if (g_usePend || g_rawOpen) { g_rawOpen = false; Flush(); } }
            for (u32 i = 0; i < bp; ++i, ++r) BpWrite(*r >> 24, *r & 0xFFFFFFu);
            for (u32 i = 0; i < mtx; ++i) { const u32 c = (*r >> 16) + 1; XfWrite(*r & 0xFFFFu, reinterpret_cast<const u8*>(r + 1), c); r += 1 + c; }
            aurora::gx::fifo::Q_submit_raw_draw((GXPrimitive)out->prim, (GXVtxFmt)out->fmt, reinterpret_cast<const u8*>(r), 4, out->vtxBytes);
            r += out->vtxBytes / 4;
        }
        out->done.store(2u, std::memory_order_release);
    });
}

// What Aurora defines on the PC for the runtime's GX HLE: its live-state mirrors (written for diagnostics), the surface
// size, and the frame calls, which here do nothing: GXCopyDisp ends the frame.
extern "C" uint32_t g_nsmbwXfLoadSource = 0;
bool g_nsmbwLiveDepthCompare, g_nsmbwLiveDepthUpdate;
float g_nsmbwLiveChanAmbColorA[4], g_nsmbwLiveChanMatColorA[4], g_nsmbwLiveTevRegAlpha[4], g_nsmbwLiveTevRegColorB[4],
    g_nsmbwLiveTevRegColorG[4], g_nsmbwLiveTevRegColorR[4];
uint32_t g_nsmbwLiveChanMatSrc[4], g_nsmbwLiveDepthFunc, g_nsmbwLiveNumTevStages;
uint32_t g_nsmbwLiveTevAlphaA[16], g_nsmbwLiveTevAlphaB[16], g_nsmbwLiveTevAlphaC[16], g_nsmbwLiveTevAlphaD[16],
    g_nsmbwLiveTevChannelId[16], g_nsmbwLiveTevColorA[16], g_nsmbwLiveTevColorB[16], g_nsmbwLiveTevColorC[16],
    g_nsmbwLiveTevColorD[16], g_nsmbwLiveTevTexMap[16];

extern "C" {
void __GXSetSUTexRegs() {}
void NsmbwInvalidateMergeStateForTextureUpload() {}
void AuroraSetViewportPolicy(AuroraViewportPolicy) {}
void AuroraGetSurfaceSize(u32* width, u32* height) { *width = 960; *height = 720; }
} // extern "C"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <SDL3/SDL.h>

const AuroraEvent* aurora_update() {
    static AuroraEvent none[1] = {};
    none[0].type = AURORA_NONE;
    SDL_PumpEvents();
    XenonOpenGamepads();
    return none;
}

// SDL hands out a gamepad (SDL_GetGamepadFromID, which nsmbw_controls.cpp reads) only once it is opened. On the PC
// Aurora opens each as it connects; here this does, at boot and every 30 frames, so a pad plugged in later works too.
void XenonOpenGamepads() {
    {
        static int lastJoysticks = -1;
        int n = 0;
        SDL_JoystickID* js = SDL_GetJoysticks(&n);
        if (n != lastJoysticks) {
            lastJoysticks = n;
            xsdk_log_write("nsmbw360: %d joystick(s)", n);
            for (int i = 0; i < n; ++i)
                xsdk_log_write("nsmbw360:   joystick %d: %s, gamepad %d", (int)js[i], SDL_GetJoystickNameForID(js[i]),
                               (int)SDL_IsGamepad(js[i]));
        }
        SDL_free(js);
    }
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (!ids) return;
    for (int i = 0; i < count; ++i) {
        if (SDL_GetGamepadFromID(ids[i])) continue;
        SDL_Gamepad* pad = SDL_OpenGamepad(ids[i]);
        if (pad) xsdk_log_write("nsmbw360: controller %d connected: %s", (int)ids[i], SDL_GetGamepadName(pad));
        else xsdk_log_write("nsmbw360: controller %d won't open: %s", (int)ids[i], SDL_GetError());
    }
    SDL_free(ids);
}
bool aurora_begin_frame() { return true; }
void aurora_end_frame() {}
