#pragma once

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace tc::core {

// A small JSON value for scene files: null, bool, number (double), string, array, object.
// Objects keep their keys in insertion order (files stay readable and diff well). Numbers are
// written in their shortest exact form, so doubles round-trip bit for bit.
class Json {
public:
    using Array = std::vector<Json>;
    using Object = std::vector<std::pair<std::string, Json>>;

    Json() = default;  // null
    Json(std::nullptr_t) {}
    Json(bool b) : v_(b) {}
    Json(double d) : v_(d) {}
    Json(int i) : v_(double(i)) {}
    Json(const char* s) : v_(std::string(s)) {}
    Json(std::string s) : v_(std::move(s)) {}
    Json(Array a) : v_(std::move(a)) {}
    Json(Object o) : v_(std::move(o)) {}
    static Json array() { return Json(Array{}); }
    static Json object() { return Json(Object{}); }

    bool isNull() const { return std::holds_alternative<std::monostate>(v_); }
    bool isBool() const { return std::holds_alternative<bool>(v_); }
    bool isNumber() const { return std::holds_alternative<double>(v_); }
    bool isString() const { return std::holds_alternative<std::string>(v_); }
    bool isArray() const { return std::holds_alternative<Array>(v_); }
    bool isObject() const { return std::holds_alternative<Object>(v_); }

    // Typed reads; a wrong type gives the fallback.
    bool asBool(bool fallback = false) const { return isBool() ? std::get<bool>(v_) : fallback; }
    double asNumber(double fallback = 0.0) const { return isNumber() ? std::get<double>(v_) : fallback; }
    const std::string& asString() const;
    const Array& asArray() const;
    const Object& asObject() const;
    Array& asArray();  // makes it an array if it isn't
    Object& asObject();  // makes it an object if it isn't

    // Object member (null if absent or not an object).
    const Json& operator[](std::string_view key) const;
    // Sets (or replaces) an object member.
    Json& set(std::string key, Json value);
    void push(Json value) { asArray().push_back(std::move(value)); }
    std::size_t size() const;

    // Text, indented by `indent` spaces per level (0: one line). Short arrays of numbers stay on
    // one line either way.
    std::string dump(int indent = 2) const;

    // Parses `text`. On error returns null and sets `error` to "line:col: message".
    static Json parse(std::string_view text, std::string& error);

private:
    void dumpTo(std::string& out, int indent, int depth) const;

    std::variant<std::monostate, bool, double, std::string, Array, Object> v_;
};

}  // namespace tc::core
