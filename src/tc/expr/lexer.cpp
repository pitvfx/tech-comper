#include "tc/expr/lexer.h"

#include <cctype>
#include <string>

namespace tc::expr {

std::string_view tokName(Tok t) {
    switch (t) {
    case Tok::End: return "end of input";
    case Tok::Error: return "invalid text";
    case Tok::Ident: return "a name";
    case Tok::IntLit: return "an integer";
    case Tok::RealLit: return "a number";
    case Tok::If: return "'if'";
    case Tok::Else: return "'else'";
    case Tok::For: return "'for'";
    case Tok::While: return "'while'";
    case Tok::Break: return "'break'";
    case Tok::Continue: return "'continue'";
    case Tok::Return: return "'return'";
    case Tok::Let: return "'let'";
    case Tok::Param: return "'param'";
    case Tok::StringLit: return "a string";
    case Tok::Input: return "'input'";
    case Tok::True: return "'true'";
    case Tok::False: return "'false'";
    case Tok::LParen: return "'('";
    case Tok::RParen: return "')'";
    case Tok::LBrace: return "'{'";
    case Tok::RBrace: return "'}'";
    case Tok::LBracket: return "'['";
    case Tok::RBracket: return "']'";
    case Tok::Comma: return "','";
    case Tok::Semi: return "';'";
    case Tok::Dot: return "'.'";
    case Tok::Question: return "'?'";
    case Tok::Colon: return "':'";
    case Tok::At: return "'@'";
    case Tok::Plus: return "'+'";
    case Tok::Minus: return "'-'";
    case Tok::Star: return "'*'";
    case Tok::StarStar: return "'**'";
    case Tok::Slash: return "'/'";
    case Tok::Percent: return "'%'";
    case Tok::PlusPlus: return "'++'";
    case Tok::MinusMinus: return "'--'";
    case Tok::Assign: return "'='";
    case Tok::PlusAssign: return "'+='";
    case Tok::MinusAssign: return "'-='";
    case Tok::StarAssign: return "'*='";
    case Tok::SlashAssign: return "'/='";
    case Tok::Eq: return "'=='";
    case Tok::Ne: return "'!='";
    case Tok::Lt: return "'<'";
    case Tok::Le: return "'<='";
    case Tok::Gt: return "'>'";
    case Tok::Ge: return "'>='";
    case Tok::AndAnd: return "'&&'";
    case Tok::OrOr: return "'||'";
    case Tok::Not: return "'!'";
    }
    return "?";
}

namespace {

class Lexer {
public:
    Lexer(std::string_view src, Diagnostics& diags) : src_(src), diags_(diags) {}

    std::vector<Token> run() {
        std::vector<Token> out;
        for (;;) {
            skipSpaceAndComments();
            if (pos_ >= src_.size()) {
                out.push_back({Tok::End, {}, loc()});
                return out;
            }
            out.push_back(next());
        }
    }

private:
    SourceLoc loc() const { return {line_, static_cast<int>(pos_ - lineStart_) + 1}; }
    char peek(std::size_t ahead = 0) const { return pos_ + ahead < src_.size() ? src_[pos_ + ahead] : '\0'; }
    static bool isDigit(char c) { return c >= '0' && c <= '9'; }
    static bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
    static bool isIdentChar(char c) { return isIdentStart(c) || isDigit(c); }

    void advance() {
        if (src_[pos_] == '\n') {
            ++line_;
            lineStart_ = pos_ + 1;
        }
        ++pos_;
    }

    void skipSpaceAndComments() {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                advance();
            } else if (c == '/' && peek(1) == '/') {
                while (pos_ < src_.size() && src_[pos_] != '\n') advance();
            } else if (c == '/' && peek(1) == '*') {
                const SourceLoc start = loc();
                advance();
                advance();
                bool closed = false;
                while (pos_ < src_.size()) {
                    if (src_[pos_] == '*' && peek(1) == '/') {
                        advance();
                        advance();
                        closed = true;
                        break;
                    }
                    advance();
                }
                if (!closed) diags_.error(start, "comment starting here is never closed with '*/'");
            } else {
                return;
            }
        }
    }

    Token make(Tok kind, std::size_t start, SourceLoc at) const { return {kind, src_.substr(start, pos_ - start), at}; }

