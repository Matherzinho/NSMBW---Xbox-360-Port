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
void DlReset() {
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
    if (!g_usePend || !g_recEnd || !n || !ni || !g_verts.empty() || g_rawFmt.texMtxIdx || !pl.stride || pl.stride > 255) { r.never = true; return; }
    if (n < 32 || n > 60000) { r.never = true; return; }   // a batch of its own costs more than decoding a few vertices
    for (u32 k = 0; k < pl.steps; ++k) if (pl.step[k].indexed && pl.step[k].attr <= GX_VA_TEX7MTXIDX) { r.never = true; return; }
    const u32 vbytes = n * kVertexFloats * 4, total = (vbytes + ni * 2 + 4 + 127) & ~127u;
    if (total > kDlBytes / 4) { r.never = true; return; }
    if (g_dlPos + total > kDlBytes) { DlReset(); return; }   // r is gone with the rest; everything is met again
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
    volatile u32* const out = g_dlMem + g_dlPos / 4;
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
        for (u32 j = 0; j < kVertexFloats; ++j) o[j] = j == 11 ? kPalBits.v[local] : w[j];
    }
    volatile u32* const di = out + vbytes / 4;
    for (u32 k = 0; k < ni; k += 2) di[k / 2] = g_pendIdx[k] << 16 | (k + 1 < ni ? g_pendIdx[k + 1] : 0u);
    r.vpos = g_dlPos;
    g_dlPos += total;
    xsdk_gpu_invalidate(xsdk_gpu_address(g_dlMem) + r.vpos, total);
    r.hash = DlContent(r, g_recStart);
    r.checked = g_frame;
    r.hits = 0;
    ++g_dlPerf.builds;
}
// Whether AddDraw would transform on the GPU with the state as it is (the rest of its conditions are the run's own),
// and the loads leave the texture coordinates' matrices alone (XfLoadKeepsPending).
bool DlCanReplay(const DlRun& r) {
    static const bool cpuXf = [] { FILE* f = std::fopen("game:/zcpuxf.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
    if (cpuXf || g_diagFrame) return false;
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
            if (m < GX_IDENTITY && r.loadLo < m * 4 + 12 && m * 4 < r.loadHi) return false;
        }
    return true;
}
// Every vertex on the outer side of one edge of the target (its sides only, not depth): the GPU would clip it all.
bool DlOutside(const DlRun& r, u32 base) {
    static const bool off = [] { FILE* f = std::fopen("game:/zdlcull0.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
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
    if (g_dlRuns.size() > 6000) DlReset();
    const VtxPlan& pl = PlanFor(fmt);
    if (pl.rf->texMtxIdx) return 0;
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
                if (e.op == 0) { std::memcpy(g_pal[base + e.entry], &s.xfm[e.pn * 4], sizeof g_pal[0]); continue; }
                const Array& a = s.arrays[GX_POS_MTX_ARRAY + (e.op - 0x20) / 8];
                if (a.data) XfWrite(e.word & 0xFFF, a.data + (e.word >> 16) * a.stride, ((e.word >> 12) & 0xF) + 1);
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
            AddDraw();
            g_stat = nullptr;
            return r.bytes;
        }
        ++g_dlPerf.stale;
        if (r.hits > 120) r.misses = 0;                  // it seldom changes
        if (++r.misses >= 3) r.never = true;
        r.bytes = 0; r.seen = 0;
        return 0;
    }
    if (r.firstFrame != g_frame) { r.firstFrame = g_frame; ++r.seen; }
    if (r.seen < 3 || g_frame < g_dlHold || g_diagFrame) return 0;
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
                   "hashing %.2f ms; %u built, %u changed, %u KB",
                   g_dlPerf.hits * f, g_dlPerf.verts * f, g_dlPerf.culled * f, g_dlPerf.culledVerts * f,
                   g_dlPerf.hashT / 49875.f * f, (unsigned)g_dlPerf.builds, (unsigned)g_dlPerf.stale, (unsigned)(g_dlPos >> 10));
    g_dlPerf = DlPerf{};
}
