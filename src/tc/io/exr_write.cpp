#include "tc/io/exr_write.h"

#include <libdeflate.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <memory>
#include <new>
#include <numeric>

#include "tc/render/parallel.h"

namespace tc::io::exr {

namespace {

// libdeflate's level for zip chunks: files no larger than OpenEXR's (zlib's default level 6) in the
// cases measured; level 4 was up to 4% larger on half data for ~10% less time.
constexpr int kZipLevel = 6;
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

struct Sorted {  // a part's channels in file (name) order
    std::vector<int> order;            // caller index of file channel k
    std::vector<std::size_t> offset;   // bytes into a scanline, per file channel
    std::size_t lineBytes = 0;
};

}  // namespace

int compressionId(const std::string& name) {
    std::string n = name;
    for (char& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (n == "none") return 0;
    if (n == "rle") return 1;
    if (n == "zips") return 2;
    if (n == "zip") return 3;
    return -1;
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
    if (spec.compression < 0 || spec.compression > 3) return "unsupported compression";
    const int width = spec.maxX - spec.minX + 1, height = spec.maxY - spec.minY + 1;
    if (width <= 0 || height <= 0) return "an empty data window";
    const int chunkLines = spec.compression == 3 ? 16 : 1;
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
            s.lineBytes += w * (ch[std::size_t(k)].half ? 2 : 4);
            longNames = longNames || ch[std::size_t(k)].name.size() > 31;
        }
        longNames = longNames || spec.parts[p].name.size() > 31;
    }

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
            thread_local std::vector<unsigned char> raw, tmp;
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
                for (int l = 0; l < lines; ++l) {
                    fill(part, y0 + l, rows.data());
                    unsigned char* line = raw.data() + std::size_t(l) * s.lineBytes;
                    for (std::size_t j = 0; j < nch; ++j) {
                        const int ci = s.order[j];
                        if (ch[std::size_t(ci)].half)
                            floatToHalfExr(rows[std::size_t(ci)], reinterpret_cast<unsigned short*>(line + s.offset[j]), w);
                        else
                            std::memcpy(line + s.offset[j], rows[std::size_t(ci)], 4 * w);
                    }
                }
                const std::size_t start = out.size();
                out.resize(start + std::size_t(headBytes));
                unsigned char* h = out.data() + start;
                std::size_t n = 0;
                if (spec.compression != 0) {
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
