#include "tc/expr/ast.h"

#include "tc/expr/filters.h"

#include <cstdio>

namespace tc::expr {

std::string_view opSpelling(UnaryOp op) {
    switch (op) {
    case UnaryOp::Neg: return "-";
    case UnaryOp::Plus: return "+";
    case UnaryOp::Not: return "!";
    }
    return "?";
}

std::string_view opSpelling(BinaryOp op) {
    switch (op) {
    case BinaryOp::Add: return "+";
    case BinaryOp::Sub: return "-";
    case BinaryOp::Mul: return "*";
    case BinaryOp::Div: return "/";
    case BinaryOp::Mod: return "%";
    case BinaryOp::Eq: return "==";
    case BinaryOp::Ne: return "!=";
    case BinaryOp::Lt: return "<";
    case BinaryOp::Le: return "<=";
    case BinaryOp::Gt: return ">";
    case BinaryOp::Ge: return ">=";
    case BinaryOp::And: return "&&";
    case BinaryOp::Or: return "||";
    }
    return "?";
}

std::string_view opSpelling(AssignOp op) {
    switch (op) {
    case AssignOp::Set: return "=";
    case AssignOp::Add: return "+=";
    case AssignOp::Sub: return "-=";
    case AssignOp::Mul: return "*=";
    case AssignOp::Div: return "/=";
    }
    return "?";
}

namespace {

std::string realText(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.17g", v);
    std::string s = buf;
    if (s.find_first_of(".eEn") == std::string::npos) s += ".0";  // keep it visibly real
    return s;
}

}  // namespace

std::string dump(const Expr& e, bool types) {
    auto sub = [&](const Expr* o) { return dump(*o, types); };
    auto list = [&](std::string head, const std::vector<Expr*>& items) {
        if (types) head += ":" + typeName(e.type);
        for (const Expr* o : items) head += " " + sub(o);
        return "(" + head + ")";
    };
    auto leaf = [&](std::string text) { return types ? text + ":" + typeName(e.type) : text; };
    switch (e.kind) {
    case ExprKind::IntLit: return leaf(std::to_string(e.intValue));
    case ExprKind::RealLit: return leaf(realText(e.realValue));
    case ExprKind::BoolLit: return leaf(e.boolValue ? "true" : "false");
    case ExprKind::StringLit: return leaf("\"" + e.text + "\"");
    case ExprKind::Name: return leaf(std::string(e.name));
    case ExprKind::Unary: return list(std::string(opSpelling(e.unaryOp)), e.operands);
    case ExprKind::Binary: return list(std::string(opSpelling(e.binaryOp)), e.operands);
    case ExprKind::Ternary: return list("?", e.operands);
    case ExprKind::Call: return list("call " + std::string(e.name), e.operands);
    case ExprKind::Member: {
        std::string head = ".";
        if (types) head += ":" + typeName(e.type);
        return "(" + head + " " + sub(e.operands[0]) + " " + std::string(e.name) + ")";
    }
    case ExprKind::Index: return list("index", e.operands);
    case ExprKind::Convert: return list("conv", e.operands);
    case ExprKind::Construct: return list("make", e.operands);
    case ExprKind::Sample: {
        std::string head = "sample " + std::string(e.name);
        for (std::size_t i = 0; i < e.channels.size(); ++i) head += (i ? "," : " ") + e.channels[i];
        if (e.builtin > 0) head += " " + std::string(filterName(static_cast<Filter>(e.builtin)));
        return list(head, e.operands);
    }
    case ExprKind::AtFrame: return list(std::string(e.name) + "@", e.operands);
    case ExprKind::Output: {
        std::string head = "out";
        for (std::size_t i = 0; i < e.channels.size(); ++i) head += (i ? "," : " ") + e.channels[i];
        return list(head, e.operands);
    }
    }
    return "?";
}

std::string dump(const Stmt& s, bool types) {
    auto ex = [&](const Expr* e) { return e ? dump(*e, types) : std::string("_"); };
    auto st = [&](const Stmt* c) { return c ? dump(*c, types) : std::string("_"); };
    switch (s.kind) {
    case StmtKind::Block: {
        std::string out = "(block";
        for (const Stmt* c : s.body) out += " " + st(c);
        return out + ")";
    }
    case StmtKind::VarDecl:
        if (s.isLet) return "(let " + std::string(s.name) + " " + ex(s.init) + ")";
        if (s.arrayLength != 0) {
            std::string out = "(decl " + typeName(s.declType) + " " + std::string(s.name) + "[" +
                              (s.arrayLength > 0 ? std::to_string(s.arrayLength) : std::string()) + "]";
            for (const Expr* e : s.inits) out += " " + ex(e);
            return out + ")";
        }
        return "(decl " + typeName(s.declType) + " " + std::string(s.name) + " " + ex(s.init) + ")";
    case StmtKind::Assign:
        return "(" + std::string(opSpelling(s.assignOp)) + " " + ex(s.target) + " " + ex(s.value) + ")";
    case StmtKind::IncDec: return std::string(s.delta > 0 ? "(++ " : "(-- ") + ex(s.target) + ")";
    case StmtKind::ExprStmt: return "(expr " + ex(s.value) + ")";
    case StmtKind::If:
        return "(if " + ex(s.cond) + " " + st(s.thenStmt) + (s.elseStmt ? " " + st(s.elseStmt) : "") + ")";
    case StmtKind::For:
        return "(for " + st(s.initStmt) + " " + ex(s.cond) + " " + st(s.stepStmt) + " " + st(s.loopBody) + ")";
    case StmtKind::While: return "(while " + ex(s.cond) + " " + st(s.loopBody) + ")";
    case StmtKind::Break: return "(break)";
    case StmtKind::Continue: return "(continue)";
    case StmtKind::Return: return "(return " + ex(s.value) + ")";
    case StmtKind::FuncDef: return "(func " + std::to_string(s.func) + ")";
    case StmtKind::Reduce: {
        const char* op = s.reduction == core::Reduction::Sum ? "sum" : s.reduction == core::Reduction::Min ? "min" : "max";
        return std::string("(reduce ") + op + " " + ex(s.target) + " " + ex(s.value) + ")";
    }
    case StmtKind::Splat: {
        // builtin: the filter, plus ir::kSplatDepth (1 << 16) for depth-tested writes.
        std::string out = "(splat " + std::string(filterName(static_cast<Filter>(s.value->builtin & 0xffff)));
        if (s.value->builtin & (1 << 16)) out += " depth";
        for (const Expr* o : s.value->operands) out += " " + ex(o);
        return out + ")";
    }
    }
    return "?";
}

}  // namespace tc::expr
