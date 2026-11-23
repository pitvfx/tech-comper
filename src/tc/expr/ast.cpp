#include "tc/expr/ast.h"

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

std::string list(std::string head, const std::vector<Expr*>& items) {
    for (const Expr* e : items) head += " " + dump(*e);
    return "(" + head + ")";
}

std::string opt(const Stmt* s) { return s ? dump(*s) : "_"; }
std::string opt(const Expr* e) { return e ? dump(*e) : "_"; }

}  // namespace

std::string dump(const Expr& e) {
    switch (e.kind) {
    case ExprKind::IntLit: return std::to_string(e.intValue);
    case ExprKind::RealLit: return realText(e.realValue);
    case ExprKind::BoolLit: return e.boolValue ? "true" : "false";
    case ExprKind::Name: return std::string(e.name);
    case ExprKind::Unary: return list(std::string(opSpelling(e.unaryOp)), e.operands);
    case ExprKind::Binary: return list(std::string(opSpelling(e.binaryOp)), e.operands);
    case ExprKind::Ternary: return list("?", e.operands);
    case ExprKind::Call: return list("call " + std::string(e.name), e.operands);
    case ExprKind::Member: return "(. " + dump(*e.operands[0]) + " " + std::string(e.name) + ")";
    case ExprKind::Index: return list("index", e.operands);
    }
    return "?";
}

std::string dump(const Stmt& s) {
    switch (s.kind) {
    case StmtKind::Block: {
        std::string out = "(block";
        for (const Stmt* c : s.body) out += " " + dump(*c);
        return out + ")";
    }
    case StmtKind::VarDecl:
        if (s.isLet) return "(let " + std::string(s.name) + " " + dump(*s.init) + ")";
        return "(decl " + typeName(s.declType) + " " + std::string(s.name) + " " + dump(*s.init) + ")";
    case StmtKind::Assign:
        return "(" + std::string(opSpelling(s.assignOp)) + " " + dump(*s.target) + " " + dump(*s.value) + ")";
    case StmtKind::IncDec: return std::string(s.delta > 0 ? "(++ " : "(-- ") + dump(*s.target) + ")";
    case StmtKind::ExprStmt: return "(expr " + dump(*s.value) + ")";
    case StmtKind::If:
        return "(if " + dump(*s.cond) + " " + dump(*s.thenStmt) + (s.elseStmt ? " " + dump(*s.elseStmt) : "") + ")";
    case StmtKind::For:
        return "(for " + opt(s.initStmt) + " " + opt(s.cond) + " " + opt(s.stepStmt) + " " + dump(*s.loopBody) + ")";
    case StmtKind::While: return "(while " + dump(*s.cond) + " " + dump(*s.loopBody) + ")";
    case StmtKind::Break: return "(break)";
    case StmtKind::Continue: return "(continue)";
    case StmtKind::Return: return "(return " + opt(s.value) + ")";
    }
    return "?";
}

}  // namespace tc::expr
