#include "tc/io/exr_write.h"

#include <libdeflate.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <map>
#include <memory>
#include <new>
#include <numeric>

#include "tc/render/parallel.h"

namespace tc::io::exr {

namespace {

// libdeflate's level for zip chunks: files smaller than OpenEXR's (zlib's default level 6) in the
// cases measured; level 6 was up to 37% larger on repetitive 4K AOVs (level 4 up to 4% on 1080p
// half data) for 5-10% less time.
constexpr int kZipLevel = 7;
// Lines per work item (a whole number of chunks): fewer, larger items for one-line chunks.
constexpr int kItemLines = 32;

void put32(std::string& s, std::int32_t v) {
    const std::uint32_t u = static_cast<std::uint32_t>(v);
    for (int i = 0; i < 4; ++i) s.push_back(char((u >> (8 * i)) & 0xff));
}
void putF(std::string& s, float v) {
    std::int32_t i;
    std::memcpy(&i, &v, 4);
    put32(s, i);
}
void put64(unsigned char* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<unsigned char>((v >> (8 * i)) & 0xff);
}
void attr(std::string& s, const char* name, const char* type, const std::string& value) {
    s += name;
    s.push_back('\0');
    s += type;
    s.push_back('\0');
    put32(s, static_cast<std::int32_t>(value.size()));
    s += value;
}

// OpenEXR's RLE: a byte n >= 0 repeats the next byte n + 1 times, n < 0 copies -n bytes.
std::size_t rleEncode(const unsigned char* in, std::size_t n, unsigned char* out) {
    std::size_t o = 0, i = 0;
    while (i < n) {
        std::size_t run = 1;
        while (i + run < n && run < 128 && in[i + run] == in[i]) ++run;
        if (run >= 3) {
            out[o++] = static_cast<unsigned char>(run - 1);
            out[o++] = in[i];
            i += run;
            continue;
        }
        // Literal bytes up to the next run of 3 (or 127 bytes).
        std::size_t j = i;
        while (j < n && j - i < 127 && !(j + 2 < n && in[j] == in[j + 1] && in[j] == in[j + 2])) ++j;
        out[o++] = static_cast<unsigned char>(-static_cast<int>(j - i));
        std::memcpy(out + o, in + i, j - i);
        o += j - i;
        i = j;
    }
    return o;
}

// ---- PIZ (OpenEXR's format; see the decoder in exr_fast.cpp) ----
// A chunk's words per channel (lines one after another; a float is two words, its little-endian
// halves, transformed as two interleaved planes), numbered densely through a table of the values
// that occur, a Haar-like wavelet per channel and word plane, then Huffman codes.

// The wavelet's pair step (14-bit values: plain averages; else modulo 2^16).
inline void wenc14(std::uint16_t a, std::uint16_t b, std::uint16_t& l, std::uint16_t& h) {
    const short as = static_cast<short>(a), bs = static_cast<short>(b);
    l = static_cast<std::uint16_t>(static_cast<short>((as + bs) >> 1));
    h = static_cast<std::uint16_t>(static_cast<short>(as - bs));
}
inline void wenc16(std::uint16_t a, std::uint16_t b, std::uint16_t& l, std::uint16_t& h) {
    const int ao = (a + 0x8000) & 0xffff;
    int m = (ao + b) >> 1;
    int d = ao - b;
    if (d < 0) m = (m + 0x8000) & 0xffff;
    l = static_cast<std::uint16_t>(m);
    h = static_cast<std::uint16_t>(d & 0xffff);
}

template <bool W14>
void wav2EncodeT(std::uint16_t* in, int nx, int ox, int ny, int oy) {
    auto enc = [](std::uint16_t a, std::uint16_t b, std::uint16_t& l, std::uint16_t& h) {
        if constexpr (W14) wenc14(a, b, l, h);
        else wenc16(a, b, l, h);
    };
    const int n = nx > ny ? ny : nx;
    for (int p = 1, p2 = 2; p2 <= n; p = p2, p2 <<= 1) {
        std::uint16_t* py = in;
        std::uint16_t* const ey = in + std::ptrdiff_t(oy) * (ny - p2);
        const std::ptrdiff_t oy1 = std::ptrdiff_t(oy) * p, oy2 = std::ptrdiff_t(oy) * p2;
        const std::ptrdiff_t ox1 = std::ptrdiff_t(ox) * p, ox2 = std::ptrdiff_t(ox) * p2;
        std::uint16_t i00, i01, i10, i11;
        for (; py <= ey; py += oy2) {
            std::uint16_t* px = py;
            std::uint16_t* const ex = py + std::ptrdiff_t(ox) * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                std::uint16_t* p10 = px + oy1;
                std::uint16_t* p11 = p10 + ox1;
                enc(*px, *p01, i00, i01);
                enc(*p10, *p11, i10, i11);
                enc(i00, i10, *px, *p10);
                enc(i01, i11, *p01, *p11);
            }
            if (nx & p) {  // the odd column
                std::uint16_t* p10 = px + oy1;
                enc(*px, *p10, i00, *p10);
                *px = i00;
            }
        }
        if (ny & p) {  // the odd line
            std::uint16_t* px = py;
            std::uint16_t* const ex = py + std::ptrdiff_t(ox) * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                enc(*px, *p01, i00, *p01);
                *px = i00;
            }
        }
    }
}

constexpr int kHufSize = (1 << 16) + 1;  // symbols, the last one the run-length code at most
constexpr int kShortZeroRun = 59, kLongZeroRun = 63, kShortestLongRun = 2 + kLongZeroRun - kShortZeroRun,
              kLongestLongRun = 255 + kShortestLongRun;

// Code lengths of a Huffman code for freq[im..iM] (0 for symbols that don't occur).
void hufLengths(const std::uint64_t* freq, int im, int iM, std::uint8_t* len) {
    thread_local std::vector<std::pair<std::uint64_t, int>> heap;
    thread_local std::vector<int> parent;
    heap.clear();
    const int n = iM - im + 1;
    parent.assign(std::size_t(2 * n), -1);
    for (int i = 0; i < n; ++i)
        if (freq[im + i]) heap.push_back({freq[im + i], i});
    auto cmp = [](const std::pair<std::uint64_t, int>& a, const std::pair<std::uint64_t, int>& b) { return a > b; };
    std::make_heap(heap.begin(), heap.end(), cmp);
    int next = n;
    while (heap.size() > 1) {
        std::pop_heap(heap.begin(), heap.end(), cmp);
        const auto a = heap.back();
        heap.pop_back();
        std::pop_heap(heap.begin(), heap.end(), cmp);
        const auto b = heap.back();
        heap.pop_back();
        parent[std::size_t(a.second)] = parent[std::size_t(b.second)] = next;
        heap.push_back({a.first + b.first, next++});
        std::push_heap(heap.begin(), heap.end(), cmp);
    }
    // Depths: parents are numbered after their children, so one pass from the root down.
    thread_local std::vector<std::uint8_t> depth;
    depth.assign(std::size_t(next), 0);
    for (int i = next - 2; i >= 0; --i)
        if (parent[std::size_t(i)] >= 0) depth[std::size_t(i)] = std::uint8_t(depth[std::size_t(parent[std::size_t(i)])] + 1);
    for (int i = 0; i < n; ++i) len[im + i] = freq[im + i] ? depth[std::size_t(i)] : 0;
}

struct BitOut {  // MSB first
    std::vector<unsigned char>& o;
    std::uint64_t c = 0;
    int lc = 0;
    void put(std::uint64_t code, int len) {
        if (len > 32) {
            put(code >> 32, len - 32);
            code &= 0xffffffffu;
            len = 32;
        }
        c = (c << len) | code;
        lc += len;
        while (lc >= 8) {
            lc -= 8;
            o.push_back(static_cast<unsigned char>(c >> lc));
        }
    }
    void flush() {
        if (lc > 0) o.push_back(static_cast<unsigned char>(c << (8 - lc)));
        lc = 0;
    }
};

