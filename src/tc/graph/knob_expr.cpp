#include "tc/graph/knob_expr.h"

#include "tc/core/parse_double.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace tc::graph {

struct KnobExpr::Node {
    enum class Kind { Number, Frame, Ref, Neg, Add, Sub, Mul, Div, Mod, Pow, Call } kind = Kind::Number;
    double value = 0.0;
    int ref = -1;       // Ref: index into refs_
    std::string fn;     // Call
    std::vector<std::shared_ptr<const Node>> args;  // Ref: the frame in its @(...), if any
};

namespace {

using NodePtr = std::shared_ptr<const KnobExpr::Node>;
using K = KnobExpr::Node::Kind;

struct Fn {
    const char* name;
    int arity;
};
constexpr Fn kFunctions[] = {{"sin", 1},   {"cos", 1},   {"tan", 1},   {"asin", 1},  {"acos", 1},   {"atan", 1},  {"atan2", 2},
                             {"sqrt", 1},  {"exp", 1},   {"log", 1},   {"pow", 2},   {"abs", 1},    {"floor", 1}, {"ceil", 1},
                             {"round", 1}, {"fract", 1}, {"sign", 1},  {"min", 2},   {"max", 2},    {"clamp", 3}, {"lerp", 3},
                             {"mix", 3},   {"mod", 2}};

double floorMod(double a, double b) { return a - b * std::floor(a / b); }

class Parser {
public:
    Parser(std::string_view s, std::vector<KnobExpr::Ref>& refs) : s_(s), refs_(refs) {}

