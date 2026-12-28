#include "tc/expr/parser.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <system_error>

#include "tc/core/parse_double.h"
#include "tc/expr/lexer.h"

namespace tc::expr {

namespace {

// Thrown after a syntax error has been reported; caught at statement level to resynchronise.
struct ParseError {};

class Parser {
public:
    Parser(std::string_view src, Diagnostics& diags) : diags_(diags), toks_(lex(src, diags)) {}

    Ast run() {
        Stmt* root = ast_.newStmt(StmtKind::Block, {1, 1});
        while (!at(Tok::End) && !diags_.full()) {
            if (at(Tok::RBrace)) {
                diags_.error(cur().loc, "unmatched '}'");
                ++pos_;
                continue;
            }
            if (at(Tok::Ident) && cur().text == "struct" && peekTok(1).kind == Tok::Ident) {
                structOrRecover();
                continue;
            }
            if (startsOutput()) {
                if (std::any_of(root->body.begin(), root->body.end(), [](const Stmt* s) { return s->kind != StmtKind::FuncDef; }))
                    diags_.error(cur().loc, "outputs go at the top of the script, before the code");
                outputOrRecover();
                continue;
            }
            if (startsMeasure()) {
                measureOrRecover();
                continue;
            }
            if (startsFunction()) {
                if (Stmt* f = functionOrRecover()) root->body.push_back(f);
                continue;
            }
            const bool optionalInput = at(Tok::Ident) && cur().text == "optional" && peekTok(1).kind == Tok::Input;
            const bool feedback = at(Tok::Ident) && cur().text == "feedback" && peekTok(1).kind == Tok::Ident;
            if (at(Tok::Param) || at(Tok::Input) || optionalInput || feedback) {
                const bool code = std::any_of(root->body.begin(), root->body.end(), [](const Stmt* s) { return s->kind != StmtKind::FuncDef; });
                if (code)
                    diags_.error(cur().loc, std::string(at(Tok::Param) ? "params" : "inputs") +
                                                " go at the top of the script, before the code");
                if (at(Tok::Param)) paramOrRecover();
                else if (feedback) feedbackOrRecover();
                else inputOrRecover(optionalInput);
                continue;
            }
            if (Stmt* s = statementOrRecover()) root->body.push_back(s);
        }
        ast_.root = root;
        // The feedback input is the last slot, wherever it was declared.
        std::stable_partition(ast_.inputs.begin(), ast_.inputs.end(), [](const InputDecl& d) { return !d.feedback; });
        return std::move(ast_);
    }

private:
    static constexpr int kMaxDepth = 200;
    // A local array is per-pixel stack memory; compile() also caps the total (256 KB per pixel).
    static constexpr long long kMaxLocalArray = 65536;
    static constexpr long long kMaxParamArray = 65536;  // nesting limit, so absurd input can't overflow the stack

    const Token& cur() const { return toks_[pos_]; }
    const Token& peekTok(std::size_t ahead) const {
        return toks_[std::min(pos_ + ahead, toks_.size() - 1)];
    }
    bool at(Tok k) const { return cur().kind == k; }
    bool accept(Tok k) {
        if (!at(k)) return false;
        ++pos_;
        return true;
    }

    [[noreturn]] void error(SourceLoc loc, std::string msg) {
        diags_.error(loc, std::move(msg));
        throw ParseError{};
    }

    // Keyword or `type name` that can only begin a statement.
    bool startsStatement() const {
        switch (cur().kind) {
        case Tok::If: case Tok::For: case Tok::While: case Tok::Return:
        case Tok::Break: case Tok::Continue: case Tok::Let: case Tok::Param: case Tok::Input: return true;
        case Tok::Ident: return typeNamed(cur().text) && peekTok(1).kind == Tok::Ident;
        default: return false;
        }
    }

    std::string found() const {
        const Token& t = cur();
        if (t.kind == Tok::End) return "end of input";
        return "'" + std::string(t.text) + "'";
    }

    const Token& expect(Tok k, std::string_view context = {}) {
        if (at(k)) return toks_[pos_++];
        if (cur().kind == Tok::Error) throw ParseError{};  // already reported by the lexer
        std::string msg = "expected " + std::string(tokName(k));
        if (!context.empty()) msg += " " + std::string(context);
        msg += ", found " + found();
        if (at(Tok::Assign) && k != Tok::Assign) msg += " ('=' assigns; use '==' to compare)";
        // A missing ';' is reported where it belongs: at the end of the previous token.
        if (k == Tok::Semi && pos_ > 0) {
            const Token& prev = toks_[pos_ - 1];
            const SourceLoc after{prev.loc.line, prev.loc.column + static_cast<int>(prev.text.size())};
            // The commonest typo: if a statement clearly starts here, act as if the ';' was there,
            // instead of skipping (and hiding errors in) the next statement.
            if (startsStatement()) {
                diags_.error(after, msg);
                return prev;
            }
            error(after, msg);
        }
        error(cur().loc, msg);
    }

    // Skip to just after the next ';' at this nesting level, or to before a '}' that closes it.
    void synchronize() {
        int depth = 0;
        while (!at(Tok::End)) {
            if (at(Tok::LBrace)) ++depth;
            if (at(Tok::RBrace)) {
                if (depth == 0) return;
                --depth;
            }
            if (at(Tok::Semi) && depth == 0) {
                ++pos_;
                return;
            }
            ++pos_;
        }
    }

    Stmt* statementOrRecover() {
        const std::size_t start = pos_;
        try {
            return statement();
        } catch (const ParseError&) {
            if (pos_ == start && !at(Tok::End) && !at(Tok::RBrace)) ++pos_;  // always make progress
            synchronize();
            return nullptr;
        }
    }

    // A type keyword or a struct declared above.
    std::optional<Type> typeNamed(std::string_view name) const {
        if (auto t = parseTypeName(name)) return t;
        for (std::size_t i = 0; i < ast_.structs.size(); ++i)
            if (ast_.structs[i].name == name) return Type::structType(static_cast<int>(i));
        return std::nullopt;
    }

