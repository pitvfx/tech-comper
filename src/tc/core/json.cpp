#include "tc/core/json.h"
#include "tc/core/parse_double.h"

#include <cctype>
#include <charconv>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <system_error>

namespace tc::core {

namespace {
const std::string kEmptyString;
const Json::Array kEmptyArray;
const Json::Object kEmptyObject;
const Json kNull;
}  // namespace

const std::string& Json::asString() const { return isString() ? std::get<std::string>(v_) : kEmptyString; }
const Json::Array& Json::asArray() const { return isArray() ? std::get<Array>(v_) : kEmptyArray; }
const Json::Object& Json::asObject() const { return isObject() ? std::get<Object>(v_) : kEmptyObject; }

Json::Array& Json::asArray() {
    if (!isArray()) v_ = Array{};
    return std::get<Array>(v_);
}

Json::Object& Json::asObject() {
    if (!isObject()) v_ = Object{};
    return std::get<Object>(v_);
}

const Json& Json::operator[](std::string_view key) const {
    for (const auto& [k, v] : asObject())
        if (k == key) return v;
    return kNull;
}

Json& Json::set(std::string key, Json value) {
    Object& o = asObject();
    for (auto& [k, v] : o)
        if (k == key) return v = std::move(value);
    o.emplace_back(std::move(key), std::move(value));
    return o.back().second;
}

std::size_t Json::size() const {
    if (isArray()) return asArray().size();
    if (isObject()) return asObject().size();
    return 0;
}

// ---- writing --------------------------------------------------------------------------------

namespace {

void writeString(std::string& out, const std::string& s) {
    out += '"';
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                out += buf;
            } else {
                out += c;  // UTF-8 passes through
            }
        }
    }
    out += '"';
}

void writeNumber(std::string& out, double d) {
    if (!std::isfinite(d)) {  // JSON has no inf/NaN: null (readers give the fallback)
        out += "null";
        return;
    }
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, d);  // shortest form that round-trips
    out.append(buf, r.ptr);
}

}  // namespace

void Json::dumpTo(std::string& out, int indent, int depth) const {
    auto newline = [&](int d) {
        if (indent <= 0) return;
        out += '\n';
        out.append(static_cast<std::size_t>(indent * d), ' ');
    };
    if (isNull()) out += "null";
    else if (isBool()) out += std::get<bool>(v_) ? "true" : "false";
    else if (isNumber()) writeNumber(out, std::get<double>(v_));
    else if (isString()) writeString(out, std::get<std::string>(v_));
    else if (isArray()) {
        const Array& a = std::get<Array>(v_);
        bool flat = a.size() <= 16;
        for (const Json& e : a) flat = flat && (e.isNumber() || e.isNull() || e.isBool() || (e.isString() && e.asString().size() < 24));
        out += '[';
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (i) out += flat || indent <= 0 ? ", " : ",";
            if (!flat) newline(depth + 1);
            a[i].dumpTo(out, indent, depth + 1);
        }
        if (!flat && !a.empty()) newline(depth);
        out += ']';
    } else {
        const Object& o = std::get<Object>(v_);
        out += '{';
        for (std::size_t i = 0; i < o.size(); ++i) {
            if (i) out += indent <= 0 ? ", " : ",";
            newline(depth + 1);
            writeString(out, o[i].first);
            out += ": ";
            o[i].second.dumpTo(out, indent, depth + 1);
        }
        if (!o.empty()) newline(depth);
        out += '}';
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dumpTo(out, indent, 0);
    return out;
}

// ---- reading --------------------------------------------------------------------------------

namespace {

struct ParseFailure {
    std::string message;
};

class Reader {
public:
    explicit Reader(std::string_view s) : s_(s) {}

    Json document() {
        Json v = value(0);
        skip();
        if (i_ < s_.size()) fail("unexpected text after the end");
        return v;
    }

