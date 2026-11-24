#pragma once

#include <string_view>
#include <vector>

#include "tc/expr/diagnostic.h"

namespace tc::expr {

enum class Tok {
    End,
    Error,  // a character the lexer couldn't use; already reported
    Ident,
    IntLit,
    RealLit,
    StringLit,  // "text", for param labels; the token text keeps the quotes and escapes
    // keywords
    If, Else, For, While, Break, Continue, Return, Let, True, False, Param, Input,
    // punctuation
    LParen, RParen, LBrace, RBrace, LBracket, RBracket, Comma, Semi, Dot, Question, Colon, At,
    // operators
    Plus, Minus, Star, StarStar, Slash, Percent, PlusPlus, MinusMinus,
    Assign, PlusAssign, MinusAssign, StarAssign, SlashAssign,
    Eq, Ne, Lt, Le, Gt, Ge, AndAnd, OrOr, Not,
};

// Source spelling of a token kind for error messages: "'('", "identifier", "end of input".
std::string_view tokName(Tok t);

struct Token {
    Tok kind = Tok::End;
    std::string_view text;  // points into the source
    SourceLoc loc;
};

// Splits source into tokens, always ending with Tok::End. Skips whitespace and // and /* */
// comments. Problems are reported to diags; the offending text becomes a Tok::Error token.
std::vector<Token> lex(std::string_view source, Diagnostics& diags);

}  // namespace tc::expr