    // `struct Name { type field; ... };` (the ';' after '}' optional). Fields are values, earlier
    // structs, or fixed arrays of either (`vec2 pts[8];`); sema checks names.
    void structOrRecover() {
        try {
            StructDecl d;
            d.loc = cur().loc;
            ++pos_;
            d.nameLoc = cur().loc;
            d.name = cur().text;
            ++pos_;
            if (typeNamed(d.name)) error(d.nameLoc, "'" + std::string(d.name) + "' is already a type");
            expect(Tok::LBrace, "to start the struct's fields");
            while (!at(Tok::RBrace)) {
                StructDecl::Field f;
                f.loc = cur().loc;
                if (!at(Tok::Ident)) error(cur().loc, "expected a field's type, found " + found());
                const auto t = typeNamed(cur().text);
                if (!t) error(cur().loc, "unknown type '" + std::string(cur().text) + "'");
                ++pos_;
                do {
                    if (!at(Tok::Ident)) error(cur().loc, "expected the field's name, found " + found());
                    f.type = *t;
                    f.name = cur().text;
                    f.loc = cur().loc;
                    ++pos_;
                    f.arrayLength = 0;
                    if (accept(Tok::LBracket)) {  // an array field: `vec2 pts[8];`
                        long long v = 0;
                        if (at(Tok::IntLit)) {
                            const Token& n = cur();
                            const auto [ptr, ec] = std::from_chars(n.text.data(), n.text.data() + n.text.size(), v);
                            if (ec != std::errc() || ptr != n.text.data() + n.text.size()) v = 0;
                        }
                        if (v < 1 || v > kMaxLocalArray)
                            error(cur().loc, "an array field has a length of 1 to " + std::to_string(kMaxLocalArray) + ", like 'vec2 pts[8];'");
                        f.arrayLength = static_cast<int>(v);
                        ++pos_;
                        expect(Tok::RBracket, "to close the array length");
                    }
                    d.fields.push_back(f);
                } while (accept(Tok::Comma));
                expect(Tok::Semi, "after a field");
            }
            ++pos_;
            accept(Tok::Semi);
            if (d.fields.empty()) error(d.nameLoc, "a struct needs at least one field");
            ast_.structs.push_back(std::move(d));
        } catch (const ParseError&) {  // skip to the end of the struct's body
            while (!at(Tok::End) && !at(Tok::RBrace)) ++pos_;
            accept(Tok::RBrace);
            accept(Tok::Semi);
        }
    }

    // `output float level;` / `measure {`: both words stay usable as names elsewhere.
    bool startsOutput() const {
        return at(Tok::Ident) && cur().text == "output" && peekTok(1).kind == Tok::Ident && !typeNamed("output");
    }
    bool startsMeasure() const { return at(Tok::Ident) && cur().text == "measure" && peekTok(1).kind == Tok::LBrace; }

    std::string quotedText() {
        std::string out;
        const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
        for (std::size_t i = 0; i < q.size(); ++i) out += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
        ++pos_;
        return out;
    }

    // output <type> name {'frames' (N | param) | "Label" | 'tooltip' "text" | 'hidden'} ';'
    void outputOrRecover() {
        const std::size_t start = pos_;
        try {
            OutputDecl d;
            d.loc = cur().loc;
            ++pos_;
            const auto t = typeNamed(cur().text);
            if (!t || t->isStruct() || !t->isNumeric() || !(t->isScalar() || t->isVector()))
                error(cur().loc, "an output is an int, float, double or their vectors (vec2-4, dvec2-4), found " + found());
            d.type = *t;
            ++pos_;
            d.nameLoc = cur().loc;
            if (!at(Tok::Ident)) error(cur().loc, "expected the output's name after its type, found " + found());
            d.name = cur().text;
            ++pos_;
            if (at(Tok::LBracket)) error(cur().loc, "an output can't be an array; declare one output per value");
            if (at(Tok::Assign)) error(cur().loc, "an output has no default: the measure block computes it");
            bool labelled = false;
            while (!at(Tok::Semi)) {
                if (at(Tok::StringLit) && !labelled) {
                    d.label = quotedText();
                    labelled = true;
                } else if (at(Tok::Ident) && cur().text == "tooltip") {
                    ++pos_;
                    if (!at(Tok::StringLit)) error(cur().loc, "`tooltip` takes its text in quotes: tooltip \"How bright\", found " + found());
                    d.tooltip = quotedText();
                } else if (at(Tok::Ident) && cur().text == "hidden") {
                    d.hidden = true;
                    ++pos_;
                } else if (at(Tok::Ident) && cur().text == "frames" && !d.frames) {
                    ++pos_;
                    if (at(Tok::IntLit)) {
                        d.frames = ast_.newExpr(ExprKind::IntLit, cur().loc);
                        const auto [ptr, ec] = std::from_chars(cur().text.data(), cur().text.data() + cur().text.size(), d.frames->intValue);
                        if (ec != std::errc() || ptr != cur().text.data() + cur().text.size()) d.frames->intValue = -1;  // sema reports it
                    } else if (at(Tok::Ident)) {
                        d.frames = ast_.newExpr(ExprKind::Name, cur().loc);
                        d.frames->name = cur().text;
                    } else {
                        error(cur().loc, "a frame radius is a whole number of frames or an int param, like 'frames 2', found " + found());
                    }
                    ++pos_;
                } else if (startsStatement() || at(Tok::End) || startsOutput() || startsMeasure()) {
                    break;  // a missing ';', reported below
                } else {
                    error(cur().loc, "expected ';' after the output, or one of its hints: frames N, a \"Label\", tooltip \"text\" or hidden; found " + found());
                }
            }
            ast_.outputParams.push_back(d);
            expect(Tok::Semi);
        } catch (const ParseError&) {
            if (pos_ == start && !at(Tok::End)) ++pos_;
            synchronize();
        }
    }

