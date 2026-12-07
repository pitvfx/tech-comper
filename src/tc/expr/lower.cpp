#include "tc/expr/lower.h"

#include "tc/expr/camera.h"

#include <algorithm>
#include <cassert>
#include <map>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace tc::expr {

using namespace ir;

namespace {

class Lowering {
public:
    Lowering(const Ast& ast, const HostInterface& host) : ast_(ast), kind_(host.kind), numInputs_(host.numInputs()) {
        f_.inputNames = host.inputs;
        for (const UniformDecl& u : host.uniforms) f_.uniformNames.push_back(u.name);
    }

    Function run() {
        entry_ = newBlock();
        seal(entry_);
        cur_ = entry_;
        // Output channels start at input A's value at this pixel (0 without an input). Where
        // every path overwrites a channel before reading it, DCE drops the read.
        for (const Ast::OutputChannel& o : ast_.outputs) {
            f_.outputs.push_back(o.name);
            ValueId init;
            if (numInputs_ > 0) {
                const std::int32_t site = static_cast<std::int32_t>(f_.samples.size());
                ir::SampleRef ref;
                ref.channels = {o.name};
                f_.samples.push_back(std::move(ref));
                init = emit(Op::Sample, Type::floatType(),
                            {entryValue(Op::Builtin, Type::intType(), static_cast<std::int32_t>(BuiltinVar::X)),
                             entryValue(Op::Builtin, Type::intType(), static_cast<std::int32_t>(BuiltinVar::Y))},
                            {}, site);
            } else {
                init = constZero(Type::floatType());
            }
            writeVar(o.var, entry_, init);
        }
        stmt(ast_.root);
        // Falling off the end returns `out` as it is.
        if (kind_ == KernelKind::Splat) emit(Op::Ret, Type::voidType(), {}, {});
        else emitOutRet({});
        removeUnreachable();
        return compact();
    }

private:
    // ---- blocks, instructions, constants ---------------------------------------------------

    BlockId newBlock() {
        f_.blocks.emplace_back();
        defs_.emplace_back();
        sealed_.push_back(false);
        incomplete_.emplace_back();
        return static_cast<BlockId>(f_.blocks.size() - 1);
    }

    ValueId newInst(Op op, Type type, std::vector<ValueId> operands, SourceLoc loc) {
        Inst i;
        i.op = op;
        i.type = type;
        i.operands = std::move(operands);
        for (ValueId& o : i.operands) o = liveValue(o);
        i.loc = loc;
        f_.insts.push_back(std::move(i));
        dead_.push_back(false);
        replacedBy_.push_back(kNone);
        return static_cast<ValueId>(f_.insts.size() - 1);
    }

    ValueId emit(Op op, Type type, std::vector<ValueId> operands, SourceLoc loc, std::int32_t imm = 0) {
        const ValueId v = newInst(op, type, std::move(operands), loc);
        f_[v].imm = imm;
        f_[v].block = cur_;
        f_.blocks[cur_].insts.push_back(v);
        return v;
    }

    // Values that depend on nothing (constants, built-ins, plain uniforms) live at the start of
    // the entry block, deduplicated, so they dominate every use.
    ValueId entryValue(Op op, Type type, std::int32_t imm, const std::vector<double>* comps = nullptr) {
        std::vector<double> key{static_cast<double>(op), static_cast<double>(type.scalar), double(type.rows),
                                double(type.cols), double(imm)};
        if (comps) key.insert(key.end(), comps->begin(), comps->end());
        if (auto it = pool_.find(key); it != pool_.end()) return it->second;
        if (op == Op::Const) {
            imm = static_cast<std::int32_t>(f_.constants.size());
            f_.constants.insert(f_.constants.end(), comps->begin(), comps->end());
        }
        const ValueId v = newInst(op, type, {}, {});
        f_[v].imm = imm;
        f_[v].block = entry_;
        entryPrefix_.push_back(v);
        pool_.emplace(std::move(key), v);
        return v;
    }

    ValueId constant(Type type, std::vector<double> comps) {
        // Store exactly what the type holds: a float literal is rounded to float once, here.
        for (double& c : comps) {
            if (type.scalar == Scalar::Float) c = static_cast<double>(static_cast<float>(c));
            if (type.scalar == Scalar::Int) c = static_cast<double>(static_cast<std::int32_t>(c));
            if (type.scalar == Scalar::Bool) c = c != 0 ? 1.0 : 0.0;
        }
        return entryValue(Op::Const, type, 0, &comps);
    }
    ValueId constZero(Type type) { return constant(type, std::vector<double>(static_cast<std::size_t>(type.components()), 0.0)); }

    void addPred(BlockId target, BlockId pred) { f_.blocks[target].preds.push_back(pred); }

    void emitBr(BlockId target) {
        const ValueId v = emit(Op::Br, Type::voidType(), {}, {});
        f_[v].target[0] = target;
        addPred(target, cur_);
    }
    void emitCondBr(ValueId cond, BlockId t, BlockId e) {
        const ValueId v = emit(Op::CondBr, Type::voidType(), {cond}, {});
        f_[v].target[0] = t;
        f_[v].target[1] = e;
        addPred(t, cur_);
        addPred(e, cur_);
    }
    // Gather kernels: Ret with each output channel's current value.
    void emitOutRet(SourceLoc loc) {
        std::vector<ValueId> outs;
        for (const Ast::OutputChannel& o : ast_.outputs) outs.push_back(readVar(o.var, cur_));
        emit(Op::Ret, Type::voidType(), std::move(outs), loc);
    }

    // Writes value v (float, or vecN with one component per variable) to output variables.
    void writeOutputs(const std::vector<int>& vars, ValueId v, SourceLoc loc) {
        if (vars.size() == 1) {
            writeVar(vars[0], cur_, v);
            return;
        }
        // vecN(a, b, ...) of scalars, or one scalar splatted: write the parts, no extracts.
        const Inst& I = f_[v];
        if (I.op == Op::Construct && I.operands.size() == vars.size()) {
            const std::vector<ValueId> parts = I.operands;
            for (std::size_t i = 0; i < vars.size(); ++i) writeVar(vars[i], cur_, parts[i]);
            return;
        }
        if (I.op == Op::Convert && f_[I.operands[0]].type == Type::floatType()) {
            const ValueId s = I.operands[0];
            for (int var : vars) writeVar(var, cur_, s);
            return;
        }
        for (std::size_t i = 0; i < vars.size(); ++i)
            writeVar(vars[i], cur_, emit(Op::Extract, Type::floatType(), {v}, loc, packSwizzle({static_cast<int>(i)})));
    }

    int outVarOf(const std::string& name) const {
        for (const Ast::OutputChannel& o : ast_.outputs)
            if (o.name == name) return o.var;
        assert(false && "output channel not registered by sema");
        return -1;
    }

    // After return/break/continue: following code goes to a fresh block with no predecessors,
    // dropped as unreachable at the end.
    void startUnreachable() {
        cur_ = newBlock();
        seal(cur_);
    }

    // ---- SSA construction (Braun et al.) ---------------------------------------------------

    void writeVar(int var, BlockId b, ValueId v) { defs_[b][var] = v; }

    // A value removed by tryRemoveTrivialPhi stands for what replaced it (ids held across reads
    // and seals may have gone since).
    ValueId liveValue(ValueId v) const {
        while (v != kNone && v < dead_.size() && dead_[v] && replacedBy_[v] != kNone) v = replacedBy_[v];
        return v;
    }

    ValueId readVar(int var, BlockId b) {
        if (auto it = defs_[b].find(var); it != defs_[b].end()) return liveValue(it->second);
        return readVarRecursive(var, b);
    }

    ValueId readVarRecursive(int var, BlockId b) {
        const Type t = ast_.varTypes[static_cast<std::size_t>(var)];
        ValueId v;
        const auto& preds = f_.blocks[b].preds;
        if (!sealed_[b]) {
            v = newPhi(b, t);
            incomplete_[b].push_back({var, v});
        } else if (preds.size() == 1) {
            v = readVar(var, preds[0]);
        } else if (preds.empty()) {
            v = constZero(t);  // unreachable block: any value will do
        } else {
            v = newPhi(b, t);
            writeVar(var, b, v);  // break cycles through loops
            v = addPhiOperands(var, v);
        }
        writeVar(var, b, v);
        return v;
    }