void putLe32(std::vector<unsigned char>& o, std::size_t at, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) o[at + std::size_t(i)] = static_cast<unsigned char>((v >> (8 * i)) & 0xff);
}

// OpenEXR's hufCompress layout: im, iM, table length, bit count, 0, the packed code lengths, the codes.
void hufCompress(const std::uint16_t* raw, std::size_t nRaw, std::vector<unsigned char>& o) {
    thread_local std::vector<std::uint64_t> freq(kHufSize), code(kHufSize);
    thread_local std::vector<std::uint8_t> len(kHufSize);
    std::fill(freq.begin(), freq.end(), 0);
    for (std::size_t i = 0; i < nRaw; ++i) ++freq[raw[i]];
    int im = 0;
    while (!freq[std::size_t(im)]) ++im;
    int iM = 65535;
    while (!freq[std::size_t(iM)]) --iM;
    ++iM;  // the run-length symbol
    freq[std::size_t(iM)] = 1;
    hufLengths(freq.data(), im, iM, len.data());
    // Canonical codes as OpenEXR's hufCanonicalCodeTable (longer codes first, numerically).
    std::uint64_t count[59] = {};
    for (int i = im; i <= iM; ++i) ++count[len[std::size_t(i)]];
    std::uint64_t c = 0;
    for (int l = 58; l > 0; --l) {
        const std::uint64_t nc = (c + count[l]) >> 1;
        count[l] = c;
        c = nc;
    }
    for (int i = im; i <= iM; ++i)
        if (len[std::size_t(i)]) code[std::size_t(i)] = count[len[std::size_t(i)]]++;

    const std::size_t base = o.size();
    o.resize(base + 20);
    BitOut b{o};
    for (int i = im; i <= iM; ++i) {  // the packed table, with zero runs
        if (len[std::size_t(i)] == 0) {
            int run = 1;
            while (i < iM && run < kLongestLongRun && len[std::size_t(i + 1)] == 0) ++i, ++run;
            if (run >= 2) {
                if (run >= kShortestLongRun) {
                    b.put(std::uint64_t(kLongZeroRun), 6);
                    b.put(std::uint64_t(run - kShortestLongRun), 8);
                } else {
                    b.put(std::uint64_t(kShortZeroRun + run - 2), 6);
                }
                continue;
            }
        }
        b.put(len[std::size_t(i)], 6);
    }
    b.flush();
    const std::size_t tableLength = o.size() - base - 20, dataStart = o.size();
    // The codes; a run of one value after its first is the run-length code and 8 bits of count
    // when that is shorter (as OpenEXR's sendCode).
    const std::uint64_t rCode = code[std::size_t(iM)];
    const int rLen = len[std::size_t(iM)];
    auto send = [&](int sym, int run) {
        const int l = len[std::size_t(sym)];
        if (l + rLen + 8 < l * run) {
            b.put(code[std::size_t(sym)], l);
            b.put(rCode, rLen);
            b.put(std::uint64_t(run), 8);
        } else {
            for (int k = 0; k <= run; ++k) b.put(code[std::size_t(sym)], l);
        }
    };
    o.reserve(dataStart + nRaw * 2);
    int sym = raw[0], run = 0;
    for (std::size_t i = 1; i < nRaw; ++i) {
        if (raw[i] == sym && run < 255) {
            ++run;
        } else {
            send(sym, run);
            run = 0;
        }
        sym = raw[i];
    }
    send(sym, run);
    const std::uint64_t nBits = (o.size() - dataStart) * 8 + std::uint64_t(b.lc);
    b.flush();
    putLe32(o, base, std::uint32_t(im));
    putLe32(o, base + 4, std::uint32_t(iM));
    putLe32(o, base + 8, std::uint32_t(tableLength));
    putLe32(o, base + 12, std::uint32_t(nBits));
    putLe32(o, base + 16, 0);
}

// A PIZ chunk of `lines` scanlines (raw: scanline layout, channels in file order, `half` per
// channel) into o (cleared).
void pizEncode(const unsigned char* raw, int lines, std::size_t w, const std::vector<char>& half, std::size_t lineBytes,
               std::vector<unsigned char>& o) {
    const std::size_t nCh = half.size();
    thread_local std::vector<std::uint16_t> words;
    thread_local std::vector<std::size_t> starts;
    starts.assign(nCh + 1, 0);
    for (std::size_t c = 0; c < nCh; ++c) starts[c + 1] = starts[c] + w * std::size_t(lines) * (half[c] ? 1 : 2);
    words.resize(starts[nCh]);
    std::size_t off = 0;
    for (std::size_t c = 0; c < nCh; ++c) {
        const std::size_t n = w * (half[c] ? 1 : 2);
        for (int y = 0; y < lines; ++y)
            std::memcpy(words.data() + starts[c] + std::size_t(y) * n, raw + std::size_t(y) * lineBytes + off, 2 * n);
        off += 2 * n;
    }
    // The values that occur (0 always counts, unstored), numbered densely.
    unsigned char bitmap[8192] = {};
    for (std::uint16_t v : words) bitmap[v >> 3] |= static_cast<unsigned char>(1 << (v & 7));
    bitmap[0] &= ~1;
    int minNonZero = 8191, maxNonZero = 0;
    for (int i = 0; i < 8192; ++i)
        if (bitmap[i]) {
            minNonZero = std::min(minNonZero, i);
            maxNonZero = i;
        }
    thread_local std::vector<std::uint16_t> lut(65536);
    int k = 0;
    for (int i = 0; i < 65536; ++i)
        lut[std::size_t(i)] = (i == 0 || (bitmap[i >> 3] & (1 << (i & 7)))) ? std::uint16_t(k++) : 0;
    const int maxValue = k - 1;
    for (std::uint16_t& v : words) v = lut[v];
    o.clear();
    o.push_back(static_cast<unsigned char>(minNonZero & 0xff));
    o.push_back(static_cast<unsigned char>(minNonZero >> 8));
    o.push_back(static_cast<unsigned char>(maxNonZero & 0xff));
    o.push_back(static_cast<unsigned char>(maxNonZero >> 8));
    if (minNonZero <= maxNonZero) o.insert(o.end(), bitmap + minNonZero, bitmap + maxNonZero + 1);
    for (std::size_t c = 0; c < nCh; ++c) {
        const int size = half[c] ? 1 : 2;
        for (int j = 0; j < size; ++j) {
            std::uint16_t* p = words.data() + starts[c] + std::size_t(j);
            if (maxValue < (1 << 14)) wav2EncodeT<true>(p, int(w), size, lines, int(w) * size);
            else wav2EncodeT<false>(p, int(w), size, lines, int(w) * size);
        }
    }
    const std::size_t lengthAt = o.size();
    o.resize(o.size() + 4);
    hufCompress(words.data(), words.size(), o);
    putLe32(o, lengthAt, std::uint32_t(o.size() - lengthAt - 4));
}