    // measure '{' ... '}'
    void measureOrRecover() {
        const SourceLoc loc = cur().loc;
        ++pos_;
        try {
            DepthGuard guard(*this);
            Stmt* b = block();
            if (ast_.measure) diags_.error(loc, "a script has only one measure block (the first is on line " + std::to_string(ast_.measure->loc.line) + "); measure every output in it");
            else ast_.measure = b;
        } catch (const ParseError&) {
            synchronize();
        }
    }

    // `type name (` or `void name (`: a function definition.
    bool startsFunction() const {
        return at(Tok::Ident) && (cur().text == "void" || typeNamed(cur().text)) && peekTok(1).kind == Tok::Ident &&
               peekTok(2).kind == Tok::LParen;
    }

    // type name '(' [type name {',' type name}] ')' block
    Stmt* functionOrRecover() {
        const std::size_t start = pos_;
        try {
            FuncDecl f;
            f.loc = cur().loc;
            f.returnType = cur().text == "void" ? Type::voidType() : *typeNamed(cur().text);
            ++pos_;
            f.nameLoc = cur().loc;
            f.name = cur().text;
            ++pos_;
            expect(Tok::LParen);
            if (!at(Tok::RParen)) {
                do {
                    FuncDecl::Param p;
                    p.loc = cur().loc;
                    // GLSL qualifiers: `in` (the default), `out`, `inout`, before the type.
                    if (at(Tok::Ident) && (cur().text == "in" || cur().text == "out" || cur().text == "inout") &&
                        peekTok(1).kind == Tok::Ident && typeNamed(peekTok(1).text)) {
                        p.mode = cur().text == "out" ? FuncDecl::Mode::Out : cur().text == "inout" ? FuncDecl::Mode::InOut : FuncDecl::Mode::In;
                        ++pos_;
                    }
                    if (at(Tok::Input)) {  // `input src` / `input p[]`
                        if (p.mode != FuncDecl::Mode::In) error(p.loc, "an input parameter is read-only: it can't be out or inout");
                        ++pos_;
                        p.input = true;
                        p.type = Type::voidType();
                        if (!at(Tok::Ident)) error(cur().loc, "expected the input parameter's name, found " + found());
                        p.name = cur().text;
                        ++pos_;
                        if (accept(Tok::LBracket)) {
                            if (!at(Tok::RBracket))
                                error(cur().loc, "an input array parameter has no length ('input " + std::string(p.name) + "[]'): it takes the length of the array passed, found " + found());
                            ++pos_;
                            p.inputArray = true;
                        }
                        f.params.push_back(p);
                        continue;
                    }
                    if (!at(Tok::Ident)) error(cur().loc, "expected a parameter's type, found " + found());
                    if (cur().text == "void") error(cur().loc, "a parameter can't be void");
                    const auto t = typeNamed(cur().text);
                    if (!t) error(cur().loc, "unknown type '" + std::string(cur().text) + "'");
                    p.type = *t;
                    ++pos_;
                    if (!at(Tok::Ident)) error(cur().loc, "expected the parameter's name after its type, found " + found());
                    p.name = cur().text;
                    ++pos_;
                    if (at(Tok::LBracket)) {  // `float v[4]`: an array parameter
                        ++pos_;
                        const Token& n = cur();
                        long long v = 0;
                        if (!at(Tok::IntLit)) error(n.loc, "an array parameter needs its number of elements, found " + found());
                        const auto [ptr, ec] = std::from_chars(n.text.data(), n.text.data() + n.text.size(), v);
                        if (ec != std::errc() || ptr != n.text.data() + n.text.size() || v < 1 || v > kMaxParamArray)
                            error(n.loc, "an array parameter has 1 to " + std::to_string(kMaxParamArray) + " elements");
                        if (p.mode != FuncDecl::Mode::In) error(p.loc, "an array parameter is read-only: it can't be out or inout");
                        p.arrayLength = static_cast<int>(v);
                        ++pos_;
                        expect(Tok::RBracket, "to close the array length");
                    }
                    f.params.push_back(p);
                } while (accept(Tok::Comma));
            }
            expect(Tok::RParen, "to close the parameter list");
            if (!at(Tok::LBrace)) error(cur().loc, "expected '{' to start the function's body, found " + found());
            ++depth_;
            f.body = block();
            --depth_;
            Stmt* s = ast_.newStmt(StmtKind::FuncDef, f.loc);
            s->func = static_cast<int>(ast_.functions.size());
            ast_.functions.push_back(std::move(f));
            return s;
        } catch (const ParseError&) {
            if (pos_ == start && !at(Tok::End)) ++pos_;
            synchronize();
            return nullptr;
        }
    }

