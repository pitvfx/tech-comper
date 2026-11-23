#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "tc/expr/diagnostic.h"
#include "tc/expr/types.h"

namespace tc::expr {

enum class ExprKind { IntLit, RealLit, BoolLit, Name, Unary, Binary, Ternary, Call, Member, Index };
enum class UnaryOp { Neg, Plus, Not };
enum class BinaryOp { Add, Sub, Mul, Div, Mod, Eq, Ne, Lt, Le, Gt, Ge, And, Or };

std::string_view opSpelling(UnaryOp op);
std::string_view opSpelling(BinaryOp op);

// One node type for all expressions; `kind` says which fields are used. Nodes are owned by the
// Ast and point at each other with raw pointers. Strings point into the source, which must
// outlive the Ast.
struct Expr {
    ExprKind kind = ExprKind::IntLit;
    SourceLoc loc;

    // IntLit / RealLit / BoolLit
    std::int64_t intValue = 0;
    double realValue = 0.0;
    bool boolValue = false;

    // Name: identifier. Call: callee name. Member: member name ("rgb", "x", "depth").
    std::string_view name;

    UnaryOp unaryOp = UnaryOp::Neg;
    BinaryOp binaryOp = BinaryOp::Add;

    // Unary: [operand]. Binary: [lhs, rhs]. Ternary: [cond, then, else]. Call: arguments.
    // Member: [object]. Index: [base, index].
    std::vector<Expr*> operands;

    // Filled in by sema.
    Type type;
};

enum class StmtKind { Block, VarDecl, Assign, IncDec, ExprStmt, If, For, While, Break, Continue, Return };
enum class AssignOp { Set, Add, Sub, Mul, Div };

std::string_view opSpelling(AssignOp op);

struct Stmt {
    StmtKind kind = StmtKind::Block;
    SourceLoc loc;

    std::vector<Stmt*> body;  // Block

    // VarDecl: `let name = init;` (isLet) or `<declType> name = init;`
    bool isLet = false;
    Type declType;
    std::string_view name;
    SourceLoc nameLoc;

    // Assign: target op= value. IncDec: target, delta (+1 / -1).
    // ExprStmt / Return: value. If / For / While: cond (For: null = always true).
    Expr* target = nullptr;
    AssignOp assignOp = AssignOp::Set;
    int delta = 0;
    Expr* value = nullptr;
    Expr* cond = nullptr;

    // VarDecl initialiser.
    Expr* init = nullptr;

    // If: thenStmt / elseStmt (null if none). For: initStmt, stepStmt (nullable), loopBody.
    // While: loopBody.
    Stmt* thenStmt = nullptr;
    Stmt* elseStmt = nullptr;
    Stmt* initStmt = nullptr;
    Stmt* stepStmt = nullptr;
    Stmt* loopBody = nullptr;

    // Filled in by sema: VarDecl -> unique variable id.
    int varId = -1;
};

// The parsed program: a Block of top-level statements (the kernel body).
struct Ast {
    std::deque<Expr> exprs;  // deque: stable addresses
    std::deque<Stmt> stmts;
    Stmt* root = nullptr;

    Expr* newExpr(ExprKind kind, SourceLoc loc) {
        Expr& e = exprs.emplace_back();
        e.kind = kind;
        e.loc = loc;
        return &e;
    }
    Stmt* newStmt(StmtKind kind, SourceLoc loc) {
        Stmt& s = stmts.emplace_back();
        s.kind = kind;
        s.loc = loc;
        return &s;
    }
};

// S-expression dump for tests and debugging: "(+ a (* b c))".
std::string dump(const Expr& e);
std::string dump(const Stmt& s);

}  // namespace tc::expr
