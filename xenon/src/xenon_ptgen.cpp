// Portuguese (Brazil) made on the console from the player's own disc: the pack lang/PorEU that dvd.cpp puts over
// /EU/EngEU (xenon_lang.cpp). Nothing of the game is shipped: only our texts (xn_ptbr.h, from lang/pt_br.json) and
// this code.
//   Message/Message.arc              the English archive with our texts in place of the English ones, by message id
//   Font/mj2d00_MessageFont_32_I4    the Spanish font plus a-grave, a/o-tilde, c-cedilla, a/e/o-circumflex: copied
//                                    from the French one when it has them, made here otherwise
//   Font/mj2d01_marioFont_64_IA4     the Spanish one plus the same, all made here (the French has only e-grave/acute)
// The same as tools/nsmbw_lang.py and tools/nsmbw_font.py (--tri for marioFont), byte for byte (checked on the PC with
// xenon_ptgen_test.cpp).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>
#include <set>

#include "xn_ptbr.h"

namespace xnpt {
using Bytes = std::vector<uint8_t>;
uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t Be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
void Put32(Bytes& b, size_t at, uint32_t v) { b[at] = v >> 24; b[at + 1] = v >> 16; b[at + 2] = v >> 8; b[at + 3] = v; }
void Put16(Bytes& b, size_t at, uint16_t v) { b[at] = v >> 8; b[at + 1] = v; }
void Add32(Bytes& b, uint32_t v) { b.push_back(v >> 24); b.push_back(v >> 16); b.push_back(v >> 8); b.push_back(v); }
void Add16(Bytes& b, uint16_t v) { b.push_back(v >> 8); b.push_back(v); }
void PadTo(Bytes& b, size_t align) { while (b.size() % align) b.push_back(0); }

// ---- BMG: the texts by id replaced, as tools/nsmbw_lang.py bmg_write -------------------------------------------------
bool BmgReplace(const Bytes& in, Bytes& out) {
    if (in.size() < 0x20 || std::memcmp(in.data(), "MESGbmg1", 8) != 0) return false;
    const uint32_t nsec = Be32(&in[12]);
    std::vector<std::pair<std::string, Bytes>> secs;
    size_t pos = 0x20;
    for (uint32_t i = 0; i < nsec; ++i) {
        if (pos + 8 > in.size()) return false;
        const uint32_t sz = Be32(&in[pos + 4]);
        if (sz < 8 || pos + sz > in.size()) return false;
        secs.emplace_back(std::string((const char*)&in[pos], 4), Bytes(in.begin() + pos, in.begin() + pos + sz));
        pos += sz;
    }
    const Bytes *inf = nullptr, *dat = nullptr, *mid = nullptr;
    for (auto& s : secs) { if (s.first == "INF1") inf = &s.second; else if (s.first == "DAT1") dat = &s.second; else if (s.first == "MID1") mid = &s.second; }
    if (!inf || !dat || !mid) return false;
    const uint16_t n = Be16(&(*inf)[8]), esize = Be16(&(*inf)[10]);
    if (esize < 4 || 16 + (size_t)n * esize > inf->size() || Be16(&(*mid)[8]) != n || 16 + (size_t)n * 4 > mid->size()) return false;
    std::map<uint32_t, const uint16_t*> pt;
    for (unsigned i = 0; i < kPtCount; ++i) pt[kPtIndex[i][0]] = &kPtWords[kPtIndex[i][1]];
    // DAT1: the empty text at 0, then each text in order.
    Bytes d{0, 0};
    std::vector<uint32_t> offs;
    const uint8_t* const text = dat->data() + 8;
    const size_t textBytes = dat->size() - 8;
    for (uint16_t i = 0; i < n; ++i) {
        const uint32_t id = Be32(&(*mid)[16 + 4 * i]);
        const auto it = pt.find(id);
        Bytes t;
        if (it != pt.end()) {
            for (const uint16_t* w = it->second; *w;) {
                if (*w == 0x1A) {   // a control code: its size is in its next byte, and it may hold zero words
                    const int words = (w[1] >> 8) / 2;
                    for (int k = 0; k < words; ++k) Add16(t, w[k]);
                    w += words > 0 ? words : 1;
                    continue;
                }
                Add16(t, *w++);
            }
        } else {
            size_t o = Be32(&(*inf)[16 + i * esize]);
            while (o + 2 <= textBytes) {
                const uint16_t c = Be16(text + o);
                if (c == 0) break;
                if (c == 0x1A) {
                    if (o + 3 > textBytes) return false;
                    const size_t len = text[o + 2];
                    if (len < 3 || o + len > textBytes) return false;
                    t.insert(t.end(), text + o, text + o + len); o += len; continue;
                }
                Add16(t, c); o += 2;
            }
        }
        if (t.empty()) { offs.push_back(0); continue; }
        offs.push_back((uint32_t)d.size());
        d.insert(d.end(), t.begin(), t.end()); Add16(d, 0);
    }
    auto section = [](const char* magic, const Bytes& payload) {
        Bytes b(magic, magic + 4); Add32(b, 0); b.insert(b.end(), payload.begin(), payload.end());
        PadTo(b, 32); Put32(b, 4, (uint32_t)b.size()); return b;
    };
    Bytes infp; Add16(infp, n); Add16(infp, esize); infp.insert(infp.end(), inf->begin() + 12, inf->begin() + 16);
    for (uint16_t i = 0; i < n; ++i) {
        Add32(infp, offs[i]);
        infp.insert(infp.end(), inf->begin() + 16 + i * esize + 4, inf->begin() + 16 + (i + 1) * esize);
    }
    const Bytes newInf = section("INF1", infp), newDat = section("DAT1", d);
    Bytes body;
    for (auto& s : secs) {
        const Bytes& b = s.first == "INF1" ? newInf : s.first == "DAT1" ? newDat : s.second;
        body.insert(body.end(), b.begin(), b.end());
    }
    out.assign(in.begin(), in.begin() + 0x20);
    Put32(out, 8, (uint32_t)(0x20 + body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return true;
}

// ---- U8: each file's data again (the BMG replaced), as tools/nsmbw_lang.py u8_write --------------------------------
bool ArcReplaceBmg(const Bytes& in, Bytes& out) {
    if (in.size() < 0x20 || Be32(in.data()) != 0x55AA382Du) return false;
    const uint32_t root = Be32(&in[4]), dstart = Be32(&in[12]);
    if (root + 12 > in.size()) return false;
    const uint32_t total = Be32(&in[root + 8]);
    if (root + (size_t)total * 12 > in.size() || dstart > in.size()) return false;
    out.assign(in.begin(), in.begin() + dstart);
    size_t pos = dstart;
    int bmgs = 0;
    for (uint32_t i = 1; i < total; ++i) {
        const size_t node = root + i * 12;
        if (in[node] != 0) continue;   // a folder
        const uint32_t at = Be32(&in[node + 4]), size = Be32(&in[node + 8]);
        if ((size_t)at + size > in.size()) return false;
        Bytes data(in.begin() + at, in.begin() + at + size), changed;
        if (size >= 8 && std::memcmp(data.data(), "MESGbmg1", 8) == 0) {
            if (!BmgReplace(data, changed)) return false;
            data.swap(changed); ++bmgs;
        }
        pos = (pos + 0x1F) & ~size_t(0x1F);
        out.resize(pos, 0);
        Put32(out, node + 4, (uint32_t)pos); Put32(out, node + 8, (uint32_t)data.size());
        out.insert(out.end(), data.begin(), data.end());
        pos = out.size();
    }
    return bmgs > 0;
}

// ---- BRFNT (IA4 sheets) with the Portuguese letters, as tools/nsmbw_font.py ----------------------------------------
struct Img {   // a glyph's slot, a byte a pixel (IA4: alpha high nibble)
    int w = 0, h = 0; std::vector<uint8_t> p;
    uint8_t& at(int x, int y) { return p[y * w + x]; }
    uint8_t at(int x, int y) const { return p[y * w + x]; }
};
bool Ink(uint8_t a) { return (a >> 4) > 0; }

struct Font {
    Bytes hdr, finf;
    int cw = 0, ch = 0; uint32_t ss = 0; uint16_t ns = 0, fmt = 0, cols = 0, rows = 0, sw = 0, sh = 0; uint32_t off = 0;
    Bytes tglp32;
    std::vector<std::vector<uint8_t>> sheets;   // sw x sh, a byte a pixel
    struct W { int8_t l; uint8_t g; int8_t c; };
    std::vector<W> widths;
    struct Cmap { uint16_t lo, hi, meth; Bytes pay; };
    std::vector<Cmap> cmaps;
    std::map<uint32_t, int> code2idx;
    std::vector<std::pair<uint32_t, int>> added;
    int nglyphs = 0;

    bool Parse(const Bytes& d) {
        if (d.size() < 16 || std::memcmp(d.data(), "RFNT", 4) != 0) return false;
        hdr.assign(d.begin(), d.begin() + 16);
        size_t pos = Be16(&d[12]); const int n = Be16(&d[14]);
        const uint8_t *t = nullptr, *c = nullptr;
        for (int i = 0; i < n; ++i) {
            if (pos + 8 > d.size()) return false;
            const uint32_t sz = Be32(&d[pos + 4]);
            if (sz < 8 || pos + sz > d.size()) return false;
            const uint8_t* s = &d[pos];
            if (!std::memcmp(s, "FINF", 4)) finf.assign(s, s + sz);
            else if (!std::memcmp(s, "TGLP", 4)) { if (sz < 32) return false; t = s; }
            else if (!std::memcmp(s, "CWDH", 4)) c = s;
            else if (!std::memcmp(s, "CMAP", 4)) cmaps.push_back(Cmap{Be16(s + 8), Be16(s + 10), Be16(s + 12), Bytes(s + 20, s + sz)});
            pos += sz;
        }
        if (finf.empty() || !t || !c) return false;
        tglp32.assign(t, t + 32);
        cw = t[8]; ch = t[9]; ss = Be32(t + 12); ns = Be16(t + 16); fmt = Be16(t + 18); cols = Be16(t + 20); rows = Be16(t + 22);
        sw = Be16(t + 24); sh = Be16(t + 26); off = Be32(t + 28);
        if (fmt != 2 || !cols || !rows || sw % 8 || sh % 4 || (uint32_t)sw * sh != ss || off + (size_t)ns * ss > d.size()) return false;
        for (int i = 0; i < ns; ++i) {
            std::vector<uint8_t> img(ss);
            const uint8_t* b = &d[off + (size_t)i * ss];
            for (int ty = 0; ty < sh; ty += 4) for (int tx = 0; tx < sw; tx += 8)
                for (int y = 0; y < 4; ++y) for (int x = 0; x < 8; ++x) img[(ty + y) * sw + tx + x] = *b++;
            sheets.push_back(std::move(img));
        }
        const int a = Be16(c + 8), e = Be16(c + 10);
        for (int i = 0; i <= e - a; ++i) widths.push_back(W{(int8_t)c[16 + 3 * i], c[17 + 3 * i], (int8_t)c[18 + 3 * i]});
        for (const Cmap& m : cmaps) {
            if (m.meth == 0) { const int first = Be16(m.pay.data()); for (int k = 0; k <= m.hi - m.lo; ++k) code2idx[m.lo + k] = first + k; }
            else if (m.meth == 1) { for (int k = 0; k <= m.hi - m.lo; ++k) { const uint16_t v = Be16(&m.pay[2 * k]); if (v != 0xFFFF) code2idx[m.lo + k] = v; } }
            else { const int cnt = Be16(m.pay.data()); for (int k = 0; k < cnt; ++k) code2idx[Be16(&m.pay[2 + 4 * k])] = Be16(&m.pay[4 + 4 * k]); }
        }
        nglyphs = (int)widths.size();
        return true;
    }
    int PerSheet() const { return cols * rows; }
    int Glyph(uint32_t c) const { const auto it = code2idx.find(c); return it == code2idx.end() ? -1 : it->second; }
    Img Cell(int idx) const {
        const int s = idx / PerSheet(), k = idx % PerSheet(), r = k / cols, c = k % cols, w = sw / cols, h = sh / rows;
        Img o; o.w = w; o.h = h; o.p.resize(w * h);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) o.at(x, y) = sheets[s][(r * h + y) * sw + c * w + x];
        return o;
    }
    void SetCell(int idx, const Img& img) {
        while (idx / PerSheet() >= (int)sheets.size()) sheets.emplace_back(ss, 0);
        const int s = idx / PerSheet(), k = idx % PerSheet(), r = k / cols, c = k % cols, w = sw / cols, h = sh / rows;
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) sheets[s][(r * h + y) * sw + c * w + x] = img.at(x, y);
    }
    void Add(uint32_t code, const Img& img, W w) {
        const int idx = nglyphs++;
        SetCell(idx, img); widths.push_back(w); code2idx[code] = idx; added.emplace_back(code, idx);
    }
    Bytes Build() {
        Bytes tg = tglp32; Put16(tg, 16, (uint16_t)sheets.size());
        Bytes cwdh{'C', 'W', 'D', 'H', 0, 0, 0, 0}; Add16(cwdh, 0); Add16(cwdh, (uint16_t)(widths.size() - 1)); Add32(cwdh, 0);
        for (const W& w : widths) { cwdh.push_back((uint8_t)w.l); cwdh.push_back(w.g); cwdh.push_back((uint8_t)w.c); }
        PadTo(cwdh, 4); Put32(cwdh, 4, (uint32_t)cwdh.size());
        for (Cmap& m : cmaps) if (m.meth == 2) {   // the first scan map gets the new codes, sorted
            std::set<std::pair<uint32_t, int>> pairs;
            const int cnt = Be16(m.pay.data());
            for (int k = 0; k < cnt; ++k) pairs.emplace(Be16(&m.pay[2 + 4 * k]), Be16(&m.pay[4 + 4 * k]));
            for (auto& a : added) pairs.insert(a);
            Bytes p; Add16(p, (uint16_t)pairs.size());
            for (auto& q : pairs) { Add16(p, (uint16_t)q.first); Add16(p, (uint16_t)q.second); }
            m.pay = p;
            break;
        }
        Bytes out = hdr;
        const size_t finfPos = out.size(); out.insert(out.end(), finf.begin(), finf.end());
        const size_t tglpPos = out.size(), dataOff = (tglpPos + 32 + 0x1F) & ~size_t(0x1F);
        Put32(tg, 4, (uint32_t)(dataOff - tglpPos + sheets.size() * ss)); Put32(tg, 28, (uint32_t)dataOff);
        out.insert(out.end(), tg.begin(), tg.end()); out.resize(dataOff, 0);
        for (const auto& img : sheets)
            for (int ty = 0; ty < sh; ty += 4) for (int tx = 0; tx < sw; tx += 8)
                for (int y = 0; y < 4; ++y) for (int x = 0; x < 8; ++x) out.push_back(img[(ty + y) * sw + tx + x]);
        const size_t cwdhPos = out.size(); out.insert(out.end(), cwdh.begin(), cwdh.end());
        std::vector<size_t> cmapPos;
        for (const Cmap& m : cmaps) {
            Bytes b{'C', 'M', 'A', 'P', 0, 0, 0, 0}; Add16(b, m.lo); Add16(b, m.hi); Add16(b, m.meth); Add16(b, 0); Add32(b, 0);
            b.insert(b.end(), m.pay.begin(), m.pay.end()); PadTo(b, 4); Put32(b, 4, (uint32_t)b.size());
            cmapPos.push_back(out.size()); out.insert(out.end(), b.begin(), b.end());
        }
        for (size_t i = 0; i < cmapPos.size(); ++i) Put32(out, cmapPos[i] + 16, i + 1 < cmapPos.size() ? (uint32_t)(cmapPos[i + 1] + 8) : 0);
        Put32(out, finfPos + 0x10, (uint32_t)(tglpPos + 8)); Put32(out, finfPos + 0x14, (uint32_t)(cwdhPos + 8));
        Put32(out, finfPos + 0x18, cmapPos.empty() ? 0 : (uint32_t)(cmapPos[0] + 8));
        Put32(out, 8, (uint32_t)out.size()); Put16(out, 14, (uint16_t)(3 + cmapPos.size()));
        return out;
    }
};

Img Shift(const Img& a, int dx, int dy) {
    Img o; o.w = a.w; o.h = a.h; o.p.assign(a.p.size(), 0);
    for (int y = 0; y < a.h; ++y) for (int x = 0; x < a.w; ++x) {
        const int sx = x - dx, sy = y - dy;
        if (sx >= 0 && sx < a.w && sy >= 0 && sy < a.h) o.at(x, y) = a.at(sx, sy);
    }
    return o;
}
Img Over(const Img& a, const Img& b) { Img o = a; for (size_t i = 0; i < o.p.size(); ++i) o.p[i] = std::max(a.p[i], b.p[i]); return o; }
bool Rows(const Img& a, int& lo, int& hi) {
    lo = a.h; hi = -1;
    for (int y = 0; y < a.h; ++y) for (int x = 0; x < a.w; ++x) if (Ink(a.at(x, y))) { lo = std::min(lo, y); hi = std::max(hi, y); }
    return hi >= 0;
}
bool Cols(const Img& a, int& lo, int& hi) {
    lo = a.w; hi = -1;
    for (int y = 0; y < a.h; ++y) for (int x = 0; x < a.w; ++x) if (Ink(a.at(x, y))) { lo = std::min(lo, x); hi = std::max(hi, x); }
    return hi >= 0;
}
int RoundHalfEven(double v) {   // Python's round()
    const double f = std::floor(v), r = v - f;
    if (r > 0.5) return (int)f + 1;
    if (r < 0.5) return (int)f;
    return ((long long)f % 2 == 0) ? (int)f : (int)f + 1;
}
// The pixels of `accented` that `plain` doesn't have, above plain's top.
Img AccentOf(const Font& f, uint32_t accented, uint32_t plain) {
    const Img A = f.Cell(f.Glyph(accented)), P = f.Cell(f.Glyph(plain));
    Img o = A;
    for (size_t i = 0; i < o.p.size(); ++i) o.p[i] = (Ink(A.p[i]) && !Ink(P.p[i])) ? A.p[i] : 0;
    int top, bot; if (!Rows(P, top, bot)) top = f.ch;
    for (int y = std::max(top, 0); y < o.h; ++y) for (int x = 0; x < o.w; ++x) o.at(x, y) = 0;
    return o;
}
Img Centred(const Font& f, const Img& acc, uint32_t target) {
    const Font::W w = f.widths[f.Glyph(target)];
    int lo, hi; if (!Cols(acc, lo, hi)) return acc;
    const double midAcc = (lo + hi) / 2.0, midT = (w.l + (w.l + w.g)) / 2.0;
    return Shift(acc, RoundHalfEven(midT - midAcc), 0);
}
Img LiftTo(const Font& f, const Img& acc, uint32_t target, uint32_t ref) {
    int t0, t1, r0, r1;
    if (!Rows(f.Cell(f.Glyph(target)), t0, t1) || !Rows(f.Cell(f.Glyph(ref)), r0, r1)) return acc;
    return Shift(acc, 0, t0 - r0);
}
Img Mirror(const Img& a) { Img o = a; for (int y = 0; y < a.h; ++y) for (int x = 0; x < a.w; ++x) o.at(x, y) = a.at(a.w - 1 - x, y); return o; }

// The Portuguese letters into base; other (may be null) has some of them drawn already.
bool AddPortuguese(Font& base, const Font* other) {
    static const uint32_t want[7] = {0xE0, 0xE3, 0xE7, 0xEA, 0xF5, 0xE2, 0xF4};   // a-grave a-tilde c-cedilla e-circ o-tilde a-circ o-circ
    for (uint32_t c : {0x61u, 0x63u, 0x65u, 0x6Eu, 0x6Fu, 0xE1u, 0xE9u, 0xF1u, 0x2Cu}) if (base.Glyph(c) < 0) return false;
    for (uint32_t c : want) {
        if (base.Glyph(c) >= 0) continue;
        if (other && other->Glyph(c) >= 0) { base.Add(c, other->Cell(other->Glyph(c)), other->widths[other->Glyph(c)]); continue; }
        const uint32_t plain = c == 0xE7 ? 0x63 : (c == 0xEA ? 0x65 : (c == 0xF5 || c == 0xF4) ? 0x6F : 0x61);
        const Img P = base.Cell(base.Glyph(plain));
        Img acc;
        if (c == 0xE3 || c == 0xF5) acc = LiftTo(base, Centred(base, AccentOf(base, 0xF1, 0x6E), plain), plain, 0x6E);
        else if (c == 0xE0) acc = Centred(base, Mirror(AccentOf(base, 0xE1, 0x61)), 0x61);
        else if (c == 0xE7) {
            Img C = base.Cell(base.Glyph(0x2C));
            int rc0, rc1, rm0, rm1, cc0, cc1, cm0, cm1;
            if (!Rows(P, rc0, rc1) || !Rows(C, rm0, rm1) || !Cols(P, cc0, cc1) || !Cols(C, cm0, cm1)) return false;
            const int hm = rm1 - rm0 + 1, wm = cm1 - cm0 + 1;
            int top = rc1 + 1;
            if (rc1 + 1 + hm > base.ch) {   // too tall to fit under the c (marioFont): smaller, touching the c
                top = rc1 - 5;   // up into the c: the text's outline would cut it off from the letter
                const int H = base.ch - 1 - top, W = std::max(1, (wm * H + hm / 2) / hm);
                Img S = C; std::fill(S.p.begin(), S.p.end(), 0);
                for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) S.at(x, y) = C.at(cm0 + x * wm / W, rm0 + y * hm / H);
                C = S; rm0 = 0; rm1 = H - 1; cm0 = 0; cm1 = W - 1;
            }
            acc = Shift(C, (int)((cc0 + cc1) / 2.0 - (cm0 + cm1) / 2.0), top - rm0);
        } else acc = LiftTo(base, Centred(base, AccentOf(base, 0xE9, 0x65), plain), plain, 0x65);   // circumflex: the acute (a triangle in these fonts)
        base.Add(c, Over(P, acc), base.widths[base.Glyph(plain)]);
    }
    return true;
}
} // namespace xnpt