    // input name [, name ...] ';'
    // ['optional'] input name['[' ']'] {'max' (N | param) | 'frames' (N | param) | "Label" | 'tooltip' "text"} {',' ...} ';'
    void inputOrRecover(bool optional) {
        const std::size_t start = pos_;
        try {
            if (optional) ++pos_;
            expect(Tok::Input);
            do {
                if (!at(Tok::Ident)) error(cur().loc, "expected the input's name after 'input', found " + found());
                InputDecl d{cur().text, cur().loc, optional, false};
                ++pos_;
                if (accept(Tok::LBracket)) {
                    if (!at(Tok::RBracket))
                        error(cur().loc, "an input array grows as inputs are connected, so it has no length: write " +
                                             std::string(d.name) + "[]");
                    ++pos_;
                    d.array = true;
                }
                // Read radii and UI hints, in any order: max 20 / max r (pixels), frames 2 / frames r,
                // "Label", tooltip "text".
                auto text = [&] {
                    std::string out;
                    const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
                    for (std::size_t i = 0; i < q.size(); ++i) out += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
                    ++pos_;
                    return out;
                };
                bool labelled = false;
                for (;;) {
                    if (at(Tok::StringLit)) {
                        if (labelled) error(cur().loc, "this input already has a label; a tooltip goes after `tooltip`: tooltip \"...\"");
                        d.label = text();
                        labelled = true;
                        continue;
                    }
                    if (at(Tok::Ident) && cur().text == "tooltip") {
                        ++pos_;
                        if (!at(Tok::StringLit)) error(cur().loc, "`tooltip` takes its text in quotes: tooltip \"The background\", found " + found());
                        d.tooltip = text();
                        continue;
                    }
                    if (!(at(Tok::Ident) && ((cur().text == "max" && !d.hasRadius) || (cur().text == "frames" && !d.hasFrames)))) break;
                    const bool frames = cur().text == "frames";
                    ++pos_;
                    (frames ? d.hasFrames : d.hasRadius) = true;
                    (frames ? d.framesLoc : d.radiusLoc) = cur().loc;
                    std::int64_t& value = frames ? d.frames : d.radius;
                    if (at(Tok::IntLit)) {
                        const auto [ptr, ec] = std::from_chars(cur().text.data(), cur().text.data() + cur().text.size(), value);
                        if (ec != std::errc() || ptr != cur().text.data() + cur().text.size()) value = -1;  // sema reports it
                    } else if (at(Tok::Ident)) {
                        (frames ? d.framesName : d.radiusName) = cur().text;
                    } else {
                        error(cur().loc, frames ? "a frame radius is a whole number of frames or an int param, like 'frames 2', found " + found()
                                                : "a read radius is a whole number of pixels or an int param, like 'max 20', found " + found());
                    }
                    ++pos_;
                }
                ast_.inputs.push_back(d);
            } while (accept(Tok::Comma));
            expect(Tok::Semi);
        } catch (const ParseError&) {
            if (pos_ == start && !at(Tok::End)) ++pos_;
            synchronize();
        }
    }

    // feedback name {start (N | -N | param) | max (N | param) | "Label" | tooltip "text"} ';'
    void feedbackOrRecover() {
        const std::size_t start = pos_;
        try {
            ++pos_;  // feedback
            InputDecl d{cur().text, cur().loc, true, false};
            d.feedback = true;
            ++pos_;
            for (;;) {
                if (at(Tok::StringLit)) {
                    const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
                    for (std::size_t i = 0; i < q.size(); ++i) d.label += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
                    ++pos_;
                    continue;
                }
                if (at(Tok::Ident) && cur().text == "tooltip") {
                    ++pos_;
                    if (!at(Tok::StringLit)) error(cur().loc, "`tooltip` takes its text in quotes: tooltip \"The last frame\", found " + found());
                    const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
                    for (std::size_t i = 0; i < q.size(); ++i) d.tooltip += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
                    ++pos_;
                    continue;
                }
                if (!(at(Tok::Ident) && ((cur().text == "start" && !d.hasStart) || (cur().text == "max" && !d.hasRadius)))) break;
                const bool isStart = cur().text == "start";
                ++pos_;
                (isStart ? d.hasStart : d.hasRadius) = true;
                (isStart ? d.startLoc : d.radiusLoc) = cur().loc;
                const bool negative = isStart && accept(Tok::Minus);
                if (at(Tok::IntLit)) {
                    std::int64_t& value = isStart ? d.start : d.radius;
                    const auto [ptr, ec] = std::from_chars(cur().text.data(), cur().text.data() + cur().text.size(), value);
                    if (ec != std::errc() || ptr != cur().text.data() + cur().text.size()) {
                        if (isStart) error(cur().loc, "this start frame is out of range");
                        value = -1;  // sema reports it
                    }
                    if (negative) value = -value;
                } else if (at(Tok::Ident) && !negative) {
                    (isStart ? d.startName : d.radiusName) = cur().text;
                } else {
                    error(cur().loc, isStart ? "a start frame is a whole number or an int param, like 'start 1001', found " + found()
                                             : "a read radius is a whole number of pixels or an int param, like 'max 20', found " + found());
                }
                ++pos_;
            }
            if (!d.hasStart)
                error(cur().loc, "a feedback input needs the frame it starts at: feedback " + std::string(d.name) + " start 1001;");
            ast_.inputs.push_back(d);
            expect(Tok::Semi);
        } catch (const ParseError&) {
            if (pos_ == start && !at(Tok::End)) ++pos_;
            synchronize();
        }
    }

    // A number for a param's range: an int or real literal, optionally signed.
    double rangeNumber() {
        double sign = 1.0;
        if (accept(Tok::Minus)) sign = -1.0;
        else accept(Tok::Plus);
        const Token& t = cur();
        if (!at(Tok::IntLit) && !at(Tok::RealLit)) error(t.loc, "a range takes numbers, like [0, 4], found " + found());
        std::string_view digits = t.text;
        if (digits.back() == 'f' || digits.back() == 'd') digits.remove_suffix(1);
        double v = 0.0;
        tc::core::parseDouble(digits.data(), digits.data() + digits.size(), v);
        ++pos_;
        return sign * v;
    }
    void paramRange(ParamDecl& p) {
        p.rangeLoc = cur().loc;
        expect(Tok::LBracket);
        p.rangeLo = rangeNumber();
        expect(Tok::Comma, "between the range's ends: [low, high]");
        p.rangeHi = rangeNumber();
        expect(Tok::RBracket, "to close the range");
        p.hasRange = true;
    }

