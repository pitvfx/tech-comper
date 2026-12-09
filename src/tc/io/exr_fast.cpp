#include "tc/io/exr_fast.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>

namespace tc::io::exr {

static_assert(std::endian::native == std::endian::little, "EXR data is little-endian; this decoder copies it as it is");

namespace {

constexpr int kMagic = 20000630;
constexpr int kTiledFlag = 0x200, kNonImageFlag = 0x800, kMultipartFlag = 0x1000;

int linesFor(int compression) {
    switch (compression) {
    case 0: case 1: case 2: return 1;      // NONE, RLE, ZIPS
    case 3: case 5: return 16;             // ZIP, PXR24
    case 4: case 6: case 7: case 8: return 32;  // PIZ, B44, B44A, DWAA
    case 9: return 256;                    // DWAB
    default: return 0;
    }
}

// A header's attributes, as far as this decoder needs them.
struct PartHeader {
    bool hasChannels = false, hasWindow = false, ok = true;
    std::vector<std::pair<std::string, int>> channels;  // name, pixel type (0 uint, 1 half, 2 float)
    bool subsampled = false;
    int compression = -1;
    int minX = 0, minY = 0, maxX = -1, maxY = -1;
    std::string type;  // multi-part: "scanlineimage", "tiledimage", "deepscanline", "deeptile"
    long long chunkCount = -1;
};

struct Reader {
    std::FILE* f;
    bool fail = false;
    bool bytes(void* p, std::size_t n) {
        if (fail || std::fread(p, 1, n, f) != n) fail = true;
        return !fail;
    }
    std::int32_t i32() {
        std::int32_t v = 0;
        bytes(&v, 4);
        return v;
    }
    // A null-terminated string of at most 255 characters.
    std::string str() {
        std::string s;
        for (int c; !fail;) {
            c = std::fgetc(f);
            if (c == EOF) fail = true;
            else if (c == 0) break;
            else if (s.size() > 255) fail = true;
            else s.push_back(char(c));
        }
        return s;
    }
};

std::int32_t le32(const unsigned char* p) {
    std::int32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// Reads one header's attributes up to its terminating null byte. Returns false at the empty
// header that ends a multi-part file's list (`end`), or on errors (r.fail).
bool readHeader(Reader& r, PartHeader& h, bool& end) {
    end = false;
    for (int n = 0;; ++n) {
        const std::string name = r.str();
        if (r.fail) return false;
        if (name.empty()) {
            end = n == 0;
            return !end;
        }
        const std::string type = r.str();
        const std::int32_t size = r.i32();
        if (r.fail || size < 0 || size > (64 << 20)) return r.fail = true, false;
        std::vector<unsigned char> v(static_cast<std::size_t>(size));
        if (!r.bytes(v.data(), v.size())) return false;
        if (name == "channels" && type == "chlist") {
            h.hasChannels = true;
            std::size_t at = 0;
            while (at < v.size() && v[at] != 0) {
                const auto* z = static_cast<const unsigned char*>(std::memchr(v.data() + at, 0, v.size() - at));
                if (!z) return r.fail = true, false;
                std::string cn(reinterpret_cast<const char*>(v.data() + at), reinterpret_cast<const char*>(z));
                at = std::size_t(z - v.data()) + 1;
                if (v.size() - at < 16) return r.fail = true, false;
                const int pt = le32(&v[at]), xs = le32(&v[at + 8]), ys = le32(&v[at + 12]);
                at += 16;
                if (xs != 1 || ys != 1) h.subsampled = true;
                h.channels.emplace_back(std::move(cn), pt);
            }
        } else if (name == "compression" && type == "compression" && size == 1) {
            h.compression = v[0];
        } else if (name == "dataWindow" && type == "box2i" && size == 16) {
            h.hasWindow = true;
            h.minX = le32(&v[0]), h.minY = le32(&v[4]), h.maxX = le32(&v[8]), h.maxY = le32(&v[12]);
        } else if (name == "type" && type == "string") {
            h.type.assign(v.begin(), v.end());
        } else if (name == "chunkCount" && type == "int" && size == 4) {
            h.chunkCount = le32(v.data());
        }
    }
}

// TC_INFLATE=zlib inflates through zlib (A/B).
bool useLibdeflate() {
    static const bool on = [] {
        const char* v = std::getenv("TC_INFLATE");
        return !(v && std::string(v) == "zlib");
    }();
    return on;
}

// OpenEXR's RLE: a negative count -n is n literal bytes, a count n >= 0 is n + 1 copies of the next.
bool rleDecode(const unsigned char* in, std::size_t inLen, unsigned char* out, std::size_t outLen) {
    std::size_t o = 0;
    for (std::size_t i = 0; i < inLen;) {
        const int c = static_cast<signed char>(in[i++]);
        if (c < 0) {
            const std::size_t n = std::size_t(-c);
            if (i + n > inLen || o + n > outLen) return false;
            std::memcpy(out + o, in + i, n);
            i += n, o += n;
        } else {
            const std::size_t n = std::size_t(c) + 1;
            if (i >= inLen || o + n > outLen) return false;
            std::memset(out + o, in[i++], n);
            o += n;
        }
    }
    return o == outLen;
}

std::array<float, 65536> makeHalfTable() {
    std::array<float, 65536> t{};
    for (std::uint32_t h = 0; h < 65536; ++h) {
        const std::uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1f, mant = h & 0x3ff;
        std::uint32_t bits;
        if (exp == 0) {
            if (mant == 0) {
                bits = sign;
            } else {  // denormal: normalise
                int e = -1;
                std::uint32_t m = mant;
                do {
                    ++e;
                    m <<= 1;
                } while ((m & 0x400u) == 0);
                bits = sign | ((127 - 15 - std::uint32_t(e)) << 23) | ((m & 0x3ffu) << 13);
            }
        } else if (exp == 31) {
            bits = sign | 0x7f800000u | (mant << 13);  // inf, NaN with its payload
        } else {
            bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
        }
        std::memcpy(&t[h], &bits, 4);
    }
    return t;
}


// ---- PIZ (OpenEXR's format: a value table, Huffman coding, a Haar-like wavelet; lossless) ----
// The data of a chunk is 16-bit words: each channel's lines one after another (a float sample is
// two words, its little-endian halves, transformed as two interleaved planes). Decoding: the
// Huffman codes give the transformed words, the wavelet is undone per channel and word plane, a
// table maps the words back to the values that occur (the encoder had numbered them densely), and
// the words are rearranged into scanlines.

constexpr int kHufEncSize = (1 << 16) + 1;  // symbols, the last one the run-length code at most
constexpr int kHufDecBits = 14;
constexpr int kHufDecSize = 1 << kHufDecBits;
constexpr int kHufFastBits = 12;
constexpr int kHufFastSize = 1 << kHufFastBits;
constexpr int kShortZeroRun = 59, kLongZeroRun = 63, kShortestLongRun = 2 + kLongZeroRun - kShortZeroRun;

struct BitReader {  // MSB first, as OpenEXR's getBits / getChar; bytes past the end read as 0
    const unsigned char* p;
    const unsigned char* end;
    std::uint64_t c = 0;
    int lc = 0;
    void getChar() {
        c = (c << 8) | (p < end ? *p : 0u);
        ++p;
        lc += 8;
    }
    std::uint64_t bits(int n) {
        while (lc < n) getChar();
        lc -= n;
        return (c >> lc) & ((std::uint64_t(1) << n) - 1);
    }
};

// The code table: per symbol (length | code << 6), canonical as OpenEXR's hufCanonicalCodeTable.
bool hufUnpackEncTable(const unsigned char*& ptr, std::size_t ni, int im, int iM, std::uint64_t* hcode) {
    const unsigned char* start = ptr;
    BitReader r{ptr, ptr + ni};
    for (int i = im; i <= iM; ++i) hcode[i] = 0;
    for (; im <= iM; ++im) {
        if (std::size_t(r.p - start) >= ni) return false;
        const std::uint64_t l = hcode[im] = r.bits(6);
        if (l == std::uint64_t(kLongZeroRun)) {
            if (std::size_t(r.p - start) > ni) return false;
            int run = int(r.bits(8)) + kShortestLongRun;
            if (im + run > iM + 1) return false;
            while (run--) hcode[im++] = 0;
            --im;
        } else if (l >= std::uint64_t(kShortZeroRun)) {
            int run = int(l) - kShortZeroRun + 2;
            if (im + run > iM + 1) return false;
            while (run--) hcode[im++] = 0;
            --im;
        }
    }
    ptr = r.p;
    return true;
}

void hufCanonicalCodeTable(std::uint64_t* hcode, int im, int iM) {
    std::uint64_t n[59] = {};
    for (int i = im; i <= iM; ++i) n[hcode[i]] += 1;  // lengths are < 59 here
    std::uint64_t c = 0;
    for (int i = 58; i > 0; --i) {
        const std::uint64_t nc = (c + n[i]) >> 1;
        n[i] = c;
        c = nc;
    }
    for (int i = im; i <= iM; ++i) {
        const int l = int(hcode[i]);
        if (l > 0) hcode[i] = std::uint64_t(l) | (n[l]++ << 6);
    }
}

struct HufDec {
    std::uint32_t lit = 0;  // short code: the symbol; long codes: how many start with these 14 bits
    std::uint8_t len = 0;   // short code length, 0 for none / long codes
};

struct HufTables {
    std::vector<std::uint64_t> hcode = std::vector<std::uint64_t>(kHufEncSize);
    std::vector<HufDec> dec = std::vector<HufDec>(kHufDecSize);
    // Long codes by length: canonical codes of one length are consecutive, in symbol order.
    struct LongLength {
        int length;
        std::uint64_t first, count;  // codes first .. first + count - 1
        std::uint32_t at;            // their symbols start at longSyms[at]
    };
    std::vector<LongLength> longLengths;  // shortest first
    std::vector<std::uint32_t> longSyms;
    // Codes of up to kHufFastBits bits by their first kHufFastBits bits: symbol | length << 24
    // (16 KB: stays in L1, where the 14-bit table didn't); 0: look in dec.
    std::vector<std::uint32_t> fast = std::vector<std::uint32_t>(kHufFastSize);
};

bool hufBuildDecTable(HufTables& t, int im, int iM) {
    std::fill(t.dec.begin(), t.dec.end(), HufDec{});
    // Long codes (> 14 bits) are counted per 14-bit prefix (a prefix without any is an invalid code).
    for (int i = im; i <= iM; ++i) {
        const std::uint64_t c = t.hcode[i] >> 6;
        const int l = int(t.hcode[i] & 63);
        if (c >> l) return false;
        if (l > kHufDecBits) {
            HufDec& d = t.dec[std::size_t(c >> (l - kHufDecBits))];
            if (d.len) return false;
            ++d.lit;
        } else if (l) {
            HufDec* d = &t.dec[std::size_t(c << (kHufDecBits - l))];
            for (std::uint64_t k = std::uint64_t(1) << (kHufDecBits - l); k > 0; --k, ++d) {
                if (d->len || d->lit) return false;
                d->len = std::uint8_t(l);
                d->lit = std::uint32_t(i);
            }
        }
    }
    t.longLengths.clear();
    std::uint32_t count[59] = {}, at[59];
    for (int i = im; i <= iM; ++i) ++count[t.hcode[i] & 63];
    std::uint32_t total = 0;
    for (int l = kHufDecBits + 1; l <= 58; ++l) {
        at[l] = total;
        if (count[l]) t.longLengths.push_back({l, 0, 0, total});
        total += count[l];
    }
    t.longSyms.resize(total);
    for (int i = im; i <= iM; ++i) {  // symbol order = code order within a length
        const int l = int(t.hcode[i] & 63);
        if (l > kHufDecBits) t.longSyms[at[l]++] = std::uint32_t(i);
    }
    for (HufTables::LongLength& ll : t.longLengths) {
        ll.count = count[ll.length];
        ll.first = t.hcode[t.longSyms[ll.at]] >> 6;
        for (std::uint64_t k = 0; k < ll.count; ++k)  // not canonical: refuse
            if ((t.hcode[t.longSyms[ll.at + k]] >> 6) != ll.first + k) return false;
    }
    for (int i = 0; i < kHufFastSize; ++i) {
        const HufDec& d = t.dec[std::size_t(i) << (kHufDecBits - kHufFastBits)];
        t.fast[std::size_t(i)] = d.len && d.len <= kHufFastBits ? d.lit | std::uint32_t(d.len) << 24 : 0;
    }
    return true;
}

// The same decoding as OpenEXR's hufDecode (its codes, run-length rule and end) through a 64-bit
// bit buffer, MSB first, filled 8 bytes at a time (bytes past the data read as 0).
// Stops once `want` (<= no) words are out (true then; a run may write past them).
bool hufDecodeFast(const HufTables& t, const unsigned char* in, const unsigned char* inEnd, std::int64_t nBits, int rlc,
                   std::uint16_t* out, std::size_t no, std::size_t want) {
    std::uint16_t* const ob = out;
    std::uint16_t* const oe = out + no;
    const unsigned char* p = in;
    std::uint64_t buf = 0;  // the next bits, left-aligned
    int nb = 0;             // valid bits in buf
    std::int64_t used = 0;  // bits consumed
    auto refill = [&] {
        if (inEnd - p >= 8) {
            std::uint64_t v;
            std::memcpy(&v, p, 8);
            v = __builtin_bswap64(v);
            buf |= v >> nb;
            p += (63 - nb) >> 3;
            nb |= 56;
        } else {
            while (nb <= 56) {
                buf |= std::uint64_t(p < inEnd ? *p : 0u) << (56 - nb);
                ++p;
                nb += 8;
            }
        }
    };
    const std::uint32_t* fast = t.fast.data();
    std::uint16_t* const stop = out + want;
    while (used < nBits && out < stop) {
        if (nb < 32) refill();
        const std::uint32_t e = fast[buf >> (64 - kHufFastBits)];
        std::uint32_t sym;
        if (e) {
            const int len = int(e >> 24);
            buf <<= len;
            nb -= len;
            used += len;
            sym = e & 0xffffff;
        } else if (const HufDec& d = t.dec[std::size_t(buf >> (64 - kHufDecBits))]; d.len) {  // 13-14 bits
            buf <<= d.len;
            nb -= d.len;
            used += d.len;
            sym = d.lit;
        } else {  // a long code (> 14 bits), or none
            if (!d.lit) return false;
            if (nb < 56) refill();
            bool found = false;
            for (const HufTables::LongLength& ll : t.longLengths) {
                if (ll.length > nb) break;
                const std::uint64_t v = (buf >> (64 - ll.length)) - ll.first;
                if (v < ll.count) {
                    sym = t.longSyms[ll.at + v];
                    buf <<= ll.length;
                    nb -= ll.length;
                    used += ll.length;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        if (int(sym) == rlc) {
            if (nb < 8) refill();
            unsigned cs = unsigned(buf >> 56);
            buf <<= 8;
            nb -= 8;
            used += 8;
            if (out + cs > oe || out - 1 < ob) return false;
            const std::uint16_t v = out[-1];
            while (cs-- > 0) *out++ = v;
        } else {
            if (out >= oe) return false;
            *out++ = std::uint16_t(sym);
        }
    }
    return want < no ? out >= stop : out == oe;
}

std::uint32_t le32u(const unsigned char* p) {
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

// The first `want` of nRaw words (OpenEXR's hufUncompress when want == nRaw).
bool hufUncompress(const unsigned char* in, std::size_t n, std::uint16_t* raw, std::size_t nRaw, std::size_t want) {
    if (n == 0) return nRaw == 0;
    if (n < 20) return false;
    const std::uint32_t im = le32u(in), iM = le32u(in + 4), nBits = le32u(in + 12);
    if (im >= std::uint32_t(kHufEncSize) || iM >= std::uint32_t(kHufEncSize)) return false;
    thread_local HufTables t;
    const unsigned char* ptr = in + 20;
    if (!hufUnpackEncTable(ptr, n - 20, int(im), int(iM), t.hcode.data())) return false;
    if (ptr > in + n || std::uint64_t(nBits) > 8 * std::uint64_t(in + n - ptr)) return false;
    hufCanonicalCodeTable(t.hcode.data(), int(im), int(iM));
    if (!hufBuildDecTable(t, int(im), int(iM))) return false;
    return hufDecodeFast(t, ptr, in + n, std::int64_t(nBits), int(iM), raw, nRaw, want);
}

inline void wdec14(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const short ls = short(l), hs = short(h);
    const int hi = hs;
    const int ai = ls + (hi & 1) + (hi >> 1);
    const short as = short(ai), bs = short(ai - hi);
    a = std::uint16_t(as);
    b = std::uint16_t(bs);
}

inline void wdec16(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const int m = l, d = h;
    const int bb = (m - (d >> 1)) & 0xffff;
    const int aa = (d + bb - 0x8000) & 0xffff;
    b = std::uint16_t(bb);
    a = std::uint16_t(aa);
}

template <bool W14>
void wav2DecodeT(std::uint16_t* in, int nx, int ox, int ny, int oy) {
    auto dec = [](std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
        if constexpr (W14) wdec14(l, h, a, b);
        else wdec16(l, h, a, b);
    };
    const int n = nx > ny ? ny : nx;
    int p = 1;
    while (p <= n) p <<= 1;
    p >>= 1;
    int p2 = p;
    p >>= 1;
    while (p >= 1) {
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
                dec(*px, *p10, i00, i10);
                dec(*p01, *p11, i01, i11);
                dec(i00, i01, *px, *p01);
                dec(i10, i11, *p10, *p11);
            }
            if (nx & p) {  // the odd column
                std::uint16_t* p10 = px + oy1;
                dec(*px, *p10, i00, *p10);
                *px = i00;
            }
        }
        if (ny & p) {  // the odd line
            std::uint16_t* px = py;
            std::uint16_t* const ex = py + std::ptrdiff_t(ox) * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                dec(*px, *p01, i00, *p01);
                *px = i00;
            }
        }
        p2 = p;
        p >>= 1;
    }
}

void wav2Decode(std::uint16_t* in, int nx, int ox, int ny, int oy, std::uint16_t mx) {
    if (mx < (1 << 14)) wav2DecodeT<true>(in, nx, ox, ny, oy);
    else wav2DecodeT<false>(in, nx, ox, ny, oy);
}

// A PIZ chunk of `lines` scanlines into out (lines * lineBytes bytes, scanline layout). With
// `needed` (one flag per channel), only those channels are decoded and written: the Huffman decode
// stops after the last one (channels are coded one after another) and the others' bytes in out
// are left as they were.
const char* pizDecode(const unsigned char* in, std::size_t inLen, unsigned char* out, const Layout& layout, int lines,
                      const std::vector<char>* needed) {
    const std::size_t nCh = layout.channels.size();
    auto want = [&](std::size_t c) { return !needed || (*needed)[c]; };
    const std::size_t nx = std::size_t(layout.width());
    // Each channel's words in the transformed data: [start, start + nx * lines * size).
    thread_local std::vector<std::size_t> starts;
    starts.assign(nCh + 1, 0);
    std::size_t decodeWords = 0;
    for (std::size_t c = 0; c < nCh; ++c) {
        starts[c + 1] = starts[c] + nx * std::size_t(lines) * (layout.channels[c].half ? 1 : 2);
        if (want(c)) decodeWords = starts[c + 1];
    }
    const std::size_t words = starts[nCh];
    thread_local std::vector<std::uint16_t> tmp;
    tmp.resize(words);
    if (inLen < 4) return "a damaged PIZ chunk";
    const unsigned minNonZero = unsigned(in[0]) | unsigned(in[1]) << 8, maxNonZero = unsigned(in[2]) | unsigned(in[3]) << 8;
    std::size_t pos = 4;
    constexpr unsigned kBitmapSize = 65536 / 8;
    if (maxNonZero >= kBitmapSize) return "a damaged PIZ chunk";
    unsigned char bitmap[kBitmapSize] = {};
    if (minNonZero <= maxNonZero) {
        const std::size_t len = maxNonZero - minNonZero + 1;
        if (pos + len > inLen) return "a damaged PIZ chunk";
        std::memcpy(bitmap + minNonZero, in + pos, len);
        pos += len;
    }
    // The values that occur, in order: word k of the transformed data stands for lut[k].
    thread_local std::vector<std::uint16_t> lut(65536);
    int k = 0;
    for (int i = 0; i < 65536; ++i)
        if (i == 0 || (bitmap[i >> 3] & (1 << (i & 7)))) lut[std::size_t(k++)] = std::uint16_t(i);
    const std::uint16_t maxValue = std::uint16_t(k - 1);
    for (int i = k; i < 65536; ++i) lut[std::size_t(i)] = 0;
    if (pos + 4 > inLen) return "a damaged PIZ chunk";
    const std::int32_t length = std::int32_t(le32u(in + pos));
    pos += 4;
    if (length < 0 || pos + std::size_t(length) > inLen) return "a damaged PIZ chunk";
    if (!hufUncompress(in + pos, std::size_t(length), tmp.data(), words, decodeWords)) return "a damaged PIZ chunk";
    for (std::size_t c = 0; c < nCh; ++c) {
        if (!want(c)) continue;
        const int size = layout.channels[c].half ? 1 : 2;
        for (int j = 0; j < size; ++j)
            wav2Decode(tmp.data() + starts[c] + std::size_t(j), int(nx), size, lines, int(nx) * size, maxValue);
    }
    // Channel planes -> scanlines, through the table.
    const std::uint16_t* lt = lut.data();
    for (std::size_t c = 0; c < nCh; ++c) {
        if (!want(c)) continue;
        const std::size_t n = nx * (layout.channels[c].half ? 1 : 2);
        const std::uint16_t* src = tmp.data() + starts[c];
        for (int y = 0; y < lines; ++y, src += n) {
            unsigned char* dst = out + std::size_t(y) * layout.lineBytes + layout.channels[c].offset;
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint16_t v = lt[src[i]];
                std::memcpy(dst + 2 * i, &v, 2);
            }
        }
    }
    return nullptr;
}
}  // namespace

int Layout::channelIndex(const std::string& name) const {
    for (std::size_t i = 0; i < channels.size(); ++i)
        if (channels[i].name == name) return static_cast<int>(i);
    return -1;
}

void halfToFloat(const std::uint16_t* in, float* out, std::size_t n) {
    static const std::array<float, 65536> table = makeHalfTable();
    for (std::size_t i = 0; i < n; ++i) out[i] = table[in[i]];
}

std::vector<std::shared_ptr<const Layout>> readLayouts(const std::string& path) {
    std::vector<std::shared_ptr<const Layout>> result;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return result;
    Reader r{f};
    const std::int32_t magic = r.i32(), version = r.i32();
    if (r.fail || magic != kMagic || (version & 0xff) != 2 || (version & kNonImageFlag && !(version & kMultipartFlag))) {
        std::fclose(f);
        return result;
    }
    const bool multipart = (version & kMultipartFlag) != 0, tiled = (version & kTiledFlag) != 0;
    std::vector<PartHeader> headers;
    for (;;) {
        PartHeader h;
        bool end = false;
        const bool got = readHeader(r, h, end);
        if (r.fail) break;
        if (end) break;
        if (got) headers.push_back(std::move(h));
        if (!multipart) break;
    }
    if (r.fail || headers.empty()) {
        std::fclose(f);
        return result;
    }
    // The offset tables, in part order, right after the headers.
    for (std::size_t p = 0; p < headers.size(); ++p) {
        const PartHeader& h = headers[p];
        const int lines = linesFor(h.compression);
        long long chunks = h.chunkCount;
        const bool scanline = multipart ? h.type == "scanlineimage" : !tiled;
        if (chunks < 0) chunks = scanline && lines > 0 && h.hasWindow ? (h.maxY - h.minY + lines) / lines : -1;
        if (chunks < 0 || chunks > (1 << 24)) {  // can't find the next tables: stop here
            r.fail = true;
            break;
        }
        std::vector<std::uint64_t> offsets(static_cast<std::size_t>(chunks));
        if (!r.bytes(offsets.data(), offsets.size() * 8)) break;
        bool ok = scanline && h.hasChannels && h.hasWindow && !h.subsampled && h.compression >= 0 && h.compression <= 4 &&
                  h.maxX >= h.minX && h.maxY >= h.minY && chunks == (h.maxY - h.minY + lines) / lines;
        auto layout = std::make_shared<Layout>();
        if (ok) {
            layout->compression = h.compression;
            layout->linesPerChunk = lines;
            layout->minX = h.minX, layout->minY = h.minY, layout->maxX = h.maxX, layout->maxY = h.maxY;
            layout->multipart = multipart;
            layout->part = static_cast<int>(p);
            const std::size_t w = std::size_t(layout->width());
            for (const auto& [name, type] : h.channels) {
                if (type != 1 && type != 2) ok = false;  // uint: OIIO's conversion
                layout->channels.push_back({name, type == 1, layout->lineBytes});
                layout->lineBytes += w * (type == 1 ? 2 : 4);
            }
            layout->offsets = std::move(offsets);
            if (layout->lineBytes == 0 || layout->lineBytes > (std::size_t(1) << 30)) ok = false;
        }
        result.push_back(ok ? std::shared_ptr<const Layout>(std::move(layout)) : nullptr);
    }
    std::fclose(f);
    if (r.fail) result.assign(result.size(), nullptr);
    return result;
}

std::string detail::readChunk(std::FILE* f, const Layout& layout, int i, std::vector<unsigned char>& out,
                              const std::vector<char>* needed, bool& split) {
    split = false;
    thread_local std::vector<unsigned char> packed;
    if (i < 0 || std::size_t(i) >= layout.offsets.size()) return "chunk out of range";
    const std::uint64_t at = layout.offsets[std::size_t(i)];
    if (at == 0 || at > std::uint64_t(std::numeric_limits<long long>::max())) return "the file is incomplete (a chunk is missing)";
#if defined(_WIN32)
    if (_fseeki64(f, static_cast<long long>(at), SEEK_SET) != 0) return "cannot seek to a chunk";
#else
    if (fseeko(f, static_cast<off_t>(at), SEEK_SET) != 0) return "cannot seek to a chunk";
#endif
    unsigned char head[12];
    const std::size_t headSize = layout.multipart ? 12 : 8;
    if (std::fread(head, 1, headSize, f) != headSize) return "cannot read a chunk";
    const unsigned char* hp = head;
    if (layout.multipart) {
        if (le32(hp) != layout.part) return "a chunk of another part";
        hp += 4;
    }
    const int y = le32(hp), size = le32(hp + 4);
    const int first = layout.minY + i * layout.linesPerChunk;
    if (y != first) return "a chunk at the wrong scanline";
    const int lines = std::min(layout.linesPerChunk, layout.maxY + 1 - first);
    const std::size_t expect = std::size_t(lines) * layout.lineBytes;
    if (size <= 0 || std::size_t(size) > expect + expect / 2 + 1024) return "a chunk of a wrong size";
    out.resize(expect);
    if (std::size_t(size) == expect) {  // stored as it is (compression didn't help, or NONE)
        if (std::fread(out.data(), 1, expect, f) != expect) return "cannot read a chunk";
        return {};
    }
    if (layout.compression == 0) return "a chunk of a wrong size";
    packed.resize(std::size_t(size));
    if (std::fread(packed.data(), 1, packed.size(), f) != packed.size()) return "cannot read a chunk";
    if (layout.compression == 4) {
        if (const char* err = pizDecode(packed.data(), packed.size(), out.data(), layout, lines, needed)) return err;
        return {};
    }
    // Inflated as they are: the caller undoes OpenEXR's predictor and byte reorder line by line
    // (LineDecoder), so the chunk isn't written a second time.
    if (layout.compression == 1) {
        if (!rleDecode(packed.data(), packed.size(), out.data(), expect)) return "a damaged RLE chunk";
    } else if (useLibdeflate()) {
        // One decompressor per thread (~32 KB), kept for the thread's life.
        thread_local std::unique_ptr<libdeflate_decompressor, void (*)(libdeflate_decompressor*)> d(
            libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
        if (!d) return "out of memory";
        std::size_t len = 0;
        if (libdeflate_zlib_decompress(d.get(), packed.data(), packed.size(), out.data(), expect, &len) !=
                LIBDEFLATE_SUCCESS ||
            len != expect)
            return "a damaged zip chunk";
    } else {
        uLongf len = static_cast<uLongf>(expect);
        if (uncompress(out.data(), &len, packed.data(), static_cast<uLong>(packed.size())) != Z_OK ||
            len != expect)
            return "a damaged zip chunk";
    }
    split = true;
    return {};
}

detail::LineDecoder::LineDecoder(const unsigned char* data, std::size_t n) : t1_(data), t2_(data + (n + 1) / 2) {
    // The predictor's value just before the second half: 128 + the sum of (byte - 128) over the
    // first half, mod 256 (so that the first byte comes out as itself: 128 + t[0] - 128).
    unsigned sum = 0;
    const std::size_t h = (n + 1) / 2;
    for (std::size_t k = 0; k < h; ++k) sum += data[k] ^ 0x80u;
    p2_ = (128u + sum) & 0xff;
}

void detail::LineDecoder::next(std::size_t m, unsigned char* line) {
    // Byte b of a line is the first half's next byte (b even) or the second's (b odd), each
    // through the running predictor: v = prev + byte - 128.
    unsigned p1 = p1_, p2 = p2_;
    for (std::size_t j = 0; j < m; ++j) {
        p1 = (p1 + (t1_[j] ^ 0x80u)) & 0xff;
        p2 = (p2 + (t2_[j] ^ 0x80u)) & 0xff;
        line[2 * j] = static_cast<unsigned char>(p1);
        line[2 * j + 1] = static_cast<unsigned char>(p2);
    }
    p1_ = p1, p2_ = p2;
    t1_ += m, t2_ += m;
}

}  // namespace tc::io::exr