    ValueId newPhi(BlockId b, Type t) {
        const ValueId v = newInst(Op::Phi, t, {}, {});
        f_[v].block = b;
        auto& insts = f_.blocks[b].insts;
        insts.insert(insts.begin(), v);  // phis go first
        return v;
    }

    ValueId addPhiOperands(int var, ValueId phi) {
        const BlockId b = f_[phi].block;
        for (BlockId p : f_.blocks[b].preds) {
            const ValueId op = readVar(var, p);
            f_[phi].operands.push_back(op);
        }
        return tryRemoveTrivialPhi(phi);
    }

    // A phi whose operands are all the same value (or itself) is that value.
    ValueId tryRemoveTrivialPhi(ValueId phi) {
        ValueId same = kNone;
        for (ValueId op : f_[phi].operands) {
            if (op == same || op == phi) continue;
            if (same != kNone) return phi;  // merges at least two values: not trivial
            same = op;
        }
        if (same == kNone) same = constZero(f_[phi].type);  // unreachable, or only self references
        std::vector<ValueId> users;
        for (ValueId u = 0; u < f_.insts.size(); ++u) {
            if (dead_[u] || u == phi) continue;
            const auto& ops = f_[u].operands;
            if (std::find(ops.begin(), ops.end(), phi) != ops.end()) users.push_back(u);
        }
        replaceAllUses(phi, same);
        for (ValueId u : users)
            if (f_[u].op == Op::Phi && !dead_[u]) tryRemoveTrivialPhi(u);
        // `same` may itself have gone just now: a phi that used `phi` (a cycle through a loop)
        // became trivial once `phi` was replaced by it. What replaced it is the value.
        return liveValue(same);
    }

    void replaceAllUses(ValueId from, ValueId to) {
        for (ValueId u = 0; u < f_.insts.size(); ++u) {
            if (dead_[u]) continue;
            for (ValueId& op : f_[u].operands)
                if (op == from) op = to;
        }
        for (auto& block : defs_)
            for (auto& [var, v] : block)
                if (v == from) v = to;
        for (auto& list : incomplete_)
            for (auto& [var, v] : list)
                if (v == from) v = to;
        dead_[from] = true;
        replacedBy_[from] = to;
        auto& insts = f_.blocks[f_[from].block].insts;
        insts.erase(std::remove(insts.begin(), insts.end(), from), insts.end());
    }

    void seal(BlockId b) {
        // addPhiOperands may add entries (recursive reads), so iterate by index over a copy.
        const auto pending = incomplete_[b];
        incomplete_[b].clear();
        sealed_[b] = true;
        for (const auto& [var, phi] : pending)
            if (!dead_[phi]) addPhiOperands(var, phi);
    }

    // ---- statements ------------------------------------------------------------------------

    struct LoopTargets {
        BlockId continueTo, breakTo;
    };
    struct CallTarget {
        BlockId exit;
        int returnVar;
    };
    std::vector<CallTarget> calls_;  // inlined user functions being lowered, innermost last
    // Per inlined call, innermost last: the array each array parameter names, a uniform array
    // (localLength 0: id is the uniform) or a local one (id is its first variable).
    struct ArrayAlias {
        int id = -1;
        int localLength = 0;
    };
    std::vector<std::vector<ArrayAlias>> arrayAliases_;
    // Per inlined call, the input each input parameter names: input `first` (index kNone), or one of
    // inputs first .. first + length - 1 picked by `index` at run time (length 0: none, reads 0);
    // an input array parameter: the array's inputs first .. first + length - 1.
    struct InputAlias {
        int first = -1;
        int length = 0;
        ValueId index = kNone;
    };
    std::vector<std::vector<InputAlias>> inputAliases_;

    // An element of inputs first .. first + length - 1: a constant index picks it now.
    InputAlias inputElement(int first, int length, ValueId index) {
        if (f_[index].op == Op::Const && f_[index].type == Type::intType()) {
            const double k = f_.constants[static_cast<std::size_t>(f_[index].imm)];
            if (k >= 0 && k < length) return {first + static_cast<int>(k), 0, kNone};
            return {first, 0, index};  // out of range: reads 0
        }
        return {first, length, index};
    }
    // An argument for an input parameter (sema's inputArgument), in the caller's frame.
    InputAlias inputArgument(const Expr* a, bool array) {
        const InputAlias* caller = a->ref == NameRef::InputParam ? &inputAliases_.back()[static_cast<std::size_t>(a->refIndex)] : nullptr;
        const int first = caller ? caller->first : a->refIndex;
        const int length = caller ? caller->length : a->arrayLength;
        if (a->kind == ExprKind::Index) return inputElement(first, length, expr(a->operands[1]));
        if (caller) return *caller;
        return array ? InputAlias{first, length, kNone} : InputAlias{first, 0, kNone};
    }
    // What a read or connected() through input parameter k names (elementIndex: p[i] of an array one).
    InputAlias inputParam(int k, const Expr* elementIndex) {
        const InputAlias a = inputAliases_.back()[static_cast<std::size_t>(k)];
        return elementIndex ? inputElement(a.first, a.length, expr(elementIndex)) : a;
    }

    // ---- local arrays: per pixel storage (Op::Load / Op::Store, indices clamp) ----------------

    // The array (Function::arrays) a declaration's variable id stands for, per lowering of the
    // declaration (an inlined function's array is a new one at each call).
    std::unordered_map<int, std::int32_t> arrayOf_;

    // ---- structs: a value per field (sema made a struct variable's fields consecutive variables) --

    std::vector<ValueId> readStruct(int var, Type t) {
        std::vector<ValueId> v;
        for (int k = 0; k < ast_.leafCount(t); ++k) v.push_back(readVar(var + k, cur_));
        return v;
    }
    void writeStruct(int var, const std::vector<ValueId>& v) {
        for (std::size_t k = 0; k < v.size(); ++k) writeVar(var + static_cast<int>(k), cur_, v[k]);
    }
    std::vector<ValueId> zeroStruct(Type t) {
        std::vector<Type> leaves;
        ast_.structLeaves(t, leaves);
        std::vector<ValueId> v;
        for (Type l : leaves) v.push_back(constZero(l));
        return v;
    }
    // A struct-typed expression's leaves (Ast::structLeaves): a variable, Hit(...), ?: (a select
    // per leaf), a function's result, or a struct field of another struct value.
    std::vector<ValueId> exprStruct(const Expr* e) {
        switch (e->kind) {
        case ExprKind::Name: return readStruct(e->refIndex, e->type);
        case ExprKind::Construct: {
            std::vector<ValueId> v;
            for (const Expr* a : e->operands) {
                if (!a->type.isStruct()) {
                    v.push_back(expr(a));
                    continue;
                }
                const std::vector<ValueId> f = exprStruct(a);
                v.insert(v.end(), f.begin(), f.end());
            }
            return v;
        }
        case ExprKind::Ternary: {
            const ValueId c = expr(e->operands[0]);
            const std::vector<ValueId> a = exprStruct(e->operands[1]), b = exprStruct(e->operands[2]);
            std::vector<Type> leaves;
            ast_.structLeaves(e->type, leaves);
            std::vector<ValueId> v;
            for (std::size_t k = 0; k < a.size(); ++k) v.push_back(emit(Op::Select, leaves[k], {c, a[k], b[k]}, e->loc));
            return v;
        }
        case ExprKind::Call: {
            (void)expr(e);  // inlined: the result is in the function's return variables
            return readStruct(ast_.functions[static_cast<std::size_t>(e->refIndex)].returnVar, e->type);
        }
        case ExprKind::Index: {  // an element of an array of structs: an array per leaf
            const ValueId idx = expr(e->operands[1]);
            const int var = elementVar(e);
            std::vector<Type> leaves;
            ast_.structLeaves(e->type, leaves);
            std::vector<ValueId> v;
            for (std::size_t k = 0; k < leaves.size(); ++k) v.push_back(readElement(var + static_cast<int>(k), idx, leaves[k], e->loc));
            return v;
        }
        case ExprKind::Member: {  // a struct field of a struct value that isn't a variable
            const std::vector<ValueId> all = exprStruct(e->operands[0]);
            const auto first = all.begin() + ast_.fieldOffset(e->operands[0]->type, e->refIndex);
            return std::vector<ValueId>(first, first + ast_.leafCount(e->type));
        }
        default: throw std::logic_error("lower: a struct value of an unexpected kind");
        }
    }