    // param <type> name ['[' N ']'] ['=' expr] ['[' lo ',' hi ']'] ["label"] ';'
    void paramOrRecover() {
        const std::size_t start = pos_;
        try {
            ParamDecl p;
            p.loc = cur().loc;
            expect(Tok::Param);
            p.typeLoc = cur().loc;
            if (!at(Tok::Ident)) error(cur().loc, "expected a type after 'param', found " + found());
            p.camera = cur().text == "camera";
            p.circle = cur().text == "circle";
            p.path = cur().text == "path";
            p.display = cur().text == "display";
            p.choice = cur().text == "choice";
            p.channel = cur().text == "channel";
            p.colorspace = cur().text == "colorspace" || p.display || p.channel;  // text knobs
            const auto t = parseTypeName(cur().text);
            if (!t && !p.camera && !p.circle && !p.colorspace && !p.path && !p.choice) error(cur().loc, "unknown type '" + std::string(cur().text) + "'");
            p.type = t ? *t : p.choice ? Type::intType() : Type::doubleType();
            ++pos_;
            p.nameLoc = cur().loc;
            if (!at(Tok::Ident)) error(cur().loc, "expected the param's name after its type, found " + found());
            p.name = cur().text;
            ++pos_;
            // A choice's options: {"Min", "Max", "Average"}, right after the name.
            if (p.choice) {
                if (!at(Tok::LBrace))
                    error(cur().loc, "a choice param lists its options after its name: param choice fit {\"Min\", \"Max\"} = 0;, found " + found());
                ++pos_;
                while (true) {
                    if (!at(Tok::StringLit)) error(cur().loc, "a choice's options are texts in quotes, like {\"Min\", \"Max\"}, found " + found());
                    std::string o;
                    const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
                    for (std::size_t i = 0; i < q.size(); ++i) o += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
                    if (std::find(p.choices.begin(), p.choices.end(), o) != p.choices.end())
                        error(cur().loc, "the option \"" + o + "\" is listed twice");
                    p.choices.push_back(std::move(o));
                    ++pos_;
                    if (accept(Tok::Comma)) continue;
                    expect(Tok::RBrace, "to close the options");
                    break;
                }
                if (at(Tok::LBracket)) error(cur().loc, "a choice param has no array length or range: its values are the options' indices");
                if (accept(Tok::Assign)) {
                    if (at(Tok::StringLit)) {
                        p.choiceDefaultLoc = cur().loc;
                        const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
                        for (std::size_t i = 0; i < q.size(); ++i) p.choiceDefault += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
                        ++pos_;
                    } else {
                        p.init = expression();
                    }
                }
            }
            // name[N] is an array; name [lo, hi] (a comma inside) is a range without a default.
            const bool array = at(Tok::LBracket) && peekTok(2).kind == Tok::RBracket;
            if (at(Tok::LBracket) && !array) paramRange(p);
            if (array && accept(Tok::LBracket)) {
                const Token& n = cur();
                if (!at(Tok::IntLit)) error(n.loc, "an array param needs a whole number of elements, found " + found());
                long long v = 0;
                const auto [ptr, ec] = std::from_chars(n.text.data(), n.text.data() + n.text.size(), v);
                if (ec != std::errc() || ptr != n.text.data() + n.text.size() || v < 1 || v > kMaxParamArray)
                    error(n.loc, "an array param has 1 to " + std::to_string(kMaxParamArray) + " elements");
                p.arrayLength = static_cast<int>(v);
                ++pos_;
                expect(Tok::RBracket, "to close the array length");
            }
            if (p.path && (array || p.hasRange || at(Tok::Assign)))
                error(p.nameLoc, "a path param has no array length, range or default: `param path p;` starts empty (draw it in the "
                                 "viewer) or `param path p \"Label\";`");
            if (p.camera && (array || p.hasRange))
                error(p.nameLoc, "a camera param has no array length or range: `param camera cam;` or `param camera cam \"Label\";`");
            if (p.camera && at(Tok::Assign))
                error(cur().loc, "a camera param has no default: it starts as Nuke's (focal 50, haperture 24.576, order zxy)");
            if (p.circle && (array || p.hasRange))
                error(p.nameLoc, "a circle param has no array length or range: `param circle c;` or "
                                 "`param circle c = circle(vec2(960, 540), vec2(200), 0.0) \"Label\";`");
            if (p.display && (array || p.hasRange || at(Tok::Assign)))
                error(p.nameLoc, "a display param has no array length, range or default: `param display dv;` starts at the config's "
                                 "default display and view");
            if (p.channel && (array || p.hasRange))
                error(p.nameLoc, "a channel param has no array length or range: `param channel ch = \"rgba.alpha\" from matte;`");
            if (p.colorspace && (array || p.hasRange))
                error(p.nameLoc, "a colorspace param has no array length or range: `param colorspace src = \"ACEScg\";`");
            if (p.colorspace && at(Tok::Assign)) {
                ++pos_;
                if (!at(Tok::StringLit) && p.channel)
                    error(cur().loc, "a channel param's default is a channel's name in quotes, e.g. = \"rgba.alpha\", found " + found());
                if (!at(Tok::StringLit))
                    error(cur().loc, "a colorspace param's default is a colorspace's name in quotes, e.g. = \"ACEScg\", found " + found());
                p.init = primary();
            }
            if (!p.choice && accept(Tok::Assign)) {
                inParamDefault_ = true;  // `= v.x [0, 4]`: the range, not an index
                p.init = expression();
                inParamDefault_ = false;
            }
            if (at(Tok::LBracket)) {
                if (p.choice) error(cur().loc, "a choice param has no range: its values are the options' indices");
                if (p.camera) error(cur().loc, "a camera param has no range");
                if (p.circle) error(cur().loc, "a circle param has no range");
                if (p.path) error(cur().loc, "a path param has no range");
                if (p.colorspace) error(cur().loc, "a colorspace param has no range");
                if (p.hasRange) error(cur().loc, "this param already has a range");
                paramRange(p);
            }
            // The label and the keyword hints, in any order: "Label", color, hidden, tooltip "text".
            auto text = [&] {
                std::string out;
                const std::string_view q = cur().text.substr(1, cur().text.size() - 2);
                for (std::size_t i = 0; i < q.size(); ++i) out += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
                ++pos_;
                return out;
            };
            bool labelled = false;
            while (!at(Tok::Semi) && !at(Tok::End)) {
                if (at(Tok::StringLit)) {
                    if (labelled) error(cur().loc, "this param already has a label; a tooltip goes after `tooltip`: tooltip \"...\"");
                    p.label = text();
                    labelled = true;
                } else if (at(Tok::Ident) && (cur().text == "color" || cur().text == "colour")) {
                    if (p.camera || p.circle || p.path || p.colorspace || p.choice || p.arrayLength > 0 || !(p.type.isVector() && (p.type.rows == 3 || p.type.rows == 4)) ||
                        !p.type.isReal())
                        error(cur().loc, "`color` is for vec3 / vec4 params (a swatch and a colour picker in the panel)");
                    p.color = true;
                    ++pos_;
                } else if (at(Tok::Ident) && cur().text == "from" && p.channel) {
                    ++pos_;
                    if (!at(Tok::Ident)) error(cur().loc, "`from` names the input whose channels to list: from matte, found " + found());
                    p.channelFrom = cur().text;
                    p.channelFromLoc = cur().loc;
                    ++pos_;
                } else if (at(Tok::Ident) && cur().text == "hidden") {
                    p.hidden = true;
                    ++pos_;
                } else if (at(Tok::Ident) && cur().text == "tooltip") {
                    ++pos_;
                    if (!at(Tok::StringLit)) error(cur().loc, "`tooltip` takes its text in quotes: tooltip \"Multiplies the plate\", found " + found());
                    p.tooltip = text();
                } else {
                    error(cur().loc, "expected ';' after the param, or one of its hints: a \"Label\", color, hidden or tooltip \"text\"; found " +
                                         found());
                }
            }
            expect(Tok::Semi);
            ast_.params.push_back(p);
        } catch (const ParseError&) {
            if (pos_ == start && !at(Tok::End)) ++pos_;
            synchronize();
        }
    }