    Token next() {
        const SourceLoc at = loc();
        const std::size_t start = pos_;
        const char c = src_[pos_];

        if (isIdentStart(c)) {
            while (pos_ < src_.size() && isIdentChar(src_[pos_])) advance();
            return make(keyword(src_.substr(start, pos_ - start)), start, at);
        }
        if (isDigit(c) || (c == '.' && isDigit(peek(1)))) return number(start, at);

        advance();
        auto two = [&](char second, Tok ifTwo, Tok ifOne) {
            if (peek() == second) {
                advance();
                return make(ifTwo, start, at);
            }
            return make(ifOne, start, at);
        };
        switch (c) {
        case '(': return make(Tok::LParen, start, at);
        case ')': return make(Tok::RParen, start, at);
        case '{': return make(Tok::LBrace, start, at);
        case '}': return make(Tok::RBrace, start, at);
        case '[': return make(Tok::LBracket, start, at);
        case ']': return make(Tok::RBracket, start, at);
        case ',': return make(Tok::Comma, start, at);
        case ';': return make(Tok::Semi, start, at);
        case '.': return make(Tok::Dot, start, at);
        case '?': return make(Tok::Question, start, at);
        case '@': return make(Tok::At, start, at);
        case '"': {  // "text" with \" and \\ escapes, on one line
            while (pos_ < src_.size() && src_[pos_] != '"' && src_[pos_] != '\n') {
                if (src_[pos_] == '\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] != '\n') advance();
                advance();
            }
            if (pos_ >= src_.size() || src_[pos_] != '"') {
                diags_.error(at, "this string isn't closed with '\"' on its line");
                return make(Tok::Error, start, at);
            }
            advance();
            return make(Tok::StringLit, start, at);
        }
        case ':': return make(Tok::Colon, start, at);
        case '%': return make(Tok::Percent, start, at);
        case '*':
            if (peek() == '*') return advance(), make(Tok::StarStar, start, at);
            return two('=', Tok::StarAssign, Tok::Star);
        case '/': return two('=', Tok::SlashAssign, Tok::Slash);
        case '=': return two('=', Tok::Eq, Tok::Assign);
        case '!': return two('=', Tok::Ne, Tok::Not);
        case '<': return two('=', Tok::Le, Tok::Lt);
        case '>': return two('=', Tok::Ge, Tok::Gt);
        case '+':
            if (peek() == '+') return advance(), make(Tok::PlusPlus, start, at);
            return two('=', Tok::PlusAssign, Tok::Plus);
        case '-':
            if (peek() == '-') return advance(), make(Tok::MinusMinus, start, at);
            return two('=', Tok::MinusAssign, Tok::Minus);
        case '&':
            if (peek() == '&') return advance(), make(Tok::AndAnd, start, at);
            diags_.error(at, "'&' isn't supported; use '&&' for logical and");
            return make(Tok::Error, start, at);
        case '|':
            if (peek() == '|') return advance(), make(Tok::OrOr, start, at);
            diags_.error(at, "'|' isn't supported; use '||' for logical or");
            return make(Tok::Error, start, at);
        default: break;
        }
        // Consume a whole UTF-8 sequence so the message shows the character, not a byte of it.
        while (pos_ < src_.size() && (static_cast<unsigned char>(src_[pos_]) & 0xC0) == 0x80) advance();
        diags_.error(at, "unexpected character '" + std::string(src_.substr(start, pos_ - start)) + "'");
        return make(Tok::Error, start, at);
    }

    // 12, 1.5, .5, 1., 1e30, 2.5e-3. A '.', exponent, or both make it a real literal. A real can
    // end in 'f' (float) or 'd' (double): 1.0f, 1.f, 2.5e-3d.
    Token number(std::size_t start, SourceLoc at) {
        bool real = false;
        while (isDigit(peek())) advance();
        // "1.x" is an int followed by a member access, but "1.e5" is a real.
        const bool exponentAfterDot = (peek(1) == 'e' || peek(1) == 'E') &&
                                      (isDigit(peek(2)) || ((peek(2) == '+' || peek(2) == '-') && isDigit(peek(3))));
        const bool suffixAfterDot = (peek(1) == 'f' || peek(1) == 'd') && !isIdentChar(peek(2));
        if (peek() == '.' && (!isIdentStart(peek(1)) || exponentAfterDot || suffixAfterDot)) {
            real = true;
            advance();
            while (isDigit(peek())) advance();
        }
        if (peek() == 'e' || peek() == 'E') {
            const std::size_t digitAt = (peek(1) == '+' || peek(1) == '-') ? 2 : 1;
            if (isDigit(peek(digitAt))) {
                real = true;
                for (std::size_t i = 0; i < digitAt; ++i) advance();
                while (isDigit(peek())) advance();
            } else {
                advance();
                diags_.error(at, "number has an exponent 'e' without digits after it");
                return make(Tok::Error, start, at);
            }
        }
        if (real && (peek() == 'f' || peek() == 'd') && !isIdentChar(peek(1))) advance();
        if (isIdentStart(peek())) {
            while (isIdentChar(peek())) advance();
            diags_.error(at, "invalid number '" + std::string(src_.substr(start, pos_ - start)) + "'");
            return make(Tok::Error, start, at);
        }
        return make(real ? Tok::RealLit : Tok::IntLit, start, at);
    }

    static Tok keyword(std::string_view s) {
        if (s == "if") return Tok::If;
        if (s == "else") return Tok::Else;
        if (s == "for") return Tok::For;
        if (s == "while") return Tok::While;
        if (s == "break") return Tok::Break;
        if (s == "continue") return Tok::Continue;
        if (s == "return") return Tok::Return;
        if (s == "let") return Tok::Let;
        if (s == "param") return Tok::Param;
        if (s == "input") return Tok::Input;
        if (s == "true") return Tok::True;
        if (s == "false") return Tok::False;
        return Tok::Ident;
    }

    std::string_view src_;
    Diagnostics& diags_;
    std::size_t pos_ = 0, lineStart_ = 0;
    int line_ = 1;
};

}  // namespace

std::vector<Token> lex(std::string_view source, Diagnostics& diags) { return Lexer(source, diags).run(); }

}  // namespace tc::expr