// ---- DWAA / DWAB (OpenEXR's lossy DCT format, as its DwaCompressor writes it: version 2 with the
// channel rules, AC values Huffman coded) ----
namespace dwa {

float halfBits(std::uint16_t h) {  // exact
    const std::uint32_t s = std::uint32_t(h & 0x8000u) << 16, e = (h >> 10) & 31u, m = h & 0x3ffu;
    if (e == 0) {
        const float v = float(m) * 5.9604644775390625e-08f;  // m * 2^-24, exact
        return s ? -v : v;
    }
    const std::uint32_t b = e == 31 ? (s | 0x7f800000u | (m << 13)) : (s | ((e + 112u) << 23) | (m << 13));
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}

std::uint16_t toHalf(float f) {
    unsigned short h;
    floatToHalfExr(&f, &h, 1);
    return h;
}

// OpenEXR's dwaCompressorToNonlinear (indexed by the half's bits): |h| <= 1 -> h^(1/2.2), else
// log(h) / log(e^2.2) + 1, signed; NaN and inf -> 0. libm's powf / logf computed in double and
// rounded once: the same table as OpenEXR's dwaLookups.h (checked entry by entry).
const std::uint16_t* toNonlinear() {
    static const std::vector<std::uint16_t> t = [] {
        std::vector<std::uint16_t> v(65536, 0);
        const float logBase = float(std::pow(2.7182818, 2.2));
        const float logOfBase = float(std::log(double(logBase)));
        for (int i = 1; i < 65536; ++i) {
            if ((i & 0x7c00) == 0x7c00) continue;
            const float h = halfBits(std::uint16_t(i));
            const float sign = h < 0 ? -1.0f : 1.0f, a = std::fabs(h);
            if (a <= 1.0f) v[std::size_t(i)] = toHalf(sign * float(std::pow(double(a), double(1.0f / 2.2f))));
            else v[std::size_t(i)] = toHalf(float(double(sign) * (double(float(std::log(double(a))) / logOfBase) + 1.0)));
        }
        return v;
    }();
    return t.data();
}

// Every half as a float, and every half's nonlinear value (toNonlinear) as a float.
const float* halfTable() {
    static const std::vector<float> t = [] {
        std::vector<float> v(65536);
        for (int i = 0; i < 65536; ++i) v[std::size_t(i)] = halfBits(std::uint16_t(i));
        return v;
    }();
    return t.data();
}
const float* nonlinearTable() {
    static const std::vector<float> t = [] {
        std::vector<float> v(65536);
        const std::uint16_t* nl = toNonlinear();
        for (int i = 0; i < 65536; ++i) v[std::size_t(i)] = halfBits(nl[i]);
        return v;
    }();
    return t.data();
}

// OpenEXR's closestData / closestDataOffset: per half value with n bits set, for k = 0 .. n - 1
// the nearest half with exactly k bits set (by |x - c| in float, the lowest bits on ties; for
// non-finite x, 2^k - 1 as OpenEXR's search leaves it). Built at first use (~12 ms), the same
// table as dwaLookups.h (checked entry by entry).
struct Closest {
    std::vector<std::uint32_t> offset;
    std::vector<std::uint16_t> data;
};
const Closest& closest() {
    static const Closest t = [] {
        struct C {
            float v;
            std::uint16_t i;
        };
        std::vector<C> byBits[17];
        for (int i = 0; i < 65536; ++i) {
            const float v = halfBits(std::uint16_t(i));
            if (std::isfinite(v)) byBits[std::popcount(unsigned(i))].push_back({v, std::uint16_t(i)});
        }
        for (auto& l : byBits)
            std::sort(l.begin(), l.end(), [](const C& a, const C& b) { return a.v < b.v || (a.v == b.v && a.i < b.i); });
        Closest c;
        c.offset.resize(65536);
        c.data.reserve(524288);
        for (int in = 0; in < 65536; ++in) {
            c.offset[std::size_t(in)] = std::uint32_t(c.data.size());
            const int n = std::popcount(unsigned(in));
            const float x = halfBits(std::uint16_t(in));
            for (int k = 0; k < n; ++k) {
                std::uint16_t best = std::uint16_t((1u << k) - 1);
                if (std::isfinite(x) && k <= 14) {
                    const auto& l = byBits[k];
                    const auto it = std::lower_bound(l.begin(), l.end(), x, [](const C& a, float v) { return a.v < v; });
                    float bestD = INFINITY;
                    best = 0xffff;
                    auto consider = [&](const C& cand) {  // distances only grow away from x
                        const float d = std::fabs(x - cand.v);
                        if (d < bestD || (d == bestD && cand.i < best)) {
                            bestD = d;
                            best = cand.i;
                            return true;
                        }
                        return d <= bestD;
                    };
                    for (auto j = it; j != l.end(); ++j)
                        if (!consider(*j)) break;
                    for (auto j = it; j != l.begin();)
                        if (!consider(*--j)) break;
                }
                c.data.push_back(best);
            }
        }
        return c;
    }();
    return t;
}

// The half with the fewest bits set within tol of src (OpenEXR's quantize).
inline std::uint16_t quantize(std::uint16_t src, float tol, const Closest& cl, const float* hf) {
    const float s = hf[src];
    const std::uint16_t* p = cl.data.data() + cl.offset[src];
    for (int k = 0, n = std::popcount(unsigned(src)); k < n; ++k)
        if (std::fabs(hf[p[k]] - s) < tol) return p[k];
    return src;
}

// One pass of OpenEXR's SSE2 forward DCT (the build x86-64 OpenEXR uses), on 8 values p[0],
// p[stride], ...: its operations in its order.
inline void dct8(float* p, int stride) {
    const float s0 = p[0], s1 = p[stride], s2 = p[2 * stride], s3 = p[3 * stride], s4 = p[4 * stride], s5 = p[5 * stride],
                s6 = p[6 * stride], s7 = p[7 * stride];
    const float c4 = .70710678f, c1h = .490392640f, c2h = .461939770f, c3h = .415734810f, c5h = .277785120f,
                c6h = .191341720f, c7h = .097545161f;
    const float a0 = s0 + s7, a1 = s1 + s2, a3 = s3 + s4, a5 = s5 + s6;
    const float a7 = s0 - s7, a2 = s1 - s2, a4 = s3 - s4, a6 = s5 - s6;
    float k0 = c4 * (a0 + a3), k1 = c4 * (a1 + a5);
    p[0] = (k0 + k1) * .5f;
    p[4 * stride] = (k0 - k1) * .5f;
    k0 = a2 - a6;
    k1 = a0 - a3;
    p[2 * stride] = c6h * k0 + c2h * k1;
    p[6 * stride] = c6h * k1 - c2h * k0;
    k0 = (a1 - a5) * c4;
    k1 = (a2 + a6) * -c4;
    float rx = a7 - k0, ry = a4 + k1;
    p[3 * stride] = c3h * rx - c5h * ry;
    p[5 * stride] = c5h * rx + c3h * ry;
    rx = a7 + k0;
    ry = k1 - a4;
    p[stride] = c1h * rx - c7h * ry;
    p[7 * stride] = c7h * rx + c1h * ry;
}

// Zigzag index -> row-major position.
constexpr std::uint8_t kZig[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                   41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                   30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

struct Tables {  // error tolerance per coefficient: base error x JPEG's tables normalised
    float y[64], cbcr[64];
};
Tables tolerances(float level) {
    static constexpr int kY[64] = {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
                                   14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
                                   18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
                                   49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
    static constexpr int kC[64] = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
                                   99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                   99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
    const float base = level / 100000.f;
    Tables t;
    for (int i = 0; i < 64; ++i) {
        t.y[i] = base * (float(kY[i]) / 10.0f);
        t.cbcr[i] = base * (float(kC[i]) / 17.0f);
    }
    return t;
}

enum Scheme { kUnknown = 0, kLossy = 1, kRle = 2 };

struct Plan {                                  // a part's channels (file order) classified
    std::vector<int> scheme;                   // per channel
    std::vector<std::array<int, 3>> colour;    // R G B sets by prefix, in prefix order
    std::vector<int> single;                   // lossy channels outside a set, in channel order
    std::string rules;                         // the chunk's rule block (its size first)
};

Plan plan(const std::vector<std::string>& names, const std::vector<char>& half) {
    struct Rule {
        const char* suffix;
        int scheme, type, csc;  // type: 1 half, 2 float (UINT rules never match our channels)
    };
    static constexpr Rule kRules[] = {{"R", kLossy, 1, 0},  {"R", kLossy, 2, 0},  {"G", kLossy, 1, 1},  {"G", kLossy, 2, 1},
                                      {"B", kLossy, 1, 2},  {"B", kLossy, 2, 2},  {"Y", kLossy, 1, -1}, {"Y", kLossy, 2, -1},
                                      {"BY", kLossy, 1, -1}, {"BY", kLossy, 2, -1}, {"RY", kLossy, 1, -1}, {"RY", kLossy, 2, -1},
                                      {"A", kRle, 0, -1},   {"A", kRle, 1, -1},   {"A", kRle, 2, -1}};
    Plan p;
    const std::size_t n = names.size();
    p.scheme.assign(n, kUnknown);
    std::vector<std::string> suffix(n);
    std::map<std::string, std::array<int, 3>> sets;
    for (std::size_t c = 0; c < n; ++c) {
        const std::size_t dot = names[c].rfind('.');
        const std::string prefix = dot == std::string::npos ? std::string() : names[c].substr(0, dot);
        suffix[c] = dot == std::string::npos ? names[c] : names[c].substr(dot + 1);
        auto& set = sets.try_emplace(prefix, std::array<int, 3>{-1, -1, -1}).first->second;
        const int type = half[c] ? 1 : 2;
        for (const Rule& r : kRules)
            if (r.type == type && suffix[c] == r.suffix) {
                p.scheme[c] = r.scheme;
                if (r.csc >= 0) set[std::size_t(r.csc)] = int(c);
            }
    }
    std::vector<char> inSet(n, 0);
    for (const auto& [prefix, set] : sets)
        if (set[0] >= 0 && set[1] >= 0 && set[2] >= 0) {
            p.colour.push_back(set);
            for (int c : set) inSet[std::size_t(c)] = 1;
        }
    for (std::size_t c = 0; c < n; ++c)
        if (p.scheme[c] == kLossy && !inSet[c]) p.single.push_back(int(c));
    // The rules any channel matches, in the list's order.
    std::string rules(2, '\0');
    for (const Rule& r : kRules) {
        bool used = false;
        for (std::size_t c = 0; c < n && !used; ++c) used = r.type == (half[c] ? 1 : 2) && suffix[c] == r.suffix;
        if (!used) continue;
        rules += r.suffix;
        rules.push_back('\0');
        rules.push_back(char(((r.csc + 1) & 15) << 4 | (r.scheme & 3) << 2));
        rules.push_back(char(r.type));
    }
    rules[0] = char(rules.size() & 0xff);
    rules[1] = char(rules.size() >> 8);
    p.rules = std::move(rules);
    return p;
}

// The AC values of a block after its DC (zigzag order): runs of zeros as 0xff00 | length, 0xff00
// when they reach the end (OpenEXR's rleAc).
inline void rleAc(const std::uint16_t* z, std::vector<std::uint16_t>& ac) {
    int i = 1;
    while (i < 64) {
        if (z[i] != 0) {
            ac.push_back(z[i++]);
            continue;
        }
        int run = 1;
        while (i + run < 64 && z[i + run] == 0) ++run;
        if (run == 1) ac.push_back(0);
        else if (i + run == 64) ac.push_back(0xff00);
        else ac.push_back(std::uint16_t(0xff00 | run));
        i += run;
    }
}

// The nonlinear value of a lossy channel's sample (a float one clamped to the half range first).
inline float nonlinear(const unsigned char* p, bool half, const float* toNl) {
    if (half) {
        std::uint16_t h;
        std::memcpy(&h, p, 2);
        return toNl[h];
    }
    float v;
    std::memcpy(&v, p, 4);
    v = (v < 65504.0f) ? v : 65504.0f;    // std::min(65504, v): NaN -> 65504
    v = (v < -65504.0f) ? -65504.0f : v;  // std::max(v, -65504)
    return toNl[toHalf(v)];
}

struct LossyChannel {  // where a lossy channel's samples are in the chunk's scanlines
    const unsigned char* base;
    bool half;
};

// Encodes block rows [j0, j1) of a lossy encoder's channels (1, or 3 as R G B) of a chunk (raw
// scanlines of lineBytes): AC values appended to ac, DC values into dc[c * blocks + block].
void encodeLossy(const LossyChannel* ch, int n, std::size_t lineBytes, int w, int lines, int j0, int j1, const Tables& tol,
                 std::vector<std::uint16_t>& ac, std::uint16_t* dc, std::size_t blocks) {
    const Closest& cl = closest();
    const float* hf = halfTable();
    const float* toNl = nonlinearTable();
    const int bx = (w + 7) / 8;
    float buf[3][64];
    std::uint16_t coef[64], zig[64];
    int xs[8], ys[8];
    auto mirror = [](int v, int size) {
        if (v >= size) v = size - (v - (size - 1));
        return v < 0 ? size - 1 : v;
    };
    for (int j = j0; j < j1; ++j) {
        for (int k = 0; k < 8; ++k) ys[k] = mirror(8 * j + k, lines);
        std::size_t b = std::size_t(j) * std::size_t(bx);
        for (int i = 0; i < bx; ++i, ++b) {
            for (int k = 0; k < 8; ++k) xs[k] = mirror(8 * i + k, w);
            const bool inside = 8 * i + 8 <= w;
            for (int c = 0; c < n; ++c) {
                float* d = buf[c];
                if (ch[c].half) {
                    if (inside) {  // no mirroring: 8 consecutive samples per row
                        for (int y = 0; y < 8; ++y) {
                            std::uint16_t h[8];
                            std::memcpy(h, ch[c].base + std::size_t(ys[y]) * lineBytes + 2 * std::size_t(8 * i), 16);
                            for (int x = 0; x < 8; ++x) d[8 * y + x] = toNl[h[x]];
                        }
                    } else {
                        for (int y = 0; y < 8; ++y) {
                            const unsigned char* row = ch[c].base + std::size_t(ys[y]) * lineBytes;
                            for (int x = 0; x < 8; ++x) d[8 * y + x] = nonlinear(row + 2 * std::size_t(xs[x]), true, toNl);
                        }
                    }
                } else {
                    for (int y = 0; y < 8; ++y) {
                        const unsigned char* row = ch[c].base + std::size_t(ys[y]) * lineBytes;
                        for (int x = 0; x < 8; ++x) d[8 * y + x] = nonlinear(row + 4 * std::size_t(xs[x]), false, toNl);
                    }
                }
            }
            if (n == 3)
                for (int k = 0; k < 64; ++k) {
                    const float r = buf[0][k], g = buf[1][k], bl = buf[2][k];
                    buf[0][k] = 0.2126f * r + 0.7152f * g + 0.0722f * bl;
                    buf[1][k] = -0.1146f * r - 0.3854f * g + 0.5000f * bl;
                    buf[2][k] = 0.5000f * r - 0.4542f * g - 0.0458f * bl;
                }
            for (int c = 0; c < n; ++c) {
                float* d = buf[c];
                for (int col = 0; col < 8; ++col) dct8(d + col, 8);
                for (int row = 0; row < 8; ++row) dct8(d + 8 * row, 1);
                floatToHalfExr(d, coef, 64);
                const float* t = c == 0 ? tol.y : tol.cbcr;
                for (int k = 0; k < 64; ++k) coef[k] = quantize(coef[k], t[k], cl, hf);
                for (int k = 0; k < 64; ++k) zig[k] = coef[kZig[k]];
                dc[std::size_t(c) * blocks + b] = zig[0];
                rleAc(zig, ac);
            }
        }
    }
}

}  // namespace dwa

struct Sorted {  // a part's channels in file (name) order
    std::vector<int> order;            // caller index of file channel k
    std::vector<std::size_t> offset;   // bytes into a scanline, per file channel
    std::vector<char> half;            // per file channel
    std::size_t lineBytes = 0;
    dwa::Plan dwa;                     // DWAA / DWAB only
};

// Appends OpenEXR's zip of n bytes (byte reorder, predictor, deflate) to o.
void zipAppend(libdeflate_compressor* z, const unsigned char* in, std::size_t n, std::vector<unsigned char>& o) {
    thread_local std::vector<unsigned char> t;
    t.resize(n);
    const std::size_t half = (n + 1) / 2;
    for (std::size_t i = 0; i < half; ++i) t[i] = in[2 * i];
    for (std::size_t i = half; i < n; ++i) t[i] = in[2 * (i - half) + 1];
    for (std::size_t i = n - 1; i > 0 && n; --i) t[i] = static_cast<unsigned char>(t[i] - t[i - 1] + 384u);
    const std::size_t at = o.size();
    o.resize(at + libdeflate_zlib_compress_bound(z, n));
    o.resize(at + libdeflate_zlib_compress(z, t.data(), n, o.data() + at, o.size() - at));
}

void deflateAppend(libdeflate_compressor* z, const unsigned char* in, std::size_t n, std::vector<unsigned char>& o) {
    const std::size_t at = o.size();
    o.resize(at + libdeflate_zlib_compress_bound(z, n));
    o.resize(at + libdeflate_zlib_compress(z, in, n, o.data() + at, o.size() - at));
}

libdeflate_compressor* threadCompressor() {  // stateless between calls: safe in nested loops
    thread_local std::unique_ptr<libdeflate_compressor, void (*)(libdeflate_compressor*)> z(nullptr, libdeflate_free_compressor);
    if (!z) z.reset(libdeflate_alloc_compressor(kZipLevel));
    if (!z) throw std::bad_alloc();
    return z.get();
}

// A DWA chunk of `lines` scanlines (raw: scanline layout, channels in file order) into o. split
// (DWAB's 256-line chunks, fewer than the threads): its rows, block rows and streams run in parallel;
// then nothing held across those loops may be thread_local (a waiting thread may take another
// chunk), so its buffers are this call's.
void dwaEncode(const unsigned char* raw, int lines, std::size_t w, const Sorted& s, const dwa::Tables& tol,
               std::vector<unsigned char>& o, bool split) {
    using namespace dwa;
    const std::size_t nCh = s.half.size(), pixels = w * std::size_t(lines);
    const Plan& p = s.dwa;
    struct Buffers {
        std::vector<std::uint16_t> dc, acAll;
        std::vector<std::vector<std::uint16_t>> ac;  // per encoder and band
        std::vector<unsigned char> streams[4];        // unknown, AC, DC, RLE: compressed
        std::size_t unknownRaw = 0, rleOut = 0, rleRaw = 0;
    };
    thread_local Buffers mine;
    Buffers local;
    Buffers& B = split ? local : mine;
    auto loop = [&](int n, const std::function<void(int)>& f) {
        if (split) render::detail::parallelFor(n, f);
        else
            for (int i = 0; i < n; ++i) f(i);
    };

    // Encoders: the colour sets, then the lone lossy channels; AC values encoder by encoder, block
    // by block; DC values one plane per channel, encoder by encoder.
    const int bx = int((w + 7) / 8), by = (lines + 7) / 8;
    const std::size_t blocks = std::size_t(bx) * std::size_t(by);
    struct Encoder {
        LossyChannel ch[3];
        int n;
        std::size_t dc;
    };
    std::vector<Encoder> enc;
    std::size_t dcCount = 0;
    auto add = [&](const int* chans, int n) {
        Encoder e{{}, n, dcCount};
        for (int k = 0; k < n; ++k) e.ch[k] = {raw + s.offset[std::size_t(chans[k])], bool(s.half[std::size_t(chans[k])])};
        enc.push_back(e);
        dcCount += std::size_t(n) * blocks;
    };
    for (const auto& set : p.colour) add(set.data(), 3);
    for (const int& c : p.single) add(&c, 1);
    B.dc.resize(dcCount);
    const int bandRows = split ? 2 : std::max(by, 1), bands = (by + bandRows - 1) / bandRows;
    B.ac.resize(enc.size() * std::size_t(bands));
    for (auto& v : B.ac) v.clear();
    loop(bands, [&](int band) {
        const int j0 = band * bandRows, j1 = std::min(by, j0 + bandRows);
        for (std::size_t e = 0; e < enc.size(); ++e)
            encodeLossy(enc[e].ch, enc[e].n, s.lineBytes, int(w), lines, j0, j1, tol, B.ac[e * std::size_t(bands) + std::size_t(band)],
                        B.dc.data() + enc[e].dc, blocks);
    });
    std::size_t acCount = 0;
    for (const auto& v : B.ac) acCount += v.size();

    // The four streams, each on its own.
    loop(4, [&](int k) {
        std::vector<unsigned char>& out = B.streams[k];
        out.clear();
        if (k == 0) {  // UNKNOWN channels verbatim, one after the other
            std::vector<unsigned char> unknown;
            for (std::size_t c = 0; c < nCh; ++c)
                if (p.scheme[c] == kUnknown) {
                    const std::size_t bytes = (s.half[c] ? 2 : 4) * w;
                    for (int y = 0; y < lines; ++y) {
                        const unsigned char* src = raw + std::size_t(y) * s.lineBytes + s.offset[c];
                        unknown.insert(unknown.end(), src, src + bytes);
                    }
                }
            B.unknownRaw = unknown.size();
            if (!unknown.empty()) deflateAppend(threadCompressor(), unknown.data(), unknown.size(), out);
        } else if (k == 1) {
            if (!acCount) return;
            std::vector<std::uint16_t>* all = &B.ac[0];
            if (B.ac.size() > 1) {
                B.acAll.clear();
                B.acAll.reserve(acCount);
                for (const auto& v : B.ac) B.acAll.insert(B.acAll.end(), v.begin(), v.end());
                all = &B.acAll;
            }
            hufCompress(all->data(), all->size(), out);
        } else if (k == 2) {
            if (!B.dc.empty()) zipAppend(threadCompressor(), reinterpret_cast<const unsigned char*>(B.dc.data()), 2 * B.dc.size(), out);
        } else {  // RLE channels as byte planes, one channel after the other, then RLE and deflate
            std::vector<unsigned char> planes, rle;
            for (std::size_t c = 0; c < nCh; ++c) {
                if (p.scheme[c] != kRle) continue;
                const std::size_t size = s.half[c] ? 2 : 4, at = planes.size();
                planes.resize(at + size * pixels);
                for (int y = 0; y < lines; ++y) {
                    const unsigned char* src = raw + std::size_t(y) * s.lineBytes + s.offset[c];
                    for (std::size_t x = 0; x < w; ++x)
                        for (std::size_t b = 0; b < size; ++b) planes[at + b * pixels + std::size_t(y) * w + x] = src[size * x + b];
                }
            }
            B.rleRaw = planes.size();
            B.rleOut = 0;
            if (planes.empty()) return;
            rle.resize(planes.size() + planes.size() / 127 + 2);
            rle.resize(rleEncode(planes.data(), planes.size(), rle.data()));
            B.rleOut = rle.size();
            deflateAppend(threadCompressor(), rle.data(), rle.size(), out);
        }
    });

    o.assign(11 * 8, 0);
    o.insert(o.end(), p.rules.begin(), p.rules.end());
    for (const auto& st : B.streams) o.insert(o.end(), st.begin(), st.end());
    const std::uint64_t sizes[11] = {2,
                                     B.unknownRaw,
                                     B.streams[0].size(),
                                     B.streams[1].size(),
                                     B.streams[2].size(),
                                     B.streams[3].size(),
                                     B.rleOut,
                                     B.rleRaw,
                                     acCount,
                                     B.dc.size(),
                                     0};  // AC compression: static Huffman
    for (int i = 0; i < 11; ++i) put64(o.data() + 8 * i, sizes[i]);
}

// PXR24 before deflate (OpenEXR's format): per scanline and channel, the differences of
// consecutive samples as byte planes, most significant first: 2 for half, 3 for float rounded to
// 24 bits (sign, exponent, 15 bits of significand; NaN keeps a payload, a rounding that would
// overflow the exponent truncates instead).
std::uint32_t float24(std::uint32_t b) {
    const std::uint32_t s = b & 0x80000000u, e = b & 0x7f800000u, m = b & 0x007fffffu;
    std::uint32_t i;
    if (e == 0x7f800000u) {
        if (m) {
            const std::uint32_t t = m >> 8;
            i = (e >> 8) | t | std::uint32_t(t == 0);
        } else {
            i = e >> 8;
        }
    } else {
        i = ((e | m) + (m & 0x80u)) >> 8;
        if (i >= 0x7f8000u) i = (e | m) >> 8;
    }
    return (s >> 8) | i;
}

void pxr24Planes(const unsigned char* raw, int lines, std::size_t w, const Sorted& s, std::vector<unsigned char>& o) {
    o.resize(std::size_t(lines) * s.lineBytes);  // an upper bound (3 bytes per float, 2 per half)
    unsigned char* t = o.data();
    for (int l = 0; l < lines; ++l) {
        const unsigned char* line = raw + std::size_t(l) * s.lineBytes;
        for (std::size_t j = 0; j < s.half.size(); ++j) {
            const unsigned char* in = line + s.offset[j];
            if (s.half[j]) {
                std::uint32_t prev = 0;
                for (std::size_t i = 0; i < w; ++i) {
                    std::uint16_t v;
                    std::memcpy(&v, in + 2 * i, 2);
                    const std::uint32_t d = v - prev;
                    prev = v;
                    t[i] = static_cast<unsigned char>(d >> 8);
                    t[w + i] = static_cast<unsigned char>(d);
                }
                t += 2 * w;
            } else {
                std::uint32_t prev = 0;
                for (std::size_t i = 0; i < w; ++i) {
                    std::uint32_t b;
                    std::memcpy(&b, in + 4 * i, 4);
                    const std::uint32_t v = float24(b), d = v - prev;
                    prev = v;
                    t[i] = static_cast<unsigned char>(d >> 16);
                    t[w + i] = static_cast<unsigned char>(d >> 8);
                    t[2 * w + i] = static_cast<unsigned char>(d);
                }
                t += 3 * w;
            }
        }
    }
    o.resize(std::size_t(t - o.data()));
}

// B44 / B44A (OpenEXR's format, as its B44Compressor writes it): channel after channel, a half
// channel as 4x4 blocks (the chunk's last row and column of blocks padded by repeating the last
// line and column), a float channel as its lines' values. A block: its values in an ordered code
// (NaN and infinities become 0), differences from the largest value rounded off by the smallest
// shift that fits them in 6 bits, then t[0] (adjusted so the largest value comes out exactly), the
// shift and 15 running differences in 14 bytes; with `flat` (B44A) a block of one value in 3.
inline int b44ShiftAndRound(int x, int shift) {  // x / 2^shift rounded to nearest even
    x <<= 1;
    const int a = (1 << shift) - 1;
    shift += 1;
    const int b = (x >> shift) & 1;
    return (x + a + b) >> shift;
}

int b44Pack(const std::uint16_t s[16], unsigned char b[14], bool flat) {
    unsigned t[16];
    unsigned tMax = 0;
    for (int i = 0; i < 16; ++i) {
        t[i] = (s[i] & 0x7c00) == 0x7c00 ? 0x8000u : s[i] & 0x8000 ? unsigned(~s[i]) & 0xffffu : s[i] | 0x8000u;
        tMax = std::max(tMax, t[i]);
    }
    constexpr int bias = 0x20;
    int shift = -1, d[16], r[15], rMin, rMax;
    do {
        ++shift;
        for (int i = 0; i < 16; ++i) d[i] = b44ShiftAndRound(int(tMax - t[i]), shift);
        r[0] = d[0] - d[4] + bias;
        r[1] = d[4] - d[8] + bias;
        r[2] = d[8] - d[12] + bias;
        r[3] = d[0] - d[1] + bias;
        r[4] = d[4] - d[5] + bias;
        r[5] = d[8] - d[9] + bias;
        r[6] = d[12] - d[13] + bias;
        r[7] = d[1] - d[2] + bias;
        r[8] = d[5] - d[6] + bias;
        r[9] = d[9] - d[10] + bias;
        r[10] = d[13] - d[14] + bias;
        r[11] = d[2] - d[3] + bias;
        r[12] = d[6] - d[7] + bias;
        r[13] = d[10] - d[11] + bias;
        r[14] = d[14] - d[15] + bias;
        rMin = rMax = r[0];
        for (int i = 1; i < 15; ++i) rMin = std::min(rMin, r[i]), rMax = std::max(rMax, r[i]);
    } while (rMin < 0 || rMax > 0x3f);
    if (rMin == bias && rMax == bias && flat) {
        b[0] = static_cast<unsigned char>(t[0] >> 8);
        b[1] = static_cast<unsigned char>(t[0]);
        b[2] = 0xfc;
        return 3;
    }
    const unsigned t0 = (tMax - (unsigned(d[0]) << shift)) & 0xffffu;
    auto u8 = [](int v) { return static_cast<unsigned char>(v); };
    b[0] = static_cast<unsigned char>(t0 >> 8);
    b[1] = static_cast<unsigned char>(t0);
    b[2] = u8((shift << 2) | (r[0] >> 4));
    b[3] = u8((r[0] << 4) | (r[1] >> 2));
    b[4] = u8((r[1] << 6) | r[2]);
    b[5] = u8((r[3] << 2) | (r[4] >> 4));
    b[6] = u8((r[4] << 4) | (r[5] >> 2));
    b[7] = u8((r[5] << 6) | r[6]);
    b[8] = u8((r[7] << 2) | (r[8] >> 4));
    b[9] = u8((r[8] << 4) | (r[9] >> 2));
    b[10] = u8((r[9] << 6) | r[10]);
    b[11] = u8((r[11] << 2) | (r[12] >> 4));
    b[12] = u8((r[12] << 4) | (r[13] >> 2));
    b[13] = u8((r[13] << 6) | r[14]);
    return 14;
}

void b44Encode(const unsigned char* raw, int lines, std::size_t w, const Sorted& s, bool flat, std::vector<unsigned char>& o) {
    std::size_t bound = 0;
    for (std::size_t j = 0; j < s.half.size(); ++j)
        bound += s.half[j] ? ((w + 3) / 4) * ((std::size_t(lines) + 3) / 4) * 14 : 4 * w * std::size_t(lines);
    o.resize(bound);
    unsigned char* p = o.data();
    for (std::size_t j = 0; j < s.half.size(); ++j) {
        const unsigned char* base = raw + s.offset[j];
        if (!s.half[j]) {
            for (int l = 0; l < lines; ++l, p += 4 * w) std::memcpy(p, base + std::size_t(l) * s.lineBytes, 4 * w);
            continue;
        }
        for (int y = 0; y < lines; y += 4) {
            const unsigned char* row[4];
            for (int r = 0; r < 4; ++r) row[r] = base + std::size_t(std::min(y + r, lines - 1)) * s.lineBytes;
            for (std::size_t x = 0; x < w; x += 4) {
                std::uint16_t v[16];
                for (int r = 0; r < 4; ++r)
                    for (std::size_t i = 0; i < 4; ++i) std::memcpy(&v[4 * r + int(i)], row[r] + 2 * std::min(x + i, w - 1), 2);
                p += b44Pack(v, p, flat);
            }
        }
    }
    o.resize(std::size_t(p - o.data()));
}

}  // namespace

int compressionId(const std::string& name) {
    std::string n = name;
    for (char& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (n == "none") return 0;
    if (n == "rle") return 1;
    if (n == "zips") return 2;
    if (n == "zip") return 3;
    if (n == "piz") return 4;
    if (n == "pxr24") return 5;
    if (n == "b44") return 6;
    if (n == "b44a") return 7;
    if (n.rfind("dwaa", 0) == 0 || n.rfind("dwab", 0) == 0) {  // "dwaa", "dwaa:45" (OIIO's level suffix)
        if (n.size() > 4 && (n[4] != ':' || dwaLevel(name) < 0)) return -1;
        return n[3] == 'a' ? 8 : 9;
    }
    return -1;
}

float dwaLevel(const std::string& name) {
    const std::size_t colon = name.find(':');
    if (colon == std::string::npos) return 45.0f;
    char* end = nullptr;
    const float v = std::strtof(name.c_str() + colon + 1, &end);
    return (end && *end == '\0' && end != name.c_str() + colon + 1 && std::isfinite(v) && v >= 0) ? v : -1.0f;
}

void floatToHalfExr(const float* in, unsigned short* out, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {  // selects as masks, so that it vectorises
        std::uint32_t b;
        std::memcpy(&b, in + i, 4);
        const std::uint32_t sign = (b >> 16) & 0x8000u, f = b & 0x7fffffffu;
        const std::uint32_t normal = (f + 0xc8000fffu + ((f >> 13) & 1u)) >> 13;
        float t;
        std::memcpy(&t, &f, 4);
        t += 0.5f;  // below the smallest normal half: rounds to 2^-24 steps, to nearest even
        std::uint32_t u;
        std::memcpy(&u, &t, 4);
        const std::uint32_t denormal = u - 0x3f000000u;
        const std::uint32_t m = (f >> 13) & 0x3ffu;
        const std::uint32_t isDen = 0u - std::uint32_t(f < 0x38800000u), isBig = 0u - std::uint32_t(f >= 0x47800000u),
                            isNan = 0u - std::uint32_t(f > 0x7f800000u);
        const std::uint32_t special = 0x7c00u | (isNan & (m | std::uint32_t(m == 0)));
        const std::uint32_t r = (isDen & denormal) | (~isDen & ((isBig & special) | (~isBig & normal)));
        out[i] = static_cast<unsigned short>(sign | r);
    }
}

std::string writeScanlines(const std::string& path, const WriteSpec& spec, const FillLine& fill) {
    if (spec.parts.empty()) return "nothing to write";
    if (spec.compression < 0 || spec.compression > 9) return "unsupported compression";
    const bool dwa = spec.compression == 8 || spec.compression == 9;
    if (dwa && !(spec.dwaLevel >= 0 && std::isfinite(spec.dwaLevel))) return "a bad DWA compression level";
    const int width = spec.maxX - spec.minX + 1, height = spec.maxY - spec.minY + 1;
    if (width <= 0 || height <= 0) return "an empty data window";
    const int chunkLines = spec.compression == 9 ? 256 : (spec.compression >= 4 && spec.compression <= 8 && spec.compression != 5) ? 32 : spec.compression == 3 || spec.compression == 5 ? 16 : 1;
    const int chunks = (height + chunkLines - 1) / chunkLines;
    const std::size_t w = static_cast<std::size_t>(width);

    std::vector<Sorted> sorted(spec.parts.size());
    bool longNames = false;
    for (std::size_t p = 0; p < spec.parts.size(); ++p) {
        const auto& ch = spec.parts[p].channels;
        if (ch.empty()) return "a part without channels";
        Sorted& s = sorted[p];
        s.order.resize(ch.size());
        std::iota(s.order.begin(), s.order.end(), 0);
        std::stable_sort(s.order.begin(), s.order.end(), [&](int a, int b) { return ch[std::size_t(a)].name < ch[std::size_t(b)].name; });
        for (int k : s.order) {
            s.offset.push_back(s.lineBytes);
            s.half.push_back(ch[std::size_t(k)].half);
            s.lineBytes += w * (ch[std::size_t(k)].half ? 2 : 4);
            longNames = longNames || ch[std::size_t(k)].name.size() > 31;
        }
        longNames = longNames || spec.parts[p].name.size() > 31;
        if (dwa) {
            std::vector<std::string> names;
            for (int k : s.order) names.push_back(ch[std::size_t(k)].name);
            s.dwa = dwa::plan(names, s.half);
        }
    }
    const dwa::Tables tolerance = dwa::tolerances(dwa ? spec.dwaLevel : 45.0f);
    // DWAB's chunks (256 lines: a 4K frame has 9) are split across the threads themselves.
    const bool split = spec.compression == 9;

    // Header(s).
    std::string head;
    head.append("\x76\x2f\x31\x01", 4);
    put32(head, 2 | (longNames ? 0x400 : 0) | (spec.multipart ? 0x1000 : 0));
    for (std::size_t p = 0; p < spec.parts.size(); ++p) {
        const auto& ch = spec.parts[p].channels;
        std::string list;
        for (int k : sorted[p].order) {
            list += ch[std::size_t(k)].name;
            list.push_back('\0');
            put32(list, ch[std::size_t(k)].half ? 1 : 2);
            list.append(4, '\0');  // pLinear, reserved
            put32(list, 1);
            put32(list, 1);
        }
        list.push_back('\0');
        attr(head, "channels", "chlist", list);
        attr(head, "compression", "compression", std::string(1, char(spec.compression)));
        std::string box;
        put32(box, spec.minX), put32(box, spec.minY), put32(box, spec.maxX), put32(box, spec.maxY);
        attr(head, "dataWindow", "box2i", box);
        box.clear();
        put32(box, 0), put32(box, 0), put32(box, spec.displayMaxX), put32(box, spec.displayMaxY);
        attr(head, "displayWindow", "box2i", box);
        attr(head, "lineOrder", "lineOrder", std::string(1, '\0'));
        std::string v;
        putF(v, 1.0f);
        attr(head, "pixelAspectRatio", "float", v);
        v.clear();
        putF(v, 0.0f), putF(v, 0.0f);
        attr(head, "screenWindowCenter", "v2f", v);
        v.clear();
        putF(v, 1.0f);
        attr(head, "screenWindowWidth", "float", v);
        if (!spec.software.empty()) attr(head, "Software", "string", spec.software);
        if (spec.multipart || !spec.parts[p].name.empty()) attr(head, "name", "string", spec.parts[p].name);
        if (spec.multipart) {
            attr(head, "type", "string", "scanlineimage");
            v.clear();
            put32(v, chunks);
            attr(head, "chunkCount", "int", v);
        }
        head.push_back('\0');
    }
    if (spec.multipart) head.push_back('\0');

    std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(std::fopen(path.c_str(), "wb"), std::fclose);
    if (!file) return "cannot create the file";
    std::FILE* f = file.get();
    const std::size_t tableAt = head.size();
    const std::size_t totalChunks = std::size_t(chunks) * spec.parts.size();
    std::vector<unsigned char> table(8 * totalChunks);
    if (std::fwrite(head.data(), 1, head.size(), f) != head.size() || std::fwrite(table.data(), 1, table.size(), f) != table.size())
        return "cannot write the file";
    std::uint64_t at = tableAt + table.size();

    // Work items: kItemLines lines (whole chunks) of one part, compressed in parallel; a thread of
    // its own writes them in order as they finish (the file write overlaps the compression).
    const int chunksPerItem = std::max(1, kItemLines / chunkLines);
    const int itemsPerPart = (chunks + chunksPerItem - 1) / chunksPerItem;
    const int items = itemsPerPart * int(spec.parts.size());
    const int headBytes = spec.multipart ? 12 : 8;
    struct Slot {
        std::vector<unsigned char> out;    // its chunks, headers included
        std::vector<std::uint32_t> sizes;  // per chunk
        bool ready = false;
    };
    std::vector<Slot> slots(static_cast<std::size_t>(items));
    std::mutex m;
    std::condition_variable cv;
    bool abort = false, failed = false;
    std::thread writer([&] {
        for (int k = 0; k < items; ++k) {
            Slot& slot = slots[std::size_t(k)];
            {
                std::unique_lock<std::mutex> lock(m);
                cv.wait(lock, [&] { return slot.ready || abort; });
                if (abort) return;
            }
            const int part = k / itemsPerPart, c0 = (k % itemsPerPart) * chunksPerItem;
            for (std::size_t j = 0; j < slot.sizes.size(); ++j) {
                put64(table.data() + 8 * (std::size_t(part) * std::size_t(chunks) + std::size_t(c0) + j), at);
                at += slot.sizes[j];
            }
            if (std::fwrite(slot.out.data(), 1, slot.out.size(), f) != slot.out.size()) {
                std::lock_guard<std::mutex> lock(m);
                failed = true;
                return;
            }
            std::vector<unsigned char>().swap(slot.out);
        }
    });
    try {
        render::detail::parallelFor(items, [&](int k) {
            const int item = k, part = item / itemsPerPart, c0 = (item % itemsPerPart) * chunksPerItem;
            const int c1 = std::min(chunks, c0 + chunksPerItem);
            const Sorted& s = sorted[std::size_t(part)];
            const auto& ch = spec.parts[std::size_t(part)].channels;
            const std::size_t nch = ch.size();
            thread_local std::vector<float> rowsBuf;
            thread_local std::vector<float*> rows;
            thread_local std::vector<unsigned char> rawMine, tmp;
            std::vector<unsigned char> rawLocal;  // DWAB: held across dwaEncode's own parallel loops
            std::vector<unsigned char>& raw = split ? rawLocal : rawMine;
            rowsBuf.resize(nch * w);
            rows.resize(nch);
            for (std::size_t i = 0; i < nch; ++i) rows[i] = rowsBuf.data() + i * w;
            std::vector<unsigned char>& out = slots[std::size_t(k)].out;
            std::vector<std::uint32_t>& sz = slots[std::size_t(k)].sizes;
            out.clear();
            sz.clear();
            thread_local std::unique_ptr<libdeflate_compressor, void (*)(libdeflate_compressor*)> z(nullptr, libdeflate_free_compressor);
            for (int c = c0; c < c1; ++c) {
                const int y0 = spec.minY + c * chunkLines, lines = std::min(chunkLines, spec.maxY + 1 - y0);
                const std::size_t rawSize = std::size_t(lines) * s.lineBytes;
                raw.resize(rawSize);
                auto fillLines = [&](int l0, int l1, float* const* r) {
                    for (int l = l0; l < l1; ++l) {
                        fill(part, y0 + l, r);
                        unsigned char* line = raw.data() + std::size_t(l) * s.lineBytes;
                        for (std::size_t j = 0; j < nch; ++j) {
                            const int ci = s.order[j];
                            if (ch[std::size_t(ci)].half)
                                floatToHalfExr(r[std::size_t(ci)], reinterpret_cast<unsigned short*>(line + s.offset[j]), w);
                            else
                                std::memcpy(line + s.offset[j], r[std::size_t(ci)], 4 * w);
                        }
                    }
                };
                if (split) {  // bands of the chunk's lines, each with rows of its own
                    constexpr int kBand = 16;
                    render::detail::parallelFor((lines + kBand - 1) / kBand, [&](int band) {
                        std::vector<float> buf(nch * w);
                        std::vector<float*> r(nch);
                        for (std::size_t i = 0; i < nch; ++i) r[i] = buf.data() + i * w;
                        fillLines(band * kBand, std::min(lines, (band + 1) * kBand), r.data());
                    });
                } else {
                    fillLines(0, lines, rows.data());
                }
                const std::size_t start = out.size();
                out.resize(start + std::size_t(headBytes));
                unsigned char* h = out.data() + start;
                std::size_t n = 0;
                if (spec.compression == 4 || spec.compression == 6 || spec.compression == 7 || dwa) {
                    thread_local std::vector<unsigned char> packedMine;
                    std::vector<unsigned char> packedLocal;
                    std::vector<unsigned char>& packed = split ? packedLocal : packedMine;
                    if (dwa) {
                        dwaEncode(raw.data(), lines, w, s, tolerance, packed, split);
                    } else if (spec.compression == 4) {
                        pizEncode(raw.data(), lines, w, s.half, s.lineBytes, packed);
                    } else {
                        b44Encode(raw.data(), lines, w, s, spec.compression == 7, packed);
                    }
                    if (packed.size() < rawSize) {
                        out.resize(start + std::size_t(headBytes) + packed.size());
                        std::memcpy(out.data() + start + std::size_t(headBytes), packed.data(), packed.size());
                        n = packed.size();
                    }
                } else if (spec.compression == 5) {
                    pxr24Planes(raw.data(), lines, w, s, tmp);
                    if (!z) z.reset(libdeflate_alloc_compressor(kZipLevel));
                    if (!z) throw std::bad_alloc();
                    out.resize(start + std::size_t(headBytes) + libdeflate_zlib_compress_bound(z.get(), tmp.size()));
                    n = libdeflate_zlib_compress(z.get(), tmp.data(), tmp.size(), out.data() + start + std::size_t(headBytes),
                                                 out.size() - start - std::size_t(headBytes));
                } else if (spec.compression != 0) {
                    // OpenEXR's byte reorder (even bytes, then odd ones) and predictor.
                    tmp.resize(rawSize);
                    const std::size_t half = (rawSize + 1) / 2;
                    const unsigned char* r = raw.data();
                    unsigned char* t = tmp.data();
                    for (std::size_t i = 0; i < half; ++i) t[i] = r[2 * i];
                    for (std::size_t i = half; i < rawSize; ++i) t[i] = r[2 * (i - half) + 1];
                    for (std::size_t i = rawSize - 1; i > 0; --i) t[i] = static_cast<unsigned char>(t[i] - t[i - 1] + 384u);
                    if (spec.compression == 1) {
                        out.resize(start + std::size_t(headBytes) + rawSize + rawSize / 127 + 2);
                        n = rleEncode(tmp.data(), rawSize, out.data() + start + std::size_t(headBytes));
                    } else {
                        if (!z) z.reset(libdeflate_alloc_compressor(kZipLevel));
                        if (!z) throw std::bad_alloc();
                        out.resize(start + std::size_t(headBytes) + libdeflate_zlib_compress_bound(z.get(), rawSize));
                        n = libdeflate_zlib_compress(z.get(), tmp.data(), rawSize, out.data() + start + std::size_t(headBytes),
                                                     out.size() - start - std::size_t(headBytes));
                    }
                }
                if (n == 0 || n >= rawSize) {  // stored as it is (NONE, or compression didn't help)
                    out.resize(start + std::size_t(headBytes) + rawSize);
                    std::memcpy(out.data() + start + std::size_t(headBytes), raw.data(), rawSize);
                    n = rawSize;
                } else {
                    out.resize(start + std::size_t(headBytes) + n);
                }
                h = out.data() + start;
                unsigned char* hp = h;
                const std::int32_t words[3] = {part, y0, static_cast<std::int32_t>(n)};
                for (int i = spec.multipart ? 0 : 1; i < 3; ++i, hp += 4)
                    for (int q = 0; q < 4; ++q) hp[q] = static_cast<unsigned char>((static_cast<std::uint32_t>(words[i]) >> (8 * q)) & 0xff);
                sz.push_back(static_cast<std::uint32_t>(headBytes + n));
            }
            {
                std::lock_guard<std::mutex> lock(m);
                slots[std::size_t(k)].ready = true;
            }
            cv.notify_all();
        });
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(m);
            abort = true;
        }
        cv.notify_all();
        writer.join();
        throw;
    }
    writer.join();
    if (failed) return "cannot write the file";
    if (std::fseek(f, static_cast<long>(tableAt), SEEK_SET) != 0 || std::fwrite(table.data(), 1, table.size(), f) != table.size())
        return "cannot write the file";
    if (std::fclose(file.release()) != 0) return "cannot write the file";
    return {};
}

}  // namespace tc::io::exr