    struct DepthGuard {
        Parser& p;
        explicit DepthGuard(Parser& parser) : p(parser) {
            if (++p.depth_ > kMaxDepth) {
                --p.depth_;  // the destructor won't run when the constructor throws
                p.error(p.cur().loc, "code is nested too deeply");
            }
        }
        ~DepthGuard() { --p.depth_; }
        DepthGuard(const DepthGuard&) = delete;
        DepthGuard& operator=(const DepthGuard&) = delete;
    };

    // ---- statements ----------------------------------------------------------------------

    Stmt* statement() {
        DepthGuard guard(*this);
        const SourceLoc loc = cur().loc;
        switch (cur().kind) {
        case Tok::LBrace: return block();
        case Tok::If: {
            ++pos_;
            Stmt* s = ast_.newStmt(StmtKind::If, loc);
            expect(Tok::LParen, "after 'if'");
            s->cond = expression();
            expect(Tok::RParen, "to close the 'if' condition");
            s->thenStmt = statement();
            if (accept(Tok::Else)) s->elseStmt = statement();
            return s;
        }
        case Tok::While: {
            ++pos_;
            Stmt* s = ast_.newStmt(StmtKind::While, loc);
            expect(Tok::LParen, "after 'while'");
            s->cond = expression();
            expect(Tok::RParen, "to close the 'while' condition");
            s->loopBody = statement();
            return s;
        }
        case Tok::For: {
            ++pos_;
            Stmt* s = ast_.newStmt(StmtKind::For, loc);
            expect(Tok::LParen, "after 'for'");
            if (!at(Tok::Semi)) s->initStmt = simpleStatement();
            expect(Tok::Semi, "after the 'for' initialiser");
            if (!at(Tok::Semi)) s->cond = expression();
            expect(Tok::Semi, "after the 'for' condition");
            if (!at(Tok::RParen)) s->stepStmt = simpleStatement();
            expect(Tok::RParen, "to close the 'for' header");
            s->loopBody = statement();
            return s;
        }
        case Tok::Break:
        case Tok::Continue: {
            const StmtKind k = at(Tok::Break) ? StmtKind::Break : StmtKind::Continue;
            ++pos_;
            Stmt* s = ast_.newStmt(k, loc);
            expect(Tok::Semi);
            return s;
        }
        case Tok::Return: {
            ++pos_;
            Stmt* s = ast_.newStmt(StmtKind::Return, loc);
            if (!at(Tok::Semi)) s->value = expression();
            expect(Tok::Semi);
            return s;
        }
        case Tok::Semi:  // empty statement
            ++pos_;
            return ast_.newStmt(StmtKind::Block, loc);
        case Tok::Else: error(loc, "'else' without a matching 'if'");
        case Tok::Param: error(loc, "params go at the top of the script, not inside a block");
        case Tok::Input: error(loc, "inputs go at the top of the script, not inside a block");
        case Tok::Ident:
            if (startsOutput()) error(loc, "outputs go at the top of the script, not inside a block");
            if (startsMeasure()) error(loc, "the measure block goes at the top level of the script, not inside a block or a function");
            if (startsFunction()) error(loc, "functions are defined at the top level of the script, not inside a block or another function");
            [[fallthrough]];
        default: {
            Stmt* s = simpleStatement();
            expect(Tok::Semi);
            return s;
        }
        }
    }

    Stmt* block() {
        Stmt* s = ast_.newStmt(StmtKind::Block, cur().loc);
        expect(Tok::LBrace);
        while (!at(Tok::RBrace) && !at(Tok::End) && !diags_.full()) {
            if (Stmt* c = statementOrRecover()) s->body.push_back(c);
        }
        expect(Tok::RBrace, "to close the block");
        return s;
    }