    // The local array variable an element (Index) reads: its own, or the one an array parameter's
    // call passed.
    int elementVar(const Expr* e) const {
        if (e->ref == NameRef::Local) return e->refIndex;
        if (e->ref == NameRef::ArrayParam) {
            const ArrayAlias a = arrayAliases_.back()[static_cast<std::size_t>(e->refIndex)];
            if (a.localLength > 0) return a.id;
        }
        throw std::logic_error("lower: a struct element of something that isn't a local array");
    }
    // An lvalue under a local array's element: hs[i], hs[i].p, hs[i].p.x. The element (null if it
    // isn't one), the target's first leaf counted from the element's, its type, and a component.
    struct ElementTarget {
        const Expr* element = nullptr;
        int offset = 0;
        int component = -1;
        Type type;
    };
    ElementTarget elementTarget(const Expr* t) const {
        ElementTarget r;
        if (t->kind == ExprKind::Member && t->ref != NameRef::StructField) {
            r.component = t->components[0];
            t = t->operands[0];
        }
        r.type = t->type;
        for (; t->kind == ExprKind::Member && t->ref == NameRef::StructField; t = t->operands[0])
            r.offset += ast_.fieldOffset(t->operands[0]->type, t->refIndex);
        if (t->kind == ExprKind::Index) r.element = t;
        return r;
    }
    // A struct-typed target gets the leaves v: a struct variable, or (a struct field of) an element.
    void assignStruct(const Expr* t, const std::vector<ValueId>& v, SourceLoc loc, ValueId index = kNone) {
        if (t->kind == ExprKind::Name) return writeStruct(t->refIndex, v);
        const ElementTarget et = elementTarget(t);
        const ValueId idx = index != kNone ? index : expr(et.element->operands[1]);
        std::vector<Type> leaves;
        ast_.structLeaves(et.type, leaves);
        for (std::size_t k = 0; k < v.size(); ++k)
            writeElement(et.element->refIndex + et.offset + static_cast<int>(k), idx, v[k], -1, leaves[k], loc);
    }

    // Arrays longer than this without a list are filled by a loop (one store per element took
    // ~0.5 s to compile at 16384 elements), shorter ones by a store each (constant indices that
    // LLVM's SROA keeps in registers).
    static constexpr int kUnrolledFill = 64;
    // for (i = 0; i < n; ++i) array[i] = v, built directly (the counter is no source variable).
    void fillArray(std::int32_t array, int n, ValueId v, SourceLoc loc) {
        const Type it = Type::intType();
        const ValueId zero = constant(it, {0.0}), one = constant(it, {1.0}), count = constant(it, {double(n)});
        const BlockId header = newBlock(), body = newBlock(), exit = newBlock();
        emitBr(header);
        cur_ = header;
        const ValueId i = newPhi(header, it);
        emitCondBr(emit(Op::Lt, Type::boolType(), {i, count}, loc), body, exit);
        seal(body);
        cur_ = body;
        emit(Op::Store, Type::voidType(), {i, v}, loc, array);
        const ValueId next = emit(Op::Add, it, {i, one}, loc);
        emitBr(header);
        f_[i].operands = {zero, next};  // Block::preds order: the entry, then the body
        seal(header);
        seal(exit);
        cur_ = exit;
    }

    ValueId readElement(int var, ValueId idx, Type t, SourceLoc loc) {
        return emit(Op::Load, t, {idx}, loc, arrayOf_.at(var));
    }
    // Writes v to element idx or, with component >= 0, to that component of it.
    void writeElement(int var, ValueId idx, ValueId v, int component, Type t, SourceLoc loc) {
        const std::int32_t a = arrayOf_.at(var);
        if (component >= 0) v = emit(Op::Insert, t, {emit(Op::Load, t, {idx}, loc, a), v}, loc, component);
        emit(Op::Store, Type::voidType(), {idx, v}, loc, a);
    }