    std::string where() const {
        int line = 1, col = 1;
        for (std::size_t k = 0; k < i_ && k < s_.size(); ++k) {
            if (s_[k] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        return std::to_string(line) + ":" + std::to_string(col);
    }

private:
    [[noreturn]] void fail(const std::string& msg) { throw ParseFailure{msg}; }

    void skip() {
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++i_;
            else break;
        }
    }

    bool consume(std::string_view word) {
        if (s_.substr(i_, word.size()) != word) return false;
        i_ += word.size();
        return true;
    }

    Json value(int depth) {
        if (depth > 200) fail("nested too deeply");
        skip();
        if (i_ >= s_.size()) fail("unexpected end of the file");
        const char c = s_[i_];
        if (c == '{') return object(depth);
        if (c == '[') return array(depth);
        if (c == '"') return Json(string());
        if (consume("true")) return Json(true);
        if (consume("false")) return Json(false);
        if (consume("null")) return Json();
        if (c == '-' || (c >= '0' && c <= '9')) return Json(number());
        fail(std::string("unexpected '") + c + "'");
    }

    Json object(int depth) {
        ++i_;  // {
        Json o = Json::object();
        skip();
        if (i_ < s_.size() && s_[i_] == '}') {
            ++i_;
            return o;
        }
        for (;;) {
            skip();
            if (i_ >= s_.size() || s_[i_] != '"') fail("expected a member name in quotes");
            std::string key = string();
            skip();
            if (i_ >= s_.size() || s_[i_] != ':') fail("expected ':' after a member name");
            ++i_;
            o.asObject().emplace_back(std::move(key), value(depth + 1));
            skip();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == '}') {
                ++i_;
                return o;
            }
            fail(i_ >= s_.size() ? "unexpected end of the file" : "expected ',' or '}'");
        }
    }

    Json array(int depth) {
        ++i_;  // [
        Json a = Json::array();
        skip();
        if (i_ < s_.size() && s_[i_] == ']') {
            ++i_;
            return a;
        }
        for (;;) {
            a.push(value(depth + 1));
            skip();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == ']') {
                ++i_;
                return a;
            }
            fail(i_ >= s_.size() ? "unexpected end of the file" : "expected ',' or ']'");
        }
    }

    double number() {
        const std::size_t start = i_;
        if (s_[i_] == '-') ++i_;
        while (i_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[i_])) || s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E' ||
                                  s_[i_] == '+' || s_[i_] == '-'))
            ++i_;
        double d = 0.0;
        const auto r = tc::core::parseDouble(s_.data() + start, s_.data() + i_, d);
        if (r.ec != std::errc() || r.ptr != s_.data() + i_) {
            i_ = start;
            fail("invalid number");
        }
        return d;
    }

    static void appendUtf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) {
            out += char(0xC0 | (cp >> 6));
            out += char(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += char(0xE0 | (cp >> 12));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        } else {
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
    }

    std::uint32_t hex4() {
        if (i_ + 4 > s_.size()) fail("bad \\u escape");
        std::uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const char h = s_[i_++];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= std::uint32_t(h - '0');
            else if (h >= 'a' && h <= 'f') v |= std::uint32_t(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') v |= std::uint32_t(h - 'A' + 10);
            else fail("bad \\u escape");
        }
        return v;
    }

    std::string string() {
        ++i_;  // "
        std::string out;
        for (;;) {
            if (i_ >= s_.size()) fail("a string isn't closed");
            const char c = s_[i_++];
            if (c == '"') return out;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i_ >= s_.size()) fail("a string isn't closed");
            const char e = s_[i_++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                std::uint32_t cp = hex4();
                if (cp >= 0xD800 && cp < 0xDC00 && s_.substr(i_, 2) == "\\u") {  // a surrogate pair
                    i_ += 2;
                    const std::uint32_t lo = hex4();
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                appendUtf8(out, cp);
                break;
            }
            default: fail(std::string("bad escape '\\") + e + "'");
            }
        }
    }

    std::string_view s_;
    std::size_t i_ = 0;
};

}  // namespace

Json Json::parse(std::string_view text, std::string& error) {
    error.clear();
    Reader r(text);
    try {
        return r.document();
    } catch (const ParseFailure& f) {
        error = r.where() + ": " + f.message;
        return Json();
    }
}

}  // namespace tc::core