    // Declaration, assignment, ++/--, or a bare expression (rejected later by sema).
    Stmt* simpleStatement() {
        const SourceLoc loc = cur().loc;
        if (accept(Tok::Let)) return declaration(loc, true, {});
        if (at(Tok::Ident) && peekTok(1).kind == Tok::Ident) {
            if (auto t = typeNamed(cur().text)) {
                ++pos_;
                return declaration(loc, false, *t);
            }
            error(loc, "unknown type '" + std::string(cur().text) + "'");
        }
        if (at(Tok::Ident) && typeNamed(cur().text) && peekTok(1).kind != Tok::LParen) {
            const std::string type(cur().text);
            ++pos_;
            error(cur().loc, "expected a variable name after '" + type + "', found " + found());
        }
        if (at(Tok::PlusPlus) || at(Tok::MinusMinus)) {
            Stmt* s = ast_.newStmt(StmtKind::IncDec, loc);
            s->delta = at(Tok::PlusPlus) ? 1 : -1;
            ++pos_;
            s->target = expression();
            return s;
        }
        Expr* e = expression();
        if (at(Tok::PlusPlus) || at(Tok::MinusMinus)) {
            Stmt* s = ast_.newStmt(StmtKind::IncDec, loc);
            s->delta = at(Tok::PlusPlus) ? 1 : -1;
            ++pos_;
            s->target = e;
            return s;
        }
        AssignOp op;
        switch (cur().kind) {
        case Tok::Assign: op = AssignOp::Set; break;
        case Tok::PlusAssign: op = AssignOp::Add; break;
        case Tok::MinusAssign: op = AssignOp::Sub; break;
        case Tok::StarAssign: op = AssignOp::Mul; break;
        case Tok::SlashAssign: op = AssignOp::Div; break;
        default: {
            Stmt* s = ast_.newStmt(StmtKind::ExprStmt, loc);
            s->value = e;
            return s;
        }
        }
        ++pos_;
        Stmt* s = ast_.newStmt(StmtKind::Assign, loc);
        s->target = e;
        s->assignOp = op;
        s->value = expression();
        return s;
    }

    Stmt* declaration(SourceLoc loc, bool isLet, Type type) {
        Stmt* s = ast_.newStmt(StmtKind::VarDecl, loc);
        s->isLet = isLet;
        s->declType = type;
        if (!at(Tok::Ident)) {
            if (cur().kind == Tok::Error) throw ParseError{};
            error(cur().loc, "expected a variable name, found " + found());
        }
        s->name = cur().text;
        s->nameLoc = cur().loc;
        ++pos_;
        if (at(Tok::LBracket)) {  // a local array: `float v[9];`, `float v[3] = {a, b, c};`, `float v[] = {...};`
            if (isLet) error(cur().loc, "an array is declared with its type: 'float " + std::string(s->name) + "[4];'");
            ++pos_;
            s->arrayLength = -1;
            if (at(Tok::IntLit)) {
                const Token& n = cur();
                long long v = 0;
                const auto [ptr, ec] = std::from_chars(n.text.data(), n.text.data() + n.text.size(), v);
                if (ec != std::errc() || ptr != n.text.data() + n.text.size() || v < 1 || v > kMaxLocalArray)
                    error(n.loc, "a local array has 1 to " + std::to_string(kMaxLocalArray) + " elements");
                s->arrayLength = static_cast<int>(v);
                ++pos_;
            } else if (!at(Tok::RBracket)) {
                error(cur().loc, "an array's length is a number, like 'float v[9];', found " + found());
            }
            expect(Tok::RBracket, "to close the array length");
            if (!accept(Tok::Assign)) {
                if (s->arrayLength < 0)
                    error(cur().loc, "'" + std::string(s->name) + "[]' takes its length from a list: 'float " + std::string(s->name) + "[] = {1.0, 2.0};'");
                return s;  // zeros
            }
            if (!at(Tok::LBrace)) error(cur().loc, "an array's initial values are a list in braces, like '{1.0, 2.0, 3.0}', found " + found());
            ++pos_;
            do {
                s->inits.push_back(expression());
            } while (accept(Tok::Comma) && !at(Tok::RBrace));
            expect(Tok::RBrace, "to close the list");
            return s;
        }
        if (!at(Tok::Assign) && !isLet && type.isStruct()) return s;  // a struct starts at zeros: `Poly p;`
        if (!at(Tok::Assign)) {
            const std::string example = isLet ? "let " + std::string(s->name) + " = ...;"
                                              : typeName(type) + " " + std::string(s->name) + " = ...;";
            error(cur().loc, "variable '" + std::string(s->name) + "' needs an initial value: '" + example + "'");
        }
        ++pos_;
        s->init = expression();
        return s;
    }

    // ---- expressions ----------------------------------------------------------------------

    Expr* expression() {
        DepthGuard guard(*this);
        Expr* c = binary(1);
        if (!at(Tok::Question)) return c;
        const SourceLoc loc = cur().loc;
        ++pos_;
        Expr* e = ast_.newExpr(ExprKind::Ternary, loc);
        Expr* a = expression();
        expect(Tok::Colon, "in '?:'");
        Expr* b = expression();  // right-associative: a ? b : c ? d : e
        e->operands = {c, a, b};
        return e;
    }

    static int precedence(Tok t, BinaryOp& op) {
        switch (t) {
        case Tok::OrOr: op = BinaryOp::Or; return 1;
        case Tok::AndAnd: op = BinaryOp::And; return 2;
        case Tok::Eq: op = BinaryOp::Eq; return 3;
        case Tok::Ne: op = BinaryOp::Ne; return 3;
        case Tok::Lt: op = BinaryOp::Lt; return 4;
        case Tok::Le: op = BinaryOp::Le; return 4;
        case Tok::Gt: op = BinaryOp::Gt; return 4;
        case Tok::Ge: op = BinaryOp::Ge; return 4;
        case Tok::Plus: op = BinaryOp::Add; return 5;
        case Tok::Minus: op = BinaryOp::Sub; return 5;
        case Tok::Star: op = BinaryOp::Mul; return 6;
        case Tok::Slash: op = BinaryOp::Div; return 6;
        case Tok::Percent: op = BinaryOp::Mod; return 6;
        default: return 0;
        }
    }

    // Precedence climbing; all binary operators are left-associative.
    Expr* binary(int minPrec) {
        Expr* lhs = unary();
        for (;;) {
            BinaryOp op{};
            const int prec = precedence(cur().kind, op);
            if (prec == 0 || prec < minPrec) return lhs;
            Expr* e = ast_.newExpr(ExprKind::Binary, cur().loc);
            ++pos_;
            e->binaryOp = op;
            e->operands = {lhs, binary(prec + 1)};
            lhs = e;
        }
    }