    void stmt(const Stmt* s) {
        switch (s->kind) {
        case StmtKind::Block:
            for (const Stmt* c : s->body) stmt(c);
            return;
        case StmtKind::VarDecl:
            if (s->arrayLength > 0) {  // a new array; every element its value from the list, or 0
                std::vector<Type> leaves;  // an array of structs is an array per leaf
                ast_.structLeaves(s->declType, leaves);
                std::vector<std::vector<ValueId>> vals;  // per element, its leaves
                for (int k = 0; k < s->arrayLength; ++k) {
                    if (s->inits.empty()) vals.push_back(s->declType.isStruct() ? zeroStruct(s->declType) : std::vector<ValueId>{constZero(s->declType)});
                    else if (s->declType.isStruct()) vals.push_back(exprStruct(s->inits[static_cast<std::size_t>(k)]));
                    else vals.push_back({expr(s->inits[static_cast<std::size_t>(k)])});
                }
                for (std::size_t l = 0; l < leaves.size(); ++l) {
                    const int var = s->varId + static_cast<int>(l);
                    arrayOf_[var] = static_cast<std::int32_t>(f_.arrays.size());
                    f_.arrays.push_back(ir::LocalArray{leaves[l], s->arrayLength});
                    if (s->inits.empty() && s->arrayLength > kUnrolledFill) {  // a loop: compile time stays flat
                        fillArray(arrayOf_[var], s->arrayLength, vals[0][l], s->loc);
                        continue;
                    }
                    for (int k = 0; k < s->arrayLength; ++k)
                        emit(Op::Store, Type::voidType(), {constant(Type::intType(), {double(k)}), vals[static_cast<std::size_t>(k)][l]}, s->loc, arrayOf_[var]);
                }
                return;
            }
            if (s->init->type.isStruct()) return writeStruct(s->varId, exprStruct(s->init));
            writeVar(s->varId, cur_, expr(s->init));
            return;
        case StmtKind::Assign: {
            if (s->value->type.isStruct()) return assignStruct(s->target, exprStruct(s->value), s->loc);  // a struct variable or element
            const ValueId v = expr(s->value);
            assignTo(s->target, v, s->loc);
            return;
        }
        case StmtKind::If: {
            const ValueId c = expr(s->cond);
            const BlockId thenB = newBlock(), merge = newBlock();
            const BlockId elseB = s->elseStmt ? newBlock() : merge;
            emitCondBr(c, thenB, elseB);
            seal(thenB);
            cur_ = thenB;
            stmt(s->thenStmt);
            emitBr(merge);
            if (s->elseStmt) {
                seal(elseB);
                cur_ = elseB;
                stmt(s->elseStmt);
                emitBr(merge);
            }
            seal(merge);
            cur_ = merge;
            return;
        }
        case StmtKind::While:
        case StmtKind::For: {
            const bool isFor = s->kind == StmtKind::For;
            if (isFor && s->initStmt) stmt(s->initStmt);
            const BlockId header = newBlock(), body = newBlock(), exit = newBlock();
            const BlockId latch = isFor ? newBlock() : header;
            emitBr(header);
            cur_ = header;
            const ValueId c = s->cond ? expr(s->cond) : constant(Type::boolType(), {1.0});
            emitCondBr(c, body, exit);
            seal(body);
            loops_.push_back({latch, exit});
            cur_ = body;
            stmt(s->loopBody);
            emitBr(latch);
            loops_.pop_back();
            if (isFor) {
                seal(latch);
                cur_ = latch;
                if (s->stepStmt) stmt(s->stepStmt);
                emitBr(header);
            }
            seal(header);
            seal(exit);
            cur_ = exit;
            return;
        }
        case StmtKind::Break:
            emitBr(loops_.back().breakTo);
            startUnreachable();
            return;
        case StmtKind::Continue:
            emitBr(loops_.back().continueTo);
            startUnreachable();
            return;
        case StmtKind::Return:
            if (!calls_.empty()) {  // from an inlined function: its result, then its exit
                if (s->value && calls_.back().returnVar >= 0) {
                    if (s->value->type.isStruct()) writeStruct(calls_.back().returnVar, exprStruct(s->value));
                    else writeVar(calls_.back().returnVar, cur_, expr(s->value));
                }
                emitBr(calls_.back().exit);
                startUnreachable();
                return;
            }
            if (kind_ == KernelKind::Splat) {
                emit(Op::Ret, Type::voidType(), {}, s->loc);
            } else {
                // `return v;` = `out = v; return;` (sema made v a vec4)
                if (s->value)
                    writeOutputs({outVarOf("rgba.red"), outVarOf("rgba.green"), outVarOf("rgba.blue"), outVarOf("rgba.alpha")},
                                 expr(s->value), s->loc);
                emitOutRet(s->loc);
            }
            startUnreachable();
            return;
        case StmtKind::Splat: {
            // [px, py, weight, z], then every output channel's value as double: out as it is, with
            // rgba from the vec4 value when one was given.
            const auto& ops = s->value->operands;
            std::vector<ValueId> args;
            for (std::size_t k = 0; k < 4; ++k) args.push_back(expr(ops[k]));
            const ValueId value = ops.size() > 4 ? expr(ops[4]) : kNone;
            static constexpr std::string_view kRgba[] = {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
            for (const Ast::OutputChannel& o : ast_.outputs) {
                int c = -1;
                for (int i = 0; i < 4; ++i)
                    if (o.name == kRgba[i]) c = i;
                if (value != kNone && c >= 0)
                    args.push_back(emit(Op::Extract, Type::doubleType(), {value}, s->loc, packSwizzle({c})));
                else
                    args.push_back(emit(Op::Convert, Type::doubleType(), {readVar(o.var, cur_)}, s->loc));
            }
            emit(Op::Splat, Type::voidType(), std::move(args), s->loc, s->value->builtin);
            return;
        }
        case StmtKind::FuncDef: return;  // inlined where called
        case StmtKind::ExprStmt:         // sema allows only calls of user functions here
            expr(s->value);
            return;
        case StmtKind::IncDec:  // rewritten to Assign by sema
            assert(false && "unexpected statement after sema");
            return;
        }
    }

    // ---- expressions -----------------------------------------------------------------------

    ValueId expr(const Expr* e) {
        switch (e->kind) {
        case ExprKind::IntLit: return constant(e->type, {static_cast<double>(e->intValue)});
        case ExprKind::RealLit: return constant(e->type, {e->realValue});
        case ExprKind::BoolLit: return constant(e->type, {e->boolValue ? 1.0 : 0.0});
        case ExprKind::StringLit: throw std::logic_error("lower: text reached lowering (sema rewrites colour calls)");
        case ExprKind::Name:
            switch (e->ref) {
            case NameRef::Local: return readVar(e->refIndex, cur_);
            case NameRef::Builtin: return entryValue(Op::Builtin, e->type, e->refIndex);
            case NameRef::Uniform: return entryValue(Op::Uniform, e->type, e->refIndex);
            case NameRef::InputParam: {
                if (e->builtin == 0)  // p.length
                    return constant(Type::intType(), {double(inputAliases_.back()[static_cast<std::size_t>(e->refIndex)].length)});
                return connectedOf(inputParam(e->refIndex, e->arrayIndex), e->loc);
            }
            default: assert(false && "unresolved name"); return kNone;
            }
        case ExprKind::Unary: {
            const ValueId v = expr(e->operands[0]);
            if (e->unaryOp == UnaryOp::Plus) return v;
            return emit(e->unaryOp == UnaryOp::Neg ? Op::Neg : Op::Not, e->type, {v}, e->loc);
        }
        case ExprKind::Binary: return binary(e);
        case ExprKind::Ternary: {
            const ValueId c = expr(e->operands[0]);
            const ValueId a = expr(e->operands[1]);
            const ValueId b = expr(e->operands[2]);
            return emit(Op::Select, e->type, {c, a, b}, e->loc);
        }
        case ExprKind::Call: {
            std::vector<ValueId> args;
            const FuncDecl* uf = e->ref == NameRef::Function ? &ast_.functions[static_cast<std::size_t>(e->refIndex)] : nullptr;
            std::vector<std::vector<ValueId>> structArgs(e->operands.size());
            for (std::size_t i = 0; i < e->operands.size(); ++i) {  // array arguments are no values
                if (uf && (uf->params[i].arrayLength > 0 || uf->params[i].input)) args.push_back(kNone);
                else if (uf && uf->params[i].type.isStruct()) {
                    args.push_back(kNone);
                    if (uf->params[i].mode != FuncDecl::Mode::Out) structArgs[i] = exprStruct(e->operands[i]);
                } else args.push_back(expr(e->operands[i]));
            }
            if (e->ref == NameRef::Function) return inlineCall(e, args, structArgs);
            if (e->builtin == static_cast<int>(BuiltinFn::Project)) return project(args, e->loc);
            if (e->builtin == static_cast<int>(BuiltinFn::Unproject)) return unproject(args, e->loc);
            if (e->builtin == static_cast<int>(BuiltinFn::Rotation))
                return rotation(args[0], static_cast<RotOrder>(e->refIndex), e->type, e->loc);
            if (e->builtin == static_cast<int>(BuiltinFn::Cdl)) return cdl(args, e->type, e->loc);
            if (e->builtin == static_cast<int>(BuiltinFn::Worley)) return worley(args, e->type, e->loc);
            if (e->builtin == static_cast<int>(BuiltinFn::Curl)) return curl(args, e->type, e->loc);
            return emit(Op::Call, e->type, std::move(args), e->loc, e->builtin);
        }
        case ExprKind::Member:
            if (e->ref == NameRef::StructField)
                return exprStruct(e->operands[0])[static_cast<std::size_t>(ast_.fieldOffset(e->operands[0]->type, e->refIndex))];
            return emit(Op::Extract, e->type, {expr(e->operands[0])}, e->loc, packSwizzle(e->components));
        case ExprKind::Index: {
            // An array parameter reads the array its call passed.
            const ValueId idx = expr(e->operands[1]);
            if (e->ref == NameRef::Local) return readElement(e->refIndex, idx, e->type, e->loc);
            const ArrayAlias a = e->ref == NameRef::ArrayParam ? arrayAliases_.back()[static_cast<std::size_t>(e->refIndex)] : ArrayAlias{e->refIndex, 0};
            if (a.localLength > 0) return readElement(a.id, idx, e->type, e->loc);
            return emit(Op::Uniform, e->type, {idx}, e->loc, a.id);
        }
        case ExprKind::Convert: {
            const ValueId v = expr(e->operands[0]);
            if (e->operands[0]->type == e->type) return v;
            // Constants convert at compile time: no runtime work, same result.
            const Inst& src = f_[v];
            // (To int stays a runtime Convert, so its saturation rules live in one place.)
            if (src.op == Op::Const && src.type.isScalar() && e->type.isScalar() && e->type.scalar != Scalar::Int)
                return constant(e->type, {f_.constants[static_cast<std::size_t>(src.imm)]});
            return emit(Op::Convert, e->type, {v}, e->loc);
        }
        case ExprKind::Construct: {
            std::vector<ValueId> args;
            for (const Expr* a : e->operands) args.push_back(expr(a));
            return emit(Op::Construct, e->type, std::move(args), e->loc);
        }
        case ExprKind::AtFrame:  // rewritten into an Index by sema
            assert(false && "param@(f) after sema");
            return kNone;
        case ExprKind::Output: {
            if (e->components.size() == 1) return readVar(e->components[0], cur_);
            std::vector<ValueId> parts;
            for (int var : e->components) parts.push_back(readVar(var, cur_));
            return emit(Op::Construct, e->type, std::move(parts), e->loc);
        }
        case ExprKind::Sample: {
            std::vector<ValueId> args;
            for (const Expr* a : e->operands) args.push_back(expr(a));
            if (e->ref == NameRef::InputParam) {
                const InputAlias a = inputParam(e->refIndex, e->arrayIndex);
                if (a.index == kNone) return sampleOf(e, a.first, args);
                return arraySample(e, a.first, a.length, a.index, args);
            }
            if (e->arrayIndex) return arraySample(e, e->refIndex, e->arrayLength, expr(e->arrayIndex), args);
            return sampleOf(e, e->refIndex, args);
        }
        }
        return kNone;
    }

    // A user function's body, inlined at the call: the arguments (all evaluated first, so a call
    // in another argument can't overwrite them) become its parameters, and each `return` jumps to
    // a block after the body with the result in the function's return variable. No recursion
    // (sema), so a function is never inside its own inlining.
    // An assignment's target (a local, one component of a local vector, output channels) gets v.
    // An element of a local array (or one component of one) takes the index `index` when given (an
    // out argument's, computed before the call's body), else evaluates it.
    void assignTo(const Expr* t, ValueId v, SourceLoc loc, ValueId index = kNone) {
        if (const ElementTarget et = elementTarget(t); et.element) {
            const ValueId idx = index != kNone ? index : expr(et.element->operands[1]);
            writeElement(et.element->refIndex + et.offset, idx, v, et.component, et.type, loc);
        } else if (t->kind == ExprKind::Output) {
            writeOutputs(t->components, v, loc);
        } else if (t->kind == ExprKind::Name) {
            writeVar(t->refIndex, cur_, v);
        } else {  // one component of a local vector
            const Expr* base = t->operands[0];
            const ValueId old = readVar(base->refIndex, cur_);
            writeVar(base->refIndex, cur_, emit(Op::Insert, base->type, {old, v}, loc, t->components[0]));
        }
    }

    // out / inout parameters: out ones start at 0; after the body, each out / inout parameter is
    // assigned to its argument, left to right.
    ValueId inlineCall(const Expr* e, const std::vector<ValueId>& args, const std::vector<std::vector<ValueId>>& structArgs) {
        const FuncDecl& f = ast_.functions[static_cast<std::size_t>(e->refIndex)];
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            const FuncDecl::Param& p = f.params[i];
            if (p.input) continue;
            if (p.type.isStruct()) writeStruct(p.varId, p.mode == FuncDecl::Mode::Out ? zeroStruct(p.type) : structArgs[i]);
            else writeVar(p.varId, cur_, p.mode == FuncDecl::Mode::Out ? constZero(p.type) : args[i]);
        }
        // Input parameters: the input each argument names (an element's index evaluated here, once).
        std::vector<InputAlias> inputs(f.params.size());
        for (std::size_t i = 0; i < f.params.size(); ++i)
            if (f.params[i].input) inputs[i] = inputArgument(e->operands[i], f.params[i].inputArray);
        // Array parameters: the uniform each argument names (through the caller's own aliases).
        std::vector<ArrayAlias> aliases(f.params.size());
        std::vector<ValueId> outIndex(f.params.size(), kNone);  // out / inout array elements: their index, fixed before the body
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            const Expr* a = e->operands[i];
            if (f.params[i].mode != FuncDecl::Mode::In) {
                const Expr* el = a;
                while (el->kind == ExprKind::Member) el = el->operands[0];
                if (el->kind == ExprKind::Index) outIndex[i] = expr(el->operands[1]);
            }
            if (f.params[i].arrayLength == 0) continue;
            aliases[i] = a->ref == NameRef::ArrayParam ? arrayAliases_.back()[static_cast<std::size_t>(a->refIndex)]
                         : a->ref == NameRef::Local    ? ArrayAlias{a->refIndex, a->arrayLength}
                                                       : ArrayAlias{a->refIndex, 0};
        }
        arrayAliases_.push_back(std::move(aliases));
        inputAliases_.push_back(std::move(inputs));
        const BlockId exit = newBlock();
        calls_.push_back({exit, f.returnVar});
        stmt(f.body);
        emitBr(exit);  // falling off the end (void functions; unreachable otherwise)
        calls_.pop_back();
        arrayAliases_.pop_back();
        inputAliases_.pop_back();
        seal(exit);
        cur_ = exit;
        const ValueId result = f.returnVar >= 0 ? readVar(f.returnVar, exit) : kNone;
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            if (f.params[i].mode == FuncDecl::Mode::In) continue;
            if (f.params[i].type.isStruct()) assignStruct(e->operands[i], readStruct(f.params[i].varId, f.params[i].type), e->loc, outIndex[i]);
            else assignTo(e->operands[i], readVar(f.params[i].varId, cur_), e->loc, outIndex[i]);
        }
        return result;
    }

    // connected(p) of an input parameter: the hidden uniform of the input it names (an element
    // picked at run time reads its array's uniform at index + 1: out of range clamps onto a 0).
    ValueId connectedOf(const InputAlias& a, SourceLoc loc) {
        const Type it = Type::intType();
        if (a.index != kNone && a.length == 0) return constant(Type::boolType(), {0.0});
        if (a.first < 0 || static_cast<std::size_t>(a.first) >= ast_.connectedUniform.size()) throw std::logic_error("lower: connected() of an unknown input");
        const auto [u, element] = ast_.connectedUniform[static_cast<std::size_t>(a.first)];
        if (u < 0) throw std::logic_error("lower: connected() without its uniform");
        ValueId v;
        if (a.index != kNone) v = emit(Op::Uniform, it, {emit(Op::Add, it, {a.index, constant(it, {1.0})}, loc)}, loc, u);
        else if (element < 0) v = entryValue(Op::Uniform, it, u);
        else v = emit(Op::Uniform, it, {constant(it, {double(element)})}, loc, u);
        return emit(Op::Ne, Type::boolType(), {v, constant(it, {0.0})}, loc);
    }

    ValueId sampleOf(const Expr* e, int input, std::vector<ValueId> args) {
        if (input >= 0 && static_cast<std::size_t>(input) < ast_.inputRadius.size() && ast_.inputRadius[static_cast<std::size_t>(input)])
            clampToRadius(ast_.inputRadius[static_cast<std::size_t>(input)], args, e->loc);
        if (input >= 0 && static_cast<std::size_t>(input) < ast_.inputFrameRadius.size() && ast_.inputFrameRadius[static_cast<std::size_t>(input)])
            clampFrame(ast_.inputFrameRadius[static_cast<std::size_t>(input)], args, e->loc);
        const std::int32_t s = static_cast<std::int32_t>(f_.samples.size());
        ir::SampleRef ref;
        ref.input = input;
        ref.channels = e->channels;
        ref.filter = static_cast<Filter>(e->builtin < 0 ? 0 : e->builtin);
        f_.samples.push_back(std::move(ref));
        return emit(Op::Sample, e->type, args, e->loc, s);
    }

    // `input plate max r;`: the position is clamped to [x - r, x + r] x [y - r, y + r] (exact
    // reads), or to r from the pixel's centre (filtered reads: [x + 0.5 - r, x + 0.5 + r] in the
    // position's type); a knob's r is clamped to [0, kMaxRadius] (no overflow in x + r); NaN
    // positions read at the low edge. Plain IR (min/max selects, GLSL order), so
    // both backends agree, and the range analysis proves the bound from it.
    static constexpr int kMaxRadius = 1 << 16;  // as sema's limit for constants
    void clampToRadius(const Expr* radius, std::vector<ValueId>& args, SourceLoc loc) {
        const Type it = Type::intType();
        if (args.size() < 2) return;  // `in`: at (x, y)
        ValueId r = expr(radius);
        r = emit(Op::Call, it, {r, constant(it, {0.0}), constant(it, {double(kMaxRadius)})}, loc, static_cast<int>(BuiltinFn::Clamp));
        for (int axis = 0; axis < 2; ++axis) {
            const ValueId p = args[static_cast<std::size_t>(axis)];
            const Type t = f_[p].type;
            ValueId c = entryValue(Op::Builtin, it, static_cast<std::int32_t>(axis == 0 ? BuiltinVar::X : BuiltinVar::Y));
            ValueId rr = r;
            if (t.isReal()) {
                c = emit(Op::Add, t, {emit(Op::Convert, t, {c}, loc), constant(t, {0.5})}, loc);
                rr = emit(Op::Convert, t, {r}, loc);
            }
            const ValueId lo = emit(Op::Sub, t, {c, rr}, loc), hi = emit(Op::Add, t, {c, rr}, loc);
            // min(max(lo, p), hi): GLSL's max(lo, p) = lo < p ? p : lo, so a NaN position reads at
            // lo, the same pixel whatever the view (a NaN read would otherwise clamp to the view's
            // edge, which follows the tile's ROI).
            const ValueId m = emit(Op::Call, t, {lo, p}, loc, static_cast<int>(BuiltinFn::Max));
            args[static_cast<std::size_t>(axis)] = emit(Op::Call, t, {m, hi}, loc, static_cast<int>(BuiltinFn::Min));
        }
    }

    // `input plate frames r;`: the frame read is clamped to [frame - r, frame + r] (r clamped to
    // [0, kMaxFrameRadius]); reads without a frame are at `frame`. min(max(frame - r, f), frame + r):
    // with a constant r, an exact frame + c stays exact (offsetFrom folds min/max of offsets).
    static constexpr int kMaxFrameRadius = 256;  // as sema's limit for constants
    void clampFrame(const Expr* radius, std::vector<ValueId>& args, SourceLoc loc) {
        if (args.size() < 3) return;
        const Type it = Type::intType();
        ValueId r = expr(radius);
        if (radius->kind != ExprKind::IntLit)
            r = emit(Op::Call, it, {r, constant(it, {0.0}), constant(it, {double(kMaxFrameRadius)})}, loc, static_cast<int>(BuiltinFn::Clamp));
        const ValueId f0 = entryValue(Op::Builtin, it, static_cast<std::int32_t>(BuiltinVar::Frame));
        const ValueId lo = emit(Op::Sub, it, {f0, r}, loc), hi = emit(Op::Add, it, {f0, r}, loc);
        const ValueId m = emit(Op::Call, it, {lo, args[2]}, loc, static_cast<int>(BuiltinFn::Max));
        args[2] = emit(Op::Call, it, {m, hi}, loc, static_cast<int>(BuiltinFn::Min));
    }

    // plates[i](...) with i known only at run time: a chain of tests, each element's read on its
    // own branch (so every element keeps its own read site, ROI and window), merged through the
    // sample's variable; an index out of range reads 0. Loops over plates.length (a constant)
    // unroll in the JIT, and the tests fold away.
    ValueId arraySample(const Expr* e, int first, int length, ValueId index, const std::vector<ValueId>& args) {
        writeVar(e->arrayVar, cur_, constZero(e->type));
        if (length == 0) return readVar(e->arrayVar, cur_);
        const BlockId merge = newBlock();
        for (int k = 0; k < length; ++k) {
            const ValueId c = emit(Op::Eq, Type::boolType(), {index, constant(Type::intType(), {double(k)})}, e->loc);
            const BlockId read = newBlock(), next = newBlock();
            emitCondBr(c, read, next);
            seal(read);
            cur_ = read;
            writeVar(e->arrayVar, cur_, sampleOf(e, first + k, args));
            emitBr(merge);
            seal(next);
            cur_ = next;
        }
        emitBr(merge);
        seal(merge);
        cur_ = merge;
        return readVar(e->arrayVar, merge);
    }

    // ---- color_cdl: the ASC CDL in plain arithmetic, in c's precision ---------------------------
    // Per channel: v = c * slope + offset; v = v > 0 ? pow(v, power) : v (negatives pass, as
    // OCIO's no-clamp CDL); then saturation around Rec.709 luma, l = (0.2126 r + 0.7152 g) +
    // 0.0722 b: out = l + saturation * (v - l). Alpha passes through.
    // curl(p, seed): 2D, (dN/dy, -dN/dx) of noise N at p, by central differences with a step of
    // 2^-10 (exact in both precisions, and dividing by 2 * step is multiplying by 512 exactly).
    // 3D: the curl of the vector potential (N(p, seed), N(p, seed + 1), N(p, seed + 2)), the
    // same differences, so the field has zero divergence.
    ValueId curl(const std::vector<ValueId>& a, Type t, SourceLoc loc) {
        const Type s = t.element(), it = Type::intType();
        const double h = 1.0 / 1024.0;
        const ValueId scale = constant(s, {512.0});
        auto noiseAt = [&](const std::vector<double>& d, ValueId seed) {
            const ValueId q = emit(Op::Add, t, {a[0], constant(t, d)}, loc);
            return emit(Op::Call, s, {q, seed}, loc, static_cast<int>(BuiltinFn::Noise));
        };
        if (t.rows == 2) {
            auto noise2 = [&](double dx, double dy) { return noiseAt({dx, dy}, a[1]); };
            const ValueId dndx = emit(Op::Mul, s, {emit(Op::Sub, s, {noise2(h, 0.0), noise2(-h, 0.0)}, loc), scale}, loc);
            const ValueId dndy = emit(Op::Mul, s, {emit(Op::Sub, s, {noise2(0.0, h), noise2(0.0, -h)}, loc), scale}, loc);
            return emit(Op::Construct, t, {dndy, emit(Op::Neg, s, {dndx}, loc)}, loc);
        }
        // d(potential comp) / d(axis), by central differences.
        auto deriv = [&](int comp, int axis) {
            const ValueId seed = comp == 0 ? a[1] : emit(Op::Add, it, {a[1], constant(it, {double(comp)})}, loc);
            std::vector<double> plus(3, 0.0), minus(3, 0.0);
            plus[static_cast<std::size_t>(axis)] = h;
            minus[static_cast<std::size_t>(axis)] = -h;
            const ValueId diff = emit(Op::Sub, s, {noiseAt(plus, seed), noiseAt(minus, seed)}, loc);
            return emit(Op::Mul, s, {diff, scale}, loc);
        };
        const ValueId x = emit(Op::Sub, s, {deriv(2, 1), deriv(1, 2)}, loc);
        const ValueId y = emit(Op::Sub, s, {deriv(0, 2), deriv(2, 0)}, loc);
        const ValueId z = emit(Op::Sub, s, {deriv(1, 0), deriv(0, 1)}, loc);
        return emit(Op::Construct, t, {x, y, z}, loc);
    }

    // worley(p, seed) = the distance from p to the nearest feature point among the cells around
    // it (3 x 3 in 2D, 3 x 3 x 3 in 3D), one point per cell at cell + random(cell..., seed) per
    // axis. 2D hashes (cell.x, cell.y, seed, axis); 3D hashes (cell.x, cell.y, cell.z, seed * 3 +
    // axis), so the seeds of the three axes differ.
    ValueId worley(const std::vector<ValueId>& a, Type t, SourceLoc loc) {
        const Type s = t.element(), it = Type::intType();
        const int dims = f_[a[0]].type.rows;
        std::vector<ValueId> p(static_cast<std::size_t>(dims)), c(static_cast<std::size_t>(dims));
        for (int k = 0; k < dims; ++k) {
            p[static_cast<std::size_t>(k)] = part(a[0], k, loc);
            c[static_cast<std::size_t>(k)] = emit(Op::Convert, it,
                                                  {emit(Op::Call, s, {p[static_cast<std::size_t>(k)]}, loc,
                                                        static_cast<int>(BuiltinFn::Floor))},
                                                  loc);
        }
        const ValueId seed3 = dims == 3 ? emit(Op::Mul, it, {a[1], constant(it, {3.0})}, loc) : ValueId{};
        std::optional<ValueId> best;
        const int zMin = dims == 3 ? -1 : 0, zMax = dims == 3 ? 1 : 0;
        for (int dz = zMin; dz <= zMax; ++dz)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    std::vector<ValueId> cell(static_cast<std::size_t>(dims));
                    const int offs[3] = {dx, dy, dz};
                    for (int k = 0; k < dims; ++k)
                        cell[static_cast<std::size_t>(k)] =
                            emit(Op::Add, it, {c[static_cast<std::size_t>(k)], constant(it, {double(offs[k])})}, loc);
                    // The feature point's coordinate along axis k: cell + random(...), in s.
                    auto feature = [&](int k) {
                        std::vector<ValueId> args = cell;
                        if (dims == 2) {
                            args.push_back(a[1]);
                            args.push_back(constant(it, {double(k)}));
                        } else {
                            args.push_back(k == 0 ? seed3 : emit(Op::Add, it, {seed3, constant(it, {double(k)})}, loc));
                        }
                        const ValueId r = emit(Op::Call, Type::floatType(), std::move(args), loc,
                                               static_cast<int>(BuiltinFn::Random));
                        return emit(Op::Add, s,
                                    {emit(Op::Convert, s, {cell[static_cast<std::size_t>(k)]}, loc), emit(Op::Convert, s, {r}, loc)},
                                    loc);
                    };
                    ValueId d2{};
                    for (int k = 0; k < dims; ++k) {
                        const ValueId dd = emit(Op::Sub, s, {feature(k), p[static_cast<std::size_t>(k)]}, loc);
                        const ValueId sq = emit(Op::Mul, s, {dd, dd}, loc);
                        d2 = k == 0 ? sq : emit(Op::Add, s, {d2, sq}, loc);
                    }
                    const ValueId d = emit(Op::Call, s, {d2}, loc, static_cast<int>(BuiltinFn::Sqrt));
                    best = best ? emit(Op::Call, s, {*best, d}, loc, static_cast<int>(BuiltinFn::Min)) : d;
                }
        return *best;
    }

    ValueId cdl(const std::vector<ValueId>& a, Type t, SourceLoc loc) {
        const Type s = t.element();
        auto comp = [&](ValueId v, int i) {
            return f_[v].type.isScalar() ? v : emit(Op::Extract, s, {v}, loc, packSwizzle({i}));
        };
        const ValueId zero = constant(s, {0.0});
        ValueId v[3];
        for (int i = 0; i < 3; ++i) {
            const ValueId x = emit(Op::Add, s, {emit(Op::Mul, s, {comp(a[0], i), comp(a[1], i)}, loc), comp(a[2], i)}, loc);
            const ValueId p = emit(Op::Call, s, {x, comp(a[3], i)}, loc, static_cast<int>(BuiltinFn::Pow));
            v[i] = emit(Op::Select, s, {emit(Op::Gt, Type::boolType(), {x, zero}, loc), p, x}, loc);
        }
        const ValueId luma = emit(Op::Add, s,
                                  {emit(Op::Add, s, {emit(Op::Mul, s, {constant(s, {0.2126}), v[0]}, loc),
                                                     emit(Op::Mul, s, {constant(s, {0.7152}), v[1]}, loc)}, loc),
                                   emit(Op::Mul, s, {constant(s, {0.0722}), v[2]}, loc)},
                                  loc);
        std::vector<ValueId> out;
        for (int i = 0; i < 3; ++i)
            out.push_back(emit(Op::Add, s, {luma, emit(Op::Mul, s, {a[4], emit(Op::Sub, s, {v[i], luma}, loc)}, loc)}, loc));
        if (t.rows == 4) out.push_back(comp(a[0], 3));
        return emit(Op::Construct, t, std::move(out), loc);
    }

    // ---- cameras (camera.h): plain arithmetic, in the order written in camera.h ----------------

    ValueId part(ValueId v, int i, SourceLoc loc) { return emit(Op::Extract, f_[v].type.element(), {v}, loc, packSwizzle({i})); }
    // The format's width / height as doubles: cameras project onto the format (the display
    // window), so overscan and tight data windows don't move the image (2026-12-07; was the RoD).
    std::pair<ValueId, ValueId> imageSize(SourceLoc loc) {
        const Type d = Type::doubleType();
        const ValueId w = emit(Op::Convert, d, {entryValue(Op::Builtin, Type::intType(), int(BuiltinVar::FormatWidth))}, loc);
        const ValueId h = emit(Op::Convert, d, {entryValue(Op::Builtin, Type::intType(), int(BuiltinVar::FormatHeight))}, loc);
        return {w, h};
    }
    // k = focal * width / haperture: pixels per unit at depth 1.
    ValueId pixelScale(ValueId focal, ValueId hap, ValueId w, SourceLoc loc) {
        const Type d = Type::doubleType();
        return emit(Op::Div, d, {emit(Op::Mul, d, {focal, w}, loc), hap}, loc);
    }

    // [R, t, focal, haperture, P]: q = (P - t) * R (= transpose(R) * (P - t)), z = -q.z,
    // (q.x * k / z + width * 0.5, q.y * k / z + height * 0.5, z).
    ValueId project(const std::vector<ValueId>& a, SourceLoc loc) {
        const Type d = Type::doubleType(), d3 = Type::vec(Scalar::Double, 3);
        const auto [w, h] = imageSize(loc);
        const ValueId half = constant(d, {0.5});
        const ValueId k = pixelScale(a[2], a[3], w, loc);
        const ValueId q = emit(Op::VecMat, d3, {emit(Op::Sub, d3, {a[4], a[1]}, loc), a[0]}, loc);
        const ValueId z = emit(Op::Neg, d, {part(q, 2, loc)}, loc);
        const ValueId px = emit(Op::Add, d, {emit(Op::Div, d, {emit(Op::Mul, d, {part(q, 0, loc), k}, loc), z}, loc),
                                             emit(Op::Mul, d, {w, half}, loc)}, loc);
        const ValueId py = emit(Op::Add, d, {emit(Op::Div, d, {emit(Op::Mul, d, {part(q, 1, loc), k}, loc), z}, loc),
                                             emit(Op::Mul, d, {h, half}, loc)}, loc);
        return emit(Op::Construct, d3, {px, py, z}, loc);
    }

    // [R, t, focal, haperture, px, py, depth]: q = ((px - width * 0.5) * depth / k,
    // (py - height * 0.5) * depth / k, -depth), R * q + t.
    ValueId unproject(const std::vector<ValueId>& a, SourceLoc loc) {
        const Type d = Type::doubleType(), d3 = Type::vec(Scalar::Double, 3);
        const auto [w, h] = imageSize(loc);
        const ValueId half = constant(d, {0.5});
        const ValueId k = pixelScale(a[2], a[3], w, loc);
        const ValueId qx = emit(Op::Div, d, {emit(Op::Mul, d, {emit(Op::Sub, d, {a[4], emit(Op::Mul, d, {w, half}, loc)}, loc), a[6]}, loc), k}, loc);
        const ValueId qy = emit(Op::Div, d, {emit(Op::Mul, d, {emit(Op::Sub, d, {a[5], emit(Op::Mul, d, {h, half}, loc)}, loc), a[6]}, loc), k}, loc);
        const ValueId q = emit(Op::Construct, d3, {qx, qy, emit(Op::Neg, d, {a[6]}, loc)}, loc);
        return emit(Op::Add, d3, {emit(Op::MatVec, d3, {a[0], q}, loc), a[1]}, loc);
    }

    // rotation(angles, order): as rotationMatrix() in camera.cpp, in the angles' kind.
    ValueId rotation(ValueId angles, RotOrder order, Type m, SourceLoc loc) {
        const Type v = f_[angles].type, s = v.element();
        const ValueId rad = emit(Op::Mul, v, {angles, constant(v, {kDegToRad, kDegToRad, kDegToRad})}, loc);
        const ValueId c = emit(Op::Call, v, {rad}, loc, int(BuiltinFn::Cos));
        const ValueId sn = emit(Op::Call, v, {rad}, loc, int(BuiltinFn::Sin));
        const ValueId one = constant(s, {1.0}), zero = constant(s, {0.0});
        ValueId axis[3];
        for (int i = 0; i < 3; ++i) {
            const ValueId ci = part(c, i, loc), si = part(sn, i, loc), ni = emit(Op::Neg, s, {si}, loc);
            const std::vector<ValueId> e = i == 0 ? std::vector<ValueId>{one, zero, zero, zero, ci, ni, zero, si, ci}
                                           : i == 1 ? std::vector<ValueId>{ci, zero, si, zero, one, zero, ni, zero, ci}
                                                    : std::vector<ValueId>{ci, ni, zero, si, ci, zero, zero, zero, one};
            axis[i] = emit(Op::Construct, m, e, loc);
        }
        const std::string_view name = kRotOrderNames[static_cast<int>(order)];
        const ValueId first = axis[name[0] - 'x'], second = axis[name[1] - 'x'], third = axis[name[2] - 'x'];
        return emit(Op::MatMat, m, {emit(Op::MatMat, m, {third, second}, loc), first}, loc);
    }

    ValueId binary(const Expr* e) {
        if (e->binaryOp == BinaryOp::And || e->binaryOp == BinaryOp::Or) {
            const bool isAnd = e->binaryOp == BinaryOp::And;
            const ValueId a = expr(e->operands[0]);
            const BlockId rhs = newBlock(), merge = newBlock();
            if (isAnd) emitCondBr(a, rhs, merge);
            else emitCondBr(a, merge, rhs);
            seal(rhs);
            cur_ = rhs;
            const ValueId b = expr(e->operands[1]);
            emitBr(merge);
            seal(merge);
            cur_ = merge;
            // merge's preds: [block that evaluated a, block that ended evaluating b]
            const ValueId shortCut = constant(Type::boolType(), {isAnd ? 0.0 : 1.0});
            const ValueId phi = newPhi(merge, Type::boolType());
            f_[phi].operands = {shortCut, liveValue(b)};
            return phi;
        }
        const ValueId a = expr(e->operands[0]);
        const ValueId b = expr(e->operands[1]);
        Op op = Op::Add;
        switch (e->binaryOp) {
        case BinaryOp::Add: op = Op::Add; break;
        case BinaryOp::Sub: op = Op::Sub; break;
        case BinaryOp::Mul:
            switch (e->mulKind) {
            case MulKind::Componentwise: op = Op::Mul; break;
            case MulKind::MatVec: op = Op::MatVec; break;
            case MulKind::VecMat: op = Op::VecMat; break;
            case MulKind::MatMat: op = Op::MatMat; break;
            }
            break;
        case BinaryOp::Div: op = Op::Div; break;
        case BinaryOp::Mod: op = Op::Mod; break;
        case BinaryOp::Eq: op = Op::Eq; break;
        case BinaryOp::Ne: op = Op::Ne; break;
        case BinaryOp::Lt: op = Op::Lt; break;
        case BinaryOp::Le: op = Op::Le; break;
        case BinaryOp::Gt: op = Op::Gt; break;
        case BinaryOp::Ge: op = Op::Ge; break;
        case BinaryOp::And:
        case BinaryOp::Or: break;
        }
        return emit(op, e->type, {a, b}, e->loc);
    }

    // ---- cleanup ---------------------------------------------------------------------------

    std::vector<BlockId> successors(BlockId b) const {
        const auto& insts = f_.blocks[b].insts;
        if (insts.empty()) return {};
        const Inst& t = f_[insts.back()];
        if (t.op == Op::Br) return {t.target[0]};
        if (t.op == Op::CondBr) return {t.target[0], t.target[1]};
        return {};
    }

    // Drop blocks not reachable from the entry, with their predecessor edges and phi operands.
    void removeUnreachable() {
        reachable_.assign(f_.blocks.size(), false);
        std::vector<BlockId> stack{entry_};
        reachable_[entry_] = true;
        while (!stack.empty()) {
            const BlockId b = stack.back();
            stack.pop_back();
            for (BlockId s : successors(b))
                if (!reachable_[s]) {
                    reachable_[s] = true;
                    stack.push_back(s);
                }
        }
        for (BlockId b = 0; b < f_.blocks.size(); ++b) {
            if (!reachable_[b]) continue;
            Block& B = f_.blocks[b];
            std::vector<bool> keep(B.preds.size());
            for (std::size_t i = 0; i < B.preds.size(); ++i) keep[i] = reachable_[B.preds[i]];
            for (ValueId v : B.insts) {
                Inst& I = f_[v];
                if (I.op != Op::Phi) continue;
                std::vector<ValueId> ops;
                for (std::size_t i = 0; i < I.operands.size(); ++i)
                    if (keep[i]) ops.push_back(I.operands[i]);
                I.operands = std::move(ops);
            }
            std::vector<BlockId> preds;
            for (std::size_t i = 0; i < B.preds.size(); ++i)
                if (keep[i]) preds.push_back(B.preds[i]);
            B.preds = std::move(preds);
        }
        // Fewer operands can make phis trivial; repeat until none is.
        for (bool changed = true; changed;) {
            changed = false;
            for (BlockId b = 0; b < f_.blocks.size(); ++b) {
                if (!reachable_[b]) continue;
                const std::vector<ValueId> insts = f_.blocks[b].insts;
                for (ValueId v : insts)
                    if (!dead_[v] && f_[v].op == Op::Phi && tryRemoveTrivialPhi(v) != v) changed = true;
            }
        }
    }

    // Renumber reachable blocks in reverse post-order and values in block order, dropping the
    // rest. The entry prefix (constants, built-ins, uniforms) goes first.
    Function compact() {
        std::vector<BlockId> post;
        std::vector<bool> seen(f_.blocks.size(), false);
        // Iterative DFS for post-order.
        std::vector<std::pair<BlockId, std::size_t>> stack{{entry_, 0}};
        seen[entry_] = true;
        while (!stack.empty()) {
            auto& [b, next] = stack.back();
            const auto succ = successors(b);
            if (next < succ.size()) {
                const BlockId s = succ[next++];
                if (!seen[s]) {
                    seen[s] = true;
                    stack.push_back({s, 0});
                }
            } else {
                post.push_back(b);
                stack.pop_back();
            }
        }
        std::vector<BlockId> order(post.rbegin(), post.rend());
        std::vector<BlockId> newBlockId(f_.blocks.size(), kNone);
        for (std::size_t i = 0; i < order.size(); ++i) newBlockId[order[i]] = static_cast<BlockId>(i);

        // The entry block's own instructions come after the prefix.
        auto& entryInsts = f_.blocks[entry_].insts;
        entryInsts.insert(entryInsts.begin(), entryPrefix_.begin(), entryPrefix_.end());

        // Dead-code elimination: everything but terminators is pure, so keep only what a
        // terminator (transitively) uses.
        std::vector<bool> live(f_.insts.size(), false);
        std::vector<ValueId> work;
        for (BlockId b : order)
            for (ValueId v : f_.blocks[b].insts)
                if (isTerminator(f_[v].op) || f_[v].op == Op::Splat || f_[v].op == Op::Store) {  // effects are roots
                    live[v] = true;
                    work.push_back(v);
                }
        while (!work.empty()) {
            const ValueId v = work.back();
            work.pop_back();
            for (ValueId o : f_[v].operands)
                if (!live[o]) {
                    live[o] = true;
                    work.push_back(o);
                }
        }
        for (BlockId b : order) {
            auto& insts = f_.blocks[b].insts;
            insts.erase(std::remove_if(insts.begin(), insts.end(), [&](ValueId v) { return !live[v]; }), insts.end());
        }

        Function out;
        out.constants = f_.constants;
        // Only the sample sites live code uses (dead ones, like an output's unneeded initial
        // read, would still cost tables per call), renumbered in order.
        std::vector<std::int32_t> newSite(f_.samples.size(), -1);
        for (BlockId b : order)
            for (ValueId v : f_.blocks[b].insts)
                if (f_[v].op == Op::Sample && newSite[static_cast<std::size_t>(f_[v].imm)] < 0) {
                    newSite[static_cast<std::size_t>(f_[v].imm)] = static_cast<std::int32_t>(out.samples.size());
                    out.samples.push_back(f_.samples[static_cast<std::size_t>(f_[v].imm)]);
                }
        out.uniformNames = f_.uniformNames;
        out.arrays = f_.arrays;
        out.inputNames = f_.inputNames;
        out.outputs = f_.outputs;
        std::vector<ValueId> newId(f_.insts.size(), kNone);
        for (BlockId b : order)
            for (ValueId v : f_.blocks[b].insts) newId[v] = counter_++;
        out.insts.resize(counter_);
        out.blocks.resize(order.size());
        for (BlockId b : order) {
            Block& nb = out.blocks[newBlockId[b]];
            for (BlockId p : f_.blocks[b].preds) nb.preds.push_back(newBlockId[p]);
            for (ValueId v : f_.blocks[b].insts) {
                Inst I = f_[v];
                for (ValueId& op : I.operands) {
                    assert(newId[op] != kNone && "use of a dropped value");
                    op = newId[op];
                }
                for (BlockId& t : I.target)
                    if (t != kNone) t = newBlockId[t];
                I.block = newBlockId[b];
                if (I.op == Op::Sample) I.imm = newSite[static_cast<std::size_t>(I.imm)];
                out.insts[newId[v]] = std::move(I);
                nb.insts.push_back(newId[v]);
            }
        }
        return out;
    }

    const Ast& ast_;
    KernelKind kind_;
    int numInputs_ = 0;
    Function f_;
    BlockId entry_ = 0, cur_ = 0;
    std::vector<std::unordered_map<int, ValueId>> defs_;  // per block: variable -> current value
    std::vector<bool> sealed_;
    std::vector<std::vector<std::pair<int, ValueId>>> incomplete_;  // per block: (variable, phi)
    std::vector<bool> dead_;
    std::vector<ValueId> replacedBy_;  // per removed phi, the value that replaced it
    std::vector<bool> reachable_;
    std::vector<ValueId> entryPrefix_;
    std::map<std::vector<double>, ValueId> pool_;
    std::vector<LoopTargets> loops_;
    std::uint32_t counter_ = 0;
};

}  // namespace

Function lower(const Ast& ast, const HostInterface& host) { return Lowering(ast, host).run(); }

}  // namespace tc::expr