// The three files; false (and nothing written) if a disc file is missing or isn't what it should be.
bool XnPtMakeMessage(const std::vector<uint8_t>& engArc, std::vector<uint8_t>& out) { return xnpt::ArcReplaceBmg(engArc, out); }
bool XnPtMakeFont(const std::vector<uint8_t>& spa, const std::vector<uint8_t>* fra, std::vector<uint8_t>& out) {
    xnpt::Font base, other;
    if (!base.Parse(spa)) return false;
    if (fra && !other.Parse(*fra)) fra = nullptr;
    if (fra && (other.cw != base.cw || other.ch != base.ch || other.sw != base.sw || other.sh != base.sh || other.cols != base.cols || other.rows != base.rows)) fra = nullptr;
    if (!xnpt::AddPortuguese(base, fra ? &other : nullptr)) return false;
    out = base.Build();
    return true;
}
// Changes with the texts and with this code: dvd.cpp makes lang/PorEU again when its versao.txt says otherwise.
extern "C" uint32_t XnPtStamp() {
    uint32_t h = 2166136261u ^ 5u;   // 5: this code's version
    for (unsigned i = 0; i < sizeof kPtWords / sizeof kPtWords[0]; ++i) h = (h ^ kPtWords[i]) * 16777619u;
    for (unsigned i = 0; i < kPtCount; ++i) h = (h ^ kPtIndex[i][0]) * 16777619u;
    return h;
}