    Expr* unary() {
        DepthGuard guard(*this);
        UnaryOp op;
        switch (cur().kind) {
        case Tok::Minus: op = UnaryOp::Neg; break;
        case Tok::Plus: op = UnaryOp::Plus; break;
        case Tok::Not: op = UnaryOp::Not; break;
        default: return power();
        }
        Expr* e = ast_.newExpr(ExprKind::Unary, cur().loc);
        ++pos_;
        e->unaryOp = op;
        e->operands = {unary()};
        return e;
    }

    // a ** b = pow(a, b), as in Python: above unary minus on its left (-x**2 = -(x**2)), a unary
    // operand on its right (2**-1), right-associative (2**3**2 = 2**9). A call named "**" that
    // sema types as pow, so its messages say '**'.
    Expr* power() {
        Expr* base = postfix();
        if (!at(Tok::StarStar)) return base;
        DepthGuard guard(*this);
        Expr* e = ast_.newExpr(ExprKind::Call, cur().loc);
        ++pos_;
        e->name = "**";
        e->operands = {base, unary()};
        return e;
    }

    Expr* postfix() {
        Expr* e = primary();
        for (;;) {
            const SourceLoc loc = cur().loc;
            if (at(Tok::LParen) && e->kind == ExprKind::Index && e->operands[0]->kind == ExprKind::Name) {
                // plates[i](x, y): an element of an input array (sema checks that it is one)
                Expr* c = ast_.newExpr(ExprKind::Call, e->operands[0]->loc);
                c->name = e->operands[0]->name;
                c->arrayIndex = e->operands[1];
                ++pos_;
                if (!at(Tok::RParen)) {
                    do c->operands.push_back(expression());
                    while (accept(Tok::Comma));
                }
                expect(Tok::RParen, "to close the argument list");
                e = c;
                continue;
            }
            if (at(Tok::LParen)) {
                if (e->kind != ExprKind::Name) error(loc, "only functions, types and inputs can be called");
                ++pos_;
                e->kind = ExprKind::Call;  // keeps name and loc of the callee
                if (!at(Tok::RParen)) {
                    do e->operands.push_back(expression());
                    while (accept(Tok::Comma));
                }
                expect(Tok::RParen, "to close the argument list");
            } else if (at(Tok::Dot)) {
                ++pos_;
                if (!at(Tok::Ident)) error(cur().loc, "expected a member name after '.', found " + found());
                Expr* m = ast_.newExpr(ExprKind::Member, cur().loc);
                m->name = cur().text;
                m->operands = {e};
                ++pos_;
                e = m;
            } else if (at(Tok::At)) {  // gain@(frame - 1): a param at another frame
                if (e->kind != ExprKind::Name) error(loc, "'@(...)' reads a param at another frame; put it after the param's name");
                ++pos_;
                Expr* a = ast_.newExpr(ExprKind::AtFrame, e->loc);
                a->name = e->name;
                expect(Tok::LParen, "after '@' (the frame: name@(frame - 1))");
                a->operands = {expression()};
                expect(Tok::RParen, "to close the frame");
                e = a;
            } else if (at(Tok::LBracket) && (e->kind == ExprKind::Name || (e->kind == ExprKind::Member && !inParamDefault_))) {
                ++pos_;  // only arrays (names, array fields: s.pts[i]) take an index, so `= 1.0 [0, 4]` leaves a param's range alone
                Expr* ix = ast_.newExpr(ExprKind::Index, loc);
                ix->operands = {e, expression()};
                expect(Tok::RBracket, "to close the index");
                e = ix;
            } else {
                return e;
            }
        }
    }

    bool inParamDefault_ = false;

    Expr* primary() {
        const Token& t = cur();
        switch (t.kind) {
        case Tok::IntLit: {
            Expr* e = ast_.newExpr(ExprKind::IntLit, t.loc);
            const auto r = std::from_chars(t.text.data(), t.text.data() + t.text.size(), e->intValue);
            if (r.ec != std::errc() || e->intValue > 2147483647)
                error(t.loc, "integer " + std::string(t.text) + " is too large (the maximum is 2147483647)");
            ++pos_;
            return e;
        }
        case Tok::RealLit: {
            Expr* e = ast_.newExpr(ExprKind::RealLit, t.loc);
            std::string_view digits = t.text;
            if (digits.back() == 'f' || digits.back() == 'd') {
                e->realSuffix = digits.back();
                digits.remove_suffix(1);
            }
            const auto r = tc::core::parseDouble(digits.data(), digits.data() + digits.size(), e->realValue);
            if (r.ec == std::errc::result_out_of_range) error(t.loc, "number " + std::string(t.text) + " is out of range");
            ++pos_;
            return e;
        }
        case Tok::StringLit: {
            Expr* e = ast_.newExpr(ExprKind::StringLit, t.loc);
            const std::string_view q = t.text.substr(1, t.text.size() - 2);
            for (std::size_t i = 0; i < q.size(); ++i) e->text += q[i] == '\\' && i + 1 < q.size() ? q[++i] : q[i];
            ++pos_;
            return e;
        }
        case Tok::True:
        case Tok::False: {
            Expr* e = ast_.newExpr(ExprKind::BoolLit, t.loc);
            e->boolValue = t.kind == Tok::True;
            ++pos_;
            return e;
        }
        case Tok::Ident: {
            Expr* e = ast_.newExpr(ExprKind::Name, t.loc);
            e->name = t.text;
            ++pos_;
            return e;
        }
        case Tok::LParen: {
            ++pos_;
            Expr* e = expression();
            expect(Tok::RParen);
            return e;
        }
        case Tok::Error: throw ParseError{};  // reported by the lexer
        default: error(t.loc, "expected an expression, found " + found());
        }
    }

    Diagnostics& diags_;
    std::vector<Token> toks_;
    std::size_t pos_ = 0;
    int depth_ = 0;
    Ast ast_;
};

}  // namespace

Ast parse(std::string_view source, Diagnostics& diags) { return Parser(source, diags).run(); }

}  // namespace tc::expr