    NodePtr parse() {
        NodePtr n = sum();
        skip();
        if (i_ < s_.size()) fail("unexpected '" + std::string(1, s_[i_]) + "'");
        return n;
    }

private:
    [[noreturn]] void fail(const std::string& what) { throw std::runtime_error("col " + std::to_string(i_ + 1) + ": " + what); }
    void skip() {
        while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_;
    }
    bool eat(std::string_view tok) {
        skip();
        if (s_.substr(i_, tok.size()) != tok) return false;
        i_ += tok.size();
        return true;
    }
    static NodePtr make(K k, std::vector<NodePtr> args = {}) {
        auto n = std::make_shared<KnobExpr::Node>();
        n->kind = k;
        n->args = std::move(args);
        return n;
    }
    std::string ident() {
        skip();
        const std::size_t start = i_;
        if (i_ < s_.size() && (std::isalpha(static_cast<unsigned char>(s_[i_])) || s_[i_] == '_')) {
            ++i_;
            while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '_')) ++i_;
        }
        return std::string(s_.substr(start, i_ - start));
    }

    NodePtr sum() {
        NodePtr a = term();
        for (;;) {
            if (eat("+")) {
                NodePtr r = term();  // first: GCC 11 leaks a braced list's elements when a later one throws
                a = make(K::Add, {a, r});
            }
            else if (eat("-")) {
                NodePtr r = term();  // first: GCC 11 leaks a braced list's elements when a later one throws
                a = make(K::Sub, {a, r});
            }
            else return a;
        }
    }
    NodePtr term() {
        NodePtr a = unary();
        for (;;) {
            skip();
            if (s_.substr(i_, 2) == "**") return a;  // handled in power
            if (eat("*")) {
                NodePtr r = unary();  // first: GCC 11 leaks a braced list's elements when a later one throws
                a = make(K::Mul, {a, r});
            }
            else if (eat("/")) {
                NodePtr r = unary();  // first: GCC 11 leaks a braced list's elements when a later one throws
                a = make(K::Div, {a, r});
            }
            else if (eat("%")) {
                NodePtr r = unary();  // first: GCC 11 leaks a braced list's elements when a later one throws
                a = make(K::Mod, {a, r});
            }
            else return a;
        }
    }
    NodePtr unary() {
        if (eat("-")) {
            NodePtr r = unary();
            return make(K::Neg, {r});
        }
        if (eat("+")) return unary();
        return power();
    }
    NodePtr power() {
        NodePtr base = primary();
        if (eat("**")) {  // right-associative; -x**2 = -(x**2)
            NodePtr e = unary();
            return make(K::Pow, {base, e});
        }
        return base;
    }
    NodePtr primary() {
        skip();
        if (i_ >= s_.size()) fail("expected a value, found the end");
        const char c = s_[i_];
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
            const char* b = s_.data() + i_;
            double v = 0.0;
            const auto [p, ec] = tc::core::parseDouble(b, s_.data() + s_.size(), v);
            if (ec != std::errc()) fail("expected a number");
            i_ += static_cast<std::size_t>(p - b);
            if (i_ < s_.size() && (s_[i_] == 'f' || s_[i_] == 'd')) ++i_;  // 1.0f, 1.0d as in the DSL
            auto n = std::make_shared<KnobExpr::Node>();
            n->value = v;
            return n;
        }
        if (eat("(")) {
            NodePtr n = sum();
            if (!eat(")")) fail("expected ')'");
            return n;
        }
        const std::size_t nameAt = i_;
        const std::string name = ident();
        if (name.empty()) fail("unexpected '" + std::string(1, c) + "'");
        if (eat("(")) {
            const auto fn = std::find_if(std::begin(kFunctions), std::end(kFunctions), [&](const Fn& f) { return name == f.name; });
            if (fn == std::end(kFunctions)) {
                i_ = nameAt;
                fail("unknown function '" + name + "'");
            }
            std::vector<NodePtr> args;
            if (!eat(")")) {
                do args.push_back(sum());
                while (eat(","));
                if (!eat(")")) fail("expected ')' after the arguments of '" + name + "'");
            }
            if (int(args.size()) != fn->arity) {
                i_ = nameAt;
                fail("'" + name + "' takes " + std::to_string(fn->arity) + " argument" + (fn->arity == 1 ? "" : "s") + ", got " + std::to_string(args.size()));
            }
            auto n = std::make_shared<KnobExpr::Node>();
            n->kind = K::Call;
            n->fn = name;
            n->args = std::move(args);
            return n;
        }
        if (name == "frame") return make(K::Frame);
        if (name == "pi") {
            auto n = std::make_shared<KnobExpr::Node>();
            n->value = 3.14159265358979323846;
            return n;
        }
        // Node.param[.component], or a bare param of the node itself (an empty node name, the
        // component being computed).
        skip();
        KnobExpr::Ref r;
        if (eat(".")) {
            r.node = name;
            r.knob = ident();
            if (r.knob.empty()) fail("expected a param's name after '" + name + ".'");
        } else {
            r.knob = name;
        }
        if (!r.node.empty() && eat(".")) {
            skip();
            const std::string comp = i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_])) ? digits() : ident();
            static const std::string kNames = "xyzw";
            static const std::string kColours = "rgba";
            if (comp.size() == 1 && kNames.find(comp[0]) != std::string::npos) r.component = int(kNames.find(comp[0]));
            else if (comp.size() == 1 && kColours.find(comp[0]) != std::string::npos) r.component = int(kColours.find(comp[0]));
            else if (!comp.empty() && std::isdigit(static_cast<unsigned char>(comp[0]))) r.component = std::stoi(comp);
            else fail("a component is x y z w, r g b a or a number, found '" + comp + "'");
        }
        if (inFrame_ > 0) {
            r.choosesFrame = true;
            if (r.component < 0) r.component = 0;  // a frame is one number
        }
        auto n = std::make_shared<KnobExpr::Node>();
        n->kind = K::Ref;
        n->ref = static_cast<int>(refs_.size());
        refs_.push_back(std::move(r));
        if (eat("@")) {
            if (!eat("(")) fail("expected '(' after '@'");
            ++inFrame_;
            NodePtr f = sum();
            --inFrame_;
            if (!eat(")")) fail("expected ')' after the frame");
            n->args.push_back(std::move(f));
        }
        return n;
    }
    std::string digits() {
        const std::size_t start = i_;
        while (i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_])) && i_ - start < 6) ++i_;
        return std::string(s_.substr(start, i_ - start));
    }

    std::string_view s_;
    std::size_t i_ = 0;
    int inFrame_ = 0;  // @(...) around this point
    std::vector<KnobExpr::Ref>& refs_;
};

std::optional<double> eval(const KnobExpr::Node& n, double frame, int component, const std::vector<KnobExpr::Ref>& refs,
                           const KnobExpr::Lookup& lookup);

// The frame reference n is read at.
std::optional<double> frameOf(const KnobExpr::Node& n, double frame, int component, const std::vector<KnobExpr::Ref>& refs,
                              const KnobExpr::Lookup& lookup) {
    if (n.args.empty()) return frame;
    const auto f = eval(*n.args[0], frame, component, refs, lookup);
    return f && std::isfinite(*f) ? std::optional<double>(std::round(*f)) : std::nullopt;
}

std::optional<double> eval(const KnobExpr::Node& n, double frame, int component, const std::vector<KnobExpr::Ref>& refs,
                           const KnobExpr::Lookup& lookup) {
    auto arg = [&](std::size_t k) { return eval(*n.args[k], frame, component, refs, lookup); };
    switch (n.kind) {
    case K::Number: return n.value;
    case K::Frame: return frame;
    case K::Ref: {
        const auto f = lookup ? frameOf(n, frame, component, refs, lookup) : std::nullopt;
        return f ? lookup(refs[static_cast<std::size_t>(n.ref)], component, *f) : std::nullopt;
    }
    default: break;
    }
    std::vector<double> a;
    for (std::size_t k = 0; k < n.args.size(); ++k) {
        const auto v = arg(k);
        if (!v) return std::nullopt;
        a.push_back(*v);
    }
    switch (n.kind) {
    case K::Neg: return -a[0];
    case K::Add: return a[0] + a[1];
    case K::Sub: return a[0] - a[1];
    case K::Mul: return a[0] * a[1];
    case K::Div: return a[0] / a[1];
    case K::Mod: return floorMod(a[0], a[1]);
    case K::Pow: return std::pow(a[0], a[1]);
    case K::Call: break;
    default: return std::nullopt;
    }
    const std::string& f = n.fn;
    if (f == "sin") return std::sin(a[0]);
    if (f == "cos") return std::cos(a[0]);
    if (f == "tan") return std::tan(a[0]);
    if (f == "asin") return std::asin(a[0]);
    if (f == "acos") return std::acos(a[0]);
    if (f == "atan") return std::atan(a[0]);
    if (f == "atan2") return std::atan2(a[0], a[1]);
    if (f == "sqrt") return std::sqrt(a[0]);
    if (f == "exp") return std::exp(a[0]);
    if (f == "log") return std::log(a[0]);
    if (f == "pow") return std::pow(a[0], a[1]);
    if (f == "abs") return std::fabs(a[0]);
    if (f == "floor") return std::floor(a[0]);
    if (f == "ceil") return std::ceil(a[0]);
    if (f == "round") return std::round(a[0]);
    if (f == "fract") return a[0] - std::floor(a[0]);
    if (f == "sign") return a[0] > 0.0 ? 1.0 : a[0] < 0.0 ? -1.0 : 0.0;
    if (f == "min") return a[1] < a[0] ? a[1] : a[0];
    if (f == "max") return a[0] < a[1] ? a[1] : a[0];
    if (f == "clamp") return std::min(std::max(a[0], a[1]), a[2]);
    if (f == "lerp" || f == "mix") return a[0] + (a[1] - a[0]) * a[2];
    if (f == "mod") return floorMod(a[0], a[1]);
    return std::nullopt;
}

}  // namespace

std::optional<KnobExpr> KnobExpr::parse(std::string_view text, std::string& error) {
    KnobExpr e;
    try {
        Parser p(text, e.refs_);
        e.root_ = p.parse();
    } catch (const std::exception& ex) {
        error = ex.what();
        return std::nullopt;
    }
    return e;
}

std::optional<double> KnobExpr::evaluate(double frame, int component, const Lookup& lookup) const {
    if (!root_) return std::nullopt;
    return eval(*root_, frame, component, refs_, lookup);
}

std::vector<std::optional<double>> KnobExpr::refFrames(double frame, int component, const Lookup& lookup) const {
    std::vector<std::optional<double>> out(refs_.size());
    const std::function<void(const Node&)> visit = [&](const Node& n) {
        if (n.kind == K::Ref) out[static_cast<std::size_t>(n.ref)] = frameOf(n, frame, component, refs_, lookup);
        for (const auto& a : n.args) visit(*a);
    };
    if (root_) visit(*root_);
    return out;
}

std::string KnobExpr::renameNode(std::string_view text, std::string_view from, std::string_view to) {
    std::string out;
    std::size_t i = 0;
    auto isId = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    while (i < text.size()) {
        if (isId(text[i]) && (i == 0 || (!isId(text[i - 1]) && text[i - 1] != '.'))) {
            std::size_t j = i;
            while (j < text.size() && isId(text[j])) ++j;
            const std::string_view word = text.substr(i, j - i);
            std::size_t k = j;
            while (k < text.size() && std::isspace(static_cast<unsigned char>(text[k]))) ++k;
            out += word == from && k < text.size() && text[k] == '.' ? std::string(to) : std::string(word);
            i = j;
            continue;
        }
        out += text[i++];
    }
    return out;
}

}  // namespace tc::graph
