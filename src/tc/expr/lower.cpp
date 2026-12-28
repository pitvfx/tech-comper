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
    Lowering(const Ast& ast, const HostInterface& host) : ast_(ast), kind_(host.kind), numInputs_(host.hasFirstInput() ? host.numInputs() : 0) {
        f_.inputNames = host.inputs;
        for (const UniformDecl& u : host.uniforms) f_.uniformNames.push_back(u.name);
    }

    Function run() {
        entry_ = newBlock();
        seal(entry_);
        cur_ = entry_;
        if (kind_ == KernelKind::Measure) {
            stmt(ast_.measure);
            emit(Op::Ret, Type::voidType(), {}, {});
            removeUnreachable();
            return compact();
        }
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
    // Where a struct or array value lives: in root variable `root` (a struct or array variable,
    // sema's first id), the part of type `type` (an array's element type while length > 0, a whole
    // array not yet indexed) at slots slotBase.. of the root's Layout and leaves leafBase.. (used
    // for the variables of slots that aren't arrays: never under an index). `index`: the elements
    // picked on the way down (index, the array's length), outermost first.
    struct Place {
        int root = -1;
        Type type;
        int length = 0;
        int slotBase = 0;
        int leafBase = 0;
        std::vector<std::pair<ValueId, int>> index;
    };
    // Per inlined call, innermost last: the array each array parameter names, a uniform array
    // (id is the uniform) or a local one (place: a local array or an array field).
    struct ArrayAlias {
        int id = -1;
        std::optional<Place> place;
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

    // ---- local arrays and structs: places (Op::Load / Op::Store, indices clamp) --------------
    //
    // A struct variable is a variable per leaf (sema), except that the slots with an array on
    // their path (Ast::Layout) are arrays; an array variable is an array per slot of its element
    // type, `count * length` long. Element j of an array field at element k of an array of
    // structs is index k * count + j of its slot's array (each index clamped first).

    // The array (Function::arrays) a root's slot stands for, by root + slot, per lowering of the
    // declaration (an inlined function's arrays are new ones at each call).
    std::unordered_map<int, std::int32_t> arrayOf_;
    struct Root {
        Type type;
        int length = 0;
    };
    std::map<int, Root> roots_;  // first variable id -> the struct or array variable there
    std::vector<std::optional<Ast::Layout>> layouts_;  // per struct

    const Ast::Layout& layoutOf(Type t) {
        if (!t.isStruct()) {
            scalarLayout_ = ast_.layout(t);
            return scalarLayout_;
        }
        const auto k = static_cast<std::size_t>(t.structIndex());
        if (layouts_.size() <= k) layouts_.resize(k + 1);
        if (!layouts_[k]) layouts_[k] = ast_.layout(t);
        return *layouts_[k];
    }
    Ast::Layout scalarLayout_;

    // A struct or array variable gets its storage: new arrays for its arrayed slots.
    void allocRoot(int var, Type t, int length) {
        roots_[var] = Root{t, length};
        const Ast::Layout& L = layoutOf(t);
        for (std::size_t s = 0; s < L.slots.size(); ++s) {
            if (length == 0 && !L.slots[s].arrayed) continue;
            arrayOf_[var + static_cast<int>(s)] = static_cast<std::int32_t>(f_.arrays.size());
            f_.arrays.push_back(ir::LocalArray{L.slots[s].type, L.slots[s].count * std::max(length, 1)});
        }
    }
    Place rootPlace(int var) const {
        const Root& r = roots_.at(var);
        Place p;
        p.root = var;
        p.type = r.type;
        p.length = r.length;
        return p;
    }
    // The root variable holding variable id `var` (null: a plain variable).
    const std::pair<const int, Root>* rootOf(int var) const {
        auto it = roots_.upper_bound(var);
        if (it == roots_.begin()) return nullptr;
        --it;
        return var < it->first + ast_.leafCount(it->second.type) ? &*it : nullptr;
    }

    // The place an expression names: a struct or array variable (or a field variable sema made of
    // a struct without arrays), an array parameter's local array, elements, struct fields. Index
    // code is emitted here. Values that aren't in a variable (calls, constructors, ?:): nullopt.
    std::optional<Place> place(const Expr* e) {
        switch (e->kind) {
        case ExprKind::Name: {
            if (e->ref == NameRef::ArrayParam) return arrayAliases_.back()[static_cast<std::size_t>(e->refIndex)].place;
            if (e->ref != NameRef::Local) return std::nullopt;
            const auto* r = rootOf(e->refIndex);
            if (!r) return std::nullopt;
            Place p = rootPlace(r->first);
            const int off = e->refIndex - r->first;
            if (off != 0 || !(e->type == p.type)) {  // a field variable of a struct without arrays
                p.type = e->type;
                p.length = 0;
                p.leafBase = off;
                p.slotBase = layoutOf(r->second.type).leaves[static_cast<std::size_t>(off)].first;
            }
            return p;
        }
        case ExprKind::Index: {
            if (e->ref == NameRef::Uniform) return std::nullopt;
            std::optional<Place> p = place(e->operands[0]);
            if (!p || p->length == 0) return std::nullopt;
            p->index.push_back({expr(e->operands[1]), p->length});
            p->length = 0;
            return p;
        }
        case ExprKind::Member: {
            if (e->ref != NameRef::StructField) return std::nullopt;
            std::optional<Place> p = place(e->operands[0]);
            if (!p) return std::nullopt;
            const Type u = p->type;
            p->slotBase += ast_.slotOffset(u, e->refIndex);
            p->leafBase += ast_.fieldOffset(u, e->refIndex);
            p->type = e->type;
            p->length = ast_.field(u, e->refIndex).arrayLength;
            return p;
        }
        default: return std::nullopt;
        }
    }

    // The element of a slot's array a place's leaf is at: the indices picked, clamped and
    // combined, times the elements per index (inner), plus the leaf's own element. One index into
    // a slot with nothing else is used as it is (the array clamps it).
    ValueId clampIndex(ValueId i, int n, SourceLoc loc) {
        const Type it = Type::intType();
        if (f_[i].op == Op::Const) {
            const double k = f_.constants[static_cast<std::size_t>(f_[i].imm)];
            return constant(it, {std::clamp(k, 0.0, double(n - 1))});
        }
        return emit(Op::Call, it, {i, constant(it, {0.0}), constant(it, {double(n - 1)})}, loc, static_cast<int>(BuiltinFn::Clamp));
    }
    ValueId elementIndex(const Place& p, int inner, int element, SourceLoc loc) {
        const Type it = Type::intType();
        if (p.index.empty()) return constant(it, {double(element)});
        if (p.index.size() == 1 && inner == 1 && element == 0) return p.index[0].first;
        std::vector<ValueId> parts;  // clamped indices, folded while constant
        long long folded = 0;
        ValueId v = kNone;
        for (const auto& [i, n] : p.index) {
            const ValueId c = clampIndex(i, n, loc);
            if (v == kNone && f_[c].op == Op::Const) {
                folded = folded * n + static_cast<long long>(f_.constants[static_cast<std::size_t>(f_[c].imm)]);
                continue;
            }
            if (v == kNone) v = constant(it, {double(folded)});
            v = emit(Op::Add, it, {emit(Op::Mul, it, {v, constant(it, {double(n)})}, loc), c}, loc);
        }
        if (v == kNone) return constant(it, {double(folded * inner + element)});
        if (inner != 1) v = emit(Op::Mul, it, {v, constant(it, {double(inner)})}, loc);
        if (element != 0) v = emit(Op::Add, it, {v, constant(it, {double(element)})}, loc);
        return v;
    }
    struct Leaf {
        int var = -1;             // a variable, or
        std::int32_t array = -1;  // element `index` of an array
        ValueId index = kNone;
        Type type;
    };
    Leaf leafAt(const Place& p, int l, SourceLoc loc) {
        const Ast::Layout& L = layoutOf(p.type);
        const auto [ls, element] = L.leaves[static_cast<std::size_t>(l)];
        const Ast::Layout::Slot& slot = L.slots[static_cast<std::size_t>(ls)];
        const auto it = arrayOf_.find(p.root + p.slotBase + ls);
        if (it == arrayOf_.end()) return {p.root + p.leafBase + l, -1, kNone, slot.type};
        return {-1, it->second, elementIndex(p, slot.count, element, loc), slot.type};
    }
    ValueId readLeaf(const Leaf& f, SourceLoc loc) {
        if (f.array < 0) return readVar(f.var, cur_);
        return emit(Op::Load, f.type, {f.index}, loc, f.array);
    }
    void writeLeaf(const Leaf& f, ValueId v, SourceLoc loc) {
        if (f.array < 0) return writeVar(f.var, cur_, v);
        emit(Op::Store, Type::voidType(), {f.index, v}, loc, f.array);
    }
    std::vector<ValueId> readPlace(const Place& p, SourceLoc loc) {
        std::vector<ValueId> v;
        for (int l = 0, n = ast_.leafCount(p.type); l < n; ++l) v.push_back(readLeaf(leafAt(p, l, loc), loc));
        return v;
    }
    void writePlace(const Place& p, const std::vector<ValueId>& v, SourceLoc loc) {
        for (std::size_t l = 0; l < v.size(); ++l) writeLeaf(leafAt(p, static_cast<int>(l), loc), v[l], loc);
    }
    // dst = src (or zeros without src) slot by slot: a long array slot (both in arrays) by a loop,
    // so compile time stays flat; the rest leaf by leaf.
    void copyPlace(const Place& dst, const Place* src, SourceLoc loc) {
        const Ast::Layout& L = layoutOf(dst.type);
        std::vector<bool> looped(L.slots.size(), false);
        for (std::size_t s = 0; s < L.slots.size(); ++s) {
            const int count = L.slots[s].count;
            const auto d = arrayOf_.find(dst.root + dst.slotBase + static_cast<int>(s));
            const auto sa = src ? arrayOf_.find(src->root + src->slotBase + static_cast<int>(s)) : arrayOf_.end();
            if (count <= kUnrolledFill || d == arrayOf_.end() || (src && sa == arrayOf_.end())) continue;
            looped[s] = true;
            const ValueId db = elementIndex(dst, count, 0, loc), sb = src ? elementIndex(*src, count, 0, loc) : kNone;
            const Type type = L.slots[s].type;
            const std::int32_t da = d->second, from = src ? sa->second : -1;
            loopTo(count, loc, [&](ValueId i) {
                const Type it = Type::intType();
                const ValueId v = src ? emit(Op::Load, type, {emit(Op::Add, it, {sb, i}, loc)}, loc, from) : constZero(type);
                emit(Op::Store, Type::voidType(), {emit(Op::Add, it, {db, i}, loc), v}, loc, da);
            });
        }
        for (int l = 0, n = ast_.leafCount(dst.type); l < n; ++l) {
            if (looped[static_cast<std::size_t>(L.leaves[static_cast<std::size_t>(l)].first)]) continue;
            const Leaf to = leafAt(dst, l, loc);
            writeLeaf(to, src ? readLeaf(leafAt(*src, l, loc), loc) : constZero(to.type), loc);
        }
    }
    std::vector<ValueId> zeroStruct(Type t) {
        std::vector<Type> leaves;
        ast_.structLeaves(t, leaves);
        std::vector<ValueId> v;
        for (Type l : leaves) v.push_back(constZero(l));
        return v;
    }
    // The elements of an array argument (a local array, an array field, an array parameter's or a
    // uniform array), each as its leaves.
    std::vector<std::vector<ValueId>> arrayElements(const Expr* a) {
        std::vector<std::vector<ValueId>> out;
        const Type it = Type::intType();
        if (std::optional<Place> p = place(a)) {
            for (int j = 0; j < p->length; ++j) {
                Place q = *p;
                q.index.push_back({constant(it, {double(j)}), p->length});
                q.length = 0;
                out.push_back(readPlace(q, a->loc));
            }
            return out;
        }
        const int u = a->ref == NameRef::ArrayParam ? arrayAliases_.back()[static_cast<std::size_t>(a->refIndex)].id : a->refIndex;
        for (int j = 0; j < a->arrayLength; ++j) out.push_back({emit(Op::Uniform, a->type, {constant(it, {double(j)})}, a->loc, u)});
        return out;
    }
    // A struct-typed expression's leaves (Ast::structLeaves): a variable or element (its place),
    // Hit(...), ?: (a select per leaf), a function's result, or a struct field of another value.
    std::vector<ValueId> exprStruct(const Expr* e) {
        if (std::optional<Place> p = place(e)) return readPlace(*p, e->loc);
        switch (e->kind) {
        case ExprKind::Construct: {
            std::vector<ValueId> v;
            for (const Expr* a : e->operands) {
                if (a->arrayLength > 0) {  // an array field's elements
                    for (const std::vector<ValueId>& el : arrayElements(a)) v.insert(v.end(), el.begin(), el.end());
                    continue;
                }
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
            (void)expr(e);  // inlined: the result is in the function's return variable
            return readPlace(rootPlace(ast_.functions[static_cast<std::size_t>(e->refIndex)].returnVar), e->loc);
        }
        case ExprKind::Member: {  // a struct field of a struct value that isn't a variable
            const std::vector<ValueId> all = exprStruct(e->operands[0]);
            const auto first = all.begin() + ast_.fieldOffset(e->operands[0]->type, e->refIndex);
            return std::vector<ValueId>(first, first + ast_.leafCount(e->type));
        }
        default: throw std::logic_error("lower: a struct value of an unexpected kind");
        }
    }
    // A struct-typed target gets src: copied place to place when src is in one, else its leaves.
    void assignStruct(const Expr* t, const Expr* src, SourceLoc loc) {
        if (ast_.hasArrays(src->type)) {
            if (std::optional<Place> from = place(src)) {
                const Place to = *place(t);
                return copyPlace(to, &*from, loc);
            }
        }
        const std::vector<ValueId> v = exprStruct(src);
        writePlace(*place(t), v, loc);
    }

    // Arrays longer than this without a list are filled by a loop (one store per element took
    // ~0.5 s to compile at 16384 elements), shorter ones by a store each (constant indices that
    // LLVM's SROA keeps in registers).
    static constexpr int kUnrolledFill = 64;
    // for (i = 0; i < n; ++i) body(i), built directly (the counter is no source variable).
    template <class Body>
    void loopTo(int n, SourceLoc loc, Body body) {
        const Type it = Type::intType();
        const ValueId zero = constant(it, {0.0}), one = constant(it, {1.0}), count = constant(it, {double(n)});
        const BlockId header = newBlock(), bodyB = newBlock(), exit = newBlock();
        emitBr(header);
        cur_ = header;
        const ValueId i = newPhi(header, it);
        emitCondBr(emit(Op::Lt, Type::boolType(), {i, count}, loc), bodyB, exit);
        seal(bodyB);
        cur_ = bodyB;
        body(i);
        const ValueId next = emit(Op::Add, it, {i, one}, loc);
        emitBr(header);
        f_[i].operands = {zero, next};  // Block::preds order: the entry, then the body
        seal(header);
        seal(exit);
        cur_ = exit;
    }

    void stmt(const Stmt* s) {
        switch (s->kind) {
        case StmtKind::Block:
            for (const Stmt* c : s->body) stmt(c);
            return;
        case StmtKind::VarDecl:
            if (s->arrayLength > 0) {  // a new array; every element its value from the list, or 0
                std::vector<std::vector<ValueId>> vals;  // per element, its leaves (all evaluated first)
                for (const Expr* init : s->inits) vals.push_back(init->type.isStruct() ? exprStruct(init) : std::vector<ValueId>{expr(init)});
                allocRoot(s->varId, s->declType, s->arrayLength);
                const Ast::Layout& L = layoutOf(s->declType);
                if (s->inits.empty()) {
                    for (std::size_t sl = 0; sl < L.slots.size(); ++sl) {
                        const std::int32_t a = arrayOf_.at(s->varId + static_cast<int>(sl));
                        const int n = L.slots[sl].count * s->arrayLength;
                        const ValueId zero = constZero(L.slots[sl].type);
                        if (n > kUnrolledFill) {  // a loop: compile time stays flat
                            loopTo(n, s->loc, [&](ValueId i) { emit(Op::Store, Type::voidType(), {i, zero}, s->loc, a); });
                            continue;
                        }
                        for (int k = 0; k < n; ++k) emit(Op::Store, Type::voidType(), {constant(Type::intType(), {double(k)}), zero}, s->loc, a);
                    }
                    return;
                }
                for (std::size_t l = 0; l < L.leaves.size(); ++l) {
                    const auto [sl, element] = L.leaves[l];
                    const std::int32_t a = arrayOf_.at(s->varId + sl);
                    const int count = L.slots[static_cast<std::size_t>(sl)].count;
                    for (int k = 0; k < s->arrayLength; ++k)
                        emit(Op::Store, Type::voidType(), {constant(Type::intType(), {double(k * count + element)}), vals[static_cast<std::size_t>(k)][l]}, s->loc, a);
                }
                return;
            }
            if (s->declType.isStruct() || (s->init && s->init->type.isStruct())) {
                const Type t = s->init && s->isLet ? s->init->type : s->declType;
                if (s->init && ast_.hasArrays(t)) {
                    if (std::optional<Place> from = place(s->init)) {
                        allocRoot(s->varId, t, 0);
                        return copyPlace(rootPlace(s->varId), &*from, s->loc);
                    }
                }
                const std::vector<ValueId> v = s->init ? exprStruct(s->init) : std::vector<ValueId>{};
                allocRoot(s->varId, t, 0);
                if (!s->init) return copyPlace(rootPlace(s->varId), nullptr, s->loc);  // zeros
                return writePlace(rootPlace(s->varId), v, s->loc);
            }
            writeVar(s->varId, cur_, expr(s->init));
            return;
        case StmtKind::Assign: {
            if (s->value->type.isStruct()) return assignStruct(s->target, s->value, s->loc);  // a struct variable, element or field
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
                    if (s->value->type.isStruct()) writePlace(rootPlace(calls_.back().returnVar), exprStruct(s->value), s->loc);
                    else writeVar(calls_.back().returnVar, cur_, expr(s->value));
                }
                emitBr(calls_.back().exit);
                startUnreachable();
                return;
            }
            if (kind_ != KernelKind::Gather) {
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
        case StmtKind::Reduce: {
            const Expr* name = s->target->kind == ExprKind::Member ? s->target->operands[0] : s->target;
            int slot = 0;
            for (const OutputDecl& o : ast_.outputParams) {
                if (o.name == name->name) break;
                slot += o.type.components();
            }
            const ValueId v = expr(s->value);
            const auto add = [&](int k, ValueId c) { emit(Op::Reduce, Type::voidType(), {c}, s->loc, (slot + k) << 2 | static_cast<int>(s->reduction)); };
            if (s->target->kind == ExprKind::Member) {
                add(s->target->components[0], v);
            } else if (s->target->type.isScalar()) {
                add(0, v);
            } else {
                for (int k = 0; k < s->target->type.components(); ++k)
                    add(k, emit(Op::Extract, s->target->type.element(), {v}, s->loc, packSwizzle({k})));
            }
            return;
        }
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
            if (e->builtin == static_cast<int>(BuiltinFn::Simplex)) return simplex(args[0], args[1], e->loc);
            if (e->builtin == static_cast<int>(BuiltinFn::SimplexFbm)) return simplexFbm(args[0], args[1], args[2], e->loc);
            return emit(Op::Call, e->type, std::move(args), e->loc, e->builtin);
        }
        case ExprKind::Member:
            if (e->ref == NameRef::StructField) {
                if (std::optional<Place> p = place(e)) return readLeaf(leafAt(*p, 0, e->loc), e->loc);
                return exprStruct(e->operands[0])[static_cast<std::size_t>(ast_.fieldOffset(e->operands[0]->type, e->refIndex))];
            }
            return emit(Op::Extract, e->type, {expr(e->operands[0])}, e->loc, packSwizzle(e->components));
        case ExprKind::Index: {
            // A local array's element (or an array field's, or an array parameter's local array),
            // else a uniform array's (an array parameter reads the array its call passed).
            if (std::optional<Place> p = place(e)) return readLeaf(leafAt(*p, 0, e->loc), e->loc);
            const ValueId idx = expr(e->operands[1]);
            const int u = e->ref == NameRef::ArrayParam ? arrayAliases_.back()[static_cast<std::size_t>(e->refIndex)].id : e->refIndex;
            return emit(Op::Uniform, e->type, {idx}, e->loc, u);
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
    // A place (an element, a field) takes `pre` when given (an out argument's, found before the
    // call's body: its indices evaluated there), else finds it.
    void assignTo(const Expr* t, ValueId v, SourceLoc loc, const std::optional<Place>& pre = std::nullopt) {
        if (t->kind == ExprKind::Output) return writeOutputs(t->components, v, loc);
        const bool component = t->kind == ExprKind::Member && t->ref != NameRef::StructField;
        const Expr* base = component ? t->operands[0] : t;
        if (std::optional<Place> p = pre ? pre : place(base)) {
            const Leaf f = leafAt(*p, 0, loc);
            if (component) v = emit(Op::Insert, f.type, {readLeaf(f, loc), v}, loc, t->components[0]);
            return writeLeaf(f, v, loc);
        }
        if (!component) return writeVar(t->refIndex, cur_, v);
        const ValueId old = readVar(base->refIndex, cur_);  // one component of a local vector
        writeVar(base->refIndex, cur_, emit(Op::Insert, base->type, {old, v}, loc, t->components[0]));
    }

    // out / inout parameters: out ones start at 0; after the body, each out / inout parameter is
    // assigned to its argument, left to right.
    ValueId inlineCall(const Expr* e, const std::vector<ValueId>& args, const std::vector<std::vector<ValueId>>& structArgs) {
        const FuncDecl& f = ast_.functions[static_cast<std::size_t>(e->refIndex)];
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            const FuncDecl::Param& p = f.params[i];
            if (p.input) continue;
            if (p.type.isStruct()) {
                allocRoot(p.varId, p.type, 0);
                if (p.mode == FuncDecl::Mode::Out) copyPlace(rootPlace(p.varId), nullptr, e->loc);
                else writePlace(rootPlace(p.varId), structArgs[i], e->loc);
            } else {
                writeVar(p.varId, cur_, p.mode == FuncDecl::Mode::Out ? constZero(p.type) : args[i]);
            }
        }
        if (f.returnVar >= 0 && f.returnType.isStruct()) allocRoot(f.returnVar, f.returnType, 0);
        // Input parameters: the input each argument names (an element's index evaluated here, once).
        std::vector<InputAlias> inputs(f.params.size());
        for (std::size_t i = 0; i < f.params.size(); ++i)
            if (f.params[i].input) inputs[i] = inputArgument(e->operands[i], f.params[i].inputArray);
        // Array parameters: the uniform each argument names (through the caller's own aliases).
        std::vector<ArrayAlias> aliases(f.params.size());
        std::vector<std::optional<Place>> outPlace(f.params.size());  // out / inout targets: found (indices fixed) before the body
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            const Expr* a = e->operands[i];
            if (f.params[i].mode != FuncDecl::Mode::In && a->kind != ExprKind::Output)
                outPlace[i] = place(a->kind == ExprKind::Member && a->ref != NameRef::StructField ? a->operands[0] : a);
            if (f.params[i].arrayLength == 0) continue;
            if (a->ref == NameRef::ArrayParam) aliases[i] = arrayAliases_.back()[static_cast<std::size_t>(a->refIndex)];
            else if (std::optional<Place> p = place(a)) aliases[i] = ArrayAlias{-1, std::move(p)};
            else aliases[i] = ArrayAlias{a->refIndex, std::nullopt};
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
            if (f.params[i].type.isStruct()) {
                const Place from = rootPlace(f.params[i].varId);
                copyPlace(*outPlace[i], &from, e->loc);
            } else {
                assignTo(e->operands[i], readVar(f.params[i].varId, cur_), e->loc, outPlace[i]);
            }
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
        auto at = [&](const std::vector<double>& d) { return emit(Op::Add, t, {a[0], constant(t, d)}, loc); };
        auto noiseOf = [&](ValueId q, ValueId seed) { return emit(Op::Call, s, {q, seed}, loc, static_cast<int>(BuiltinFn::Noise)); };
        auto diff = [&](ValueId np, ValueId nm) { return emit(Op::Mul, s, {emit(Op::Sub, s, {np, nm}, loc), scale}, loc); };
        if (t.rows == 2) {
            const ValueId xp = at({h, 0.0}), xm = at({-h, 0.0}), yp = at({0.0, h}), ym = at({0.0, -h});
            const ValueId dndx = diff(noiseOf(xp, a[1]), noiseOf(xm, a[1]));
            const ValueId dndy = diff(noiseOf(yp, a[1]), noiseOf(ym, a[1]));
            return emit(Op::Construct, t, {dndy, emit(Op::Neg, s, {dndx}, loc)}, loc);
        }
        // d(potential comp) / d(axis), by central differences. Each of the six positions is computed
        // once and its two seeds' noises are next to each other (the JIT shares their cell work).
        ValueId seeds[3] = {a[1], emit(Op::Add, it, {a[1], constant(it, {1.0})}, loc), emit(Op::Add, it, {a[1], constant(it, {2.0})}, loc)};
        ValueId n[3][3][2];  // [comp][axis][plus, minus]
        const int comps[3][2] = {{2, 1}, {2, 0}, {1, 0}};  // per axis: the potentials differentiated along it
        for (int axis = 0; axis < 3; ++axis)
            for (int sign = 0; sign < 2; ++sign) {
                std::vector<double> d(3, 0.0);
                d[static_cast<std::size_t>(axis)] = sign == 0 ? h : -h;
                const ValueId q = at(d);
                for (int c : comps[axis]) n[c][axis][sign] = noiseOf(q, seeds[c]);
            }
        auto deriv = [&](int comp, int axis) { return diff(n[comp][axis][0], n[comp][axis][1]); };
        const ValueId x = emit(Op::Sub, s, {deriv(2, 1), deriv(1, 2)}, loc);
        const ValueId y = emit(Op::Sub, s, {deriv(0, 2), deriv(2, 0)}, loc);
        const ValueId z = emit(Op::Sub, s, {deriv(1, 0), deriv(0, 1)}, loc);
        return emit(Op::Construct, t, {x, y, z}, loc);
    }

    // worley(p, seed) = the distance from p to the nearest feature point among the cells around
    // it (3 x 3 in 2D, 3 x 3 x 3 in 3D), one point per cell at cell + random(cell..., seed) per
    // axis. 2D hashes (cell.x, cell.y, seed, axis); 3D hashes (cell.x, cell.y, cell.z, seed * 3 +
    // axis), so the seeds of the three axes differ.
    // simplex(p, seed): Stefan Gustavson's simplex noise in n = 2, 3 or 4 dimensions, in p's
    // precision. The definition, operation by operation (the order is the language's: written as
    // a script it gives the same bits; examples/scripts/noise_loop.tcx had the 4D one):
    //   F = (sqrt(n + 1) - 1) / n, G = (n + 1 - sqrt(n + 1)) / (n (n + 1)) as the constants below;
    //   s = (((p0 + p1) + p2) + p3) * F; c_k = int(floor(p_k + s)); t = float(((c0 + c1) + c2) + c3) * G;
    //   d0_k = p_k - (float(c_k) - t);
    //   ranks: for each pair a < b in order, d0_a > d0_b adds 1 to r_a, else to r_b;
    //   corner m (1 .. n - 1): offsets o_k = r_k >= n - m, d_m = (d0 - o) + m G (m G computed as
    //   float(m) * G for m > 1); the last corner d_n = (d0 - 1) + n G (n G computed likewise);
    //   per corner: h = random((c0 + o0) + seed * 7919, c1 + o1, ...) (the corner's cell), the
    //   gradient from g = int(h * N): n = 3, 4: N = n 2^(n-1), one coordinate (g / 2^(n-1)) is 0 and
    //   the others, in order, are +1 or -1 by bit 0, 1, 2 of g (0 means +1); n = 2: N = 8, g < 4 as
    //   that rule (N = 4), else the diagonal (+-1, +-1) by bits 0 and 1;
    //   t_m = R - dot(d, d) (R = 0.5 for n = 2, else 0.6); value t_m <= 0 ? 0 : ((t^2)^2) * dot(gradient, d);
    //   the corners summed in order from corner 0, times K (70, 32, 27 for n = 2, 3, 4).
    ValueId simplex(ValueId pv, ValueId seed, SourceLoc loc) {
        const Type vt = f_[pv].type, s = vt.element(), it = Type::intType(), bt = Type::boolType(), ft = Type::floatType();
        const int n = vt.rows;
        const double F = n == 2 ? 0.366025403784439 : n == 3 ? 0.333333333333333 : 0.309016994374947;
        const double G = n == 2 ? 0.211324865405187 : n == 3 ? 0.166666666666667 : 0.138196601125011;
        const double R = n == 2 ? 0.5 : 0.6, K = n == 2 ? 70.0 : n == 3 ? 32.0 : 27.0;
        auto c = [&](double v) { return constant(s, {v}); };
        auto ci = [&](int v) { return constant(it, {double(v)}); };
        std::vector<ValueId> p, cell, d0;
        for (int k = 0; k < n; ++k) p.push_back(part(pv, k, loc));
        ValueId sum = p[0];
        for (int k = 1; k < n; ++k) sum = emit(Op::Add, s, {sum, p[k]}, loc);
        const ValueId sk = emit(Op::Mul, s, {sum, c(F)}, loc);
        for (int k = 0; k < n; ++k)
            cell.push_back(emit(Op::Convert, it,
                                {emit(Op::Call, s, {emit(Op::Add, s, {p[k], sk}, loc)}, loc, static_cast<int>(BuiltinFn::Floor))}, loc));
        ValueId isum = cell[0];
        for (int k = 1; k < n; ++k) isum = emit(Op::Add, it, {isum, cell[k]}, loc);
        const ValueId t = emit(Op::Mul, s, {emit(Op::Convert, s, {isum}, loc), c(G)}, loc);
        for (int k = 0; k < n; ++k)
            d0.push_back(emit(Op::Sub, s, {p[k], emit(Op::Sub, s, {emit(Op::Convert, s, {cell[k]}, loc), t}, loc)}, loc));
        std::vector<ValueId> rank(static_cast<std::size_t>(n), ci(0));
        const ValueId zero = ci(0), one = ci(1);
        for (int a = 0; a < n; ++a)
            for (int b = a + 1; b < n; ++b) {
                const ValueId gt = emit(Op::Gt, bt, {d0[a], d0[b]}, loc);
                rank[a] = emit(Op::Add, it, {rank[a], emit(Op::Select, it, {gt, one, zero}, loc)}, loc);
                rank[b] = emit(Op::Add, it, {rank[b], emit(Op::Select, it, {gt, zero, one}, loc)}, loc);
            }
        const ValueId seedOff = emit(Op::Mul, it, {seed, ci(7919)}, loc);
        // One corner: its integer offsets (ints, or nullopt: all 1) and its d.
        auto corner = [&](const std::vector<ValueId>& off, const std::vector<ValueId>& d) {
            std::vector<ValueId> args;
            for (int k = 0; k < n; ++k) {
                ValueId ck = emit(Op::Add, it, {cell[k], off[k]}, loc);
                if (k == 0) ck = emit(Op::Add, it, {ck, seedOff}, loc);
                args.push_back(ck);
            }
            const ValueId h = emit(Op::Call, ft, std::move(args), loc, static_cast<int>(BuiltinFn::Random));
            const int N = n == 2 ? 8 : n * (1 << (n - 1));
            const ValueId g = emit(Op::Convert, it, {emit(Op::Mul, ft, {h, constant(ft, {double(N)})}, loc)}, loc);
            auto bit = [&](int b) {  // (g / 2^b) % 2 == 0 ? 1 : -1, in s
                const ValueId q = b == 0 ? g : emit(Op::Div, it, {g, ci(1 << b)}, loc);
                return emit(Op::Select, s, {emit(Op::Eq, bt, {emit(Op::Mod, it, {q, ci(2)}, loc), zero}, loc), c(1.0), c(-1.0)}, loc);
            };
            const int nsign = n - 1;
            std::vector<ValueId> sign;
            for (int b = 0; b < nsign; ++b) sign.push_back(bit(b));
            const ValueId zpos = emit(Op::Div, it, {g, ci(1 << nsign)}, loc);
            std::vector<ValueId> grad;
            for (int k = 0; k < n; ++k) {
                const ValueId isZero = emit(Op::Eq, bt, {zpos, ci(k)}, loc);
                ValueId v = c(0.0);
                if (k < n - 1) v = emit(Op::Select, s, {emit(Op::Gt, bt, {zpos, ci(k)}, loc), sign[k], v}, loc);
                if (k > 0) {
                    const ValueId below = k < n - 1 ? emit(Op::Select, s, {emit(Op::Gt, bt, {zpos, ci(k)}, loc), sign[k], sign[k - 1]}, loc)
                                                    : sign[k - 1];
                    v = emit(Op::Select, s, {isZero, c(0.0), below}, loc);
                }
                grad.push_back(v);
            }
            if (n == 2) {  // g >= 4: the diagonal by bits 0 and 1
                const ValueId diag = emit(Op::Ge, bt, {g, ci(4)}, loc);
                const ValueId s1 = bit(1);
                grad[0] = emit(Op::Select, s, {diag, sign[0], grad[0]}, loc);
                grad[1] = emit(Op::Select, s, {diag, s1, grad[1]}, loc);
            }
            const ValueId dv = emit(Op::Construct, vt, d, loc), gv = emit(Op::Construct, vt, grad, loc);
            const ValueId tt = emit(Op::Sub, s, {c(R), emit(Op::Call, s, {dv, dv}, loc, static_cast<int>(BuiltinFn::Dot))}, loc);
            const ValueId t2 = emit(Op::Mul, s, {tt, tt}, loc);
            const ValueId val = emit(Op::Mul, s, {emit(Op::Mul, s, {t2, t2}, loc), emit(Op::Call, s, {gv, dv}, loc, static_cast<int>(BuiltinFn::Dot))}, loc);
            return emit(Op::Select, s, {emit(Op::Le, bt, {tt, c(0.0)}, loc), c(0.0), val}, loc);
        };
        ValueId total = corner(std::vector<ValueId>(static_cast<std::size_t>(n), zero), d0);
        for (int m = 1; m <= n; ++m) {
            std::vector<ValueId> off, d;
            const ValueId mg = m == 1 ? c(G) : emit(Op::Mul, s, {c(double(m)), c(G)}, loc);
            for (int k = 0; k < n; ++k) {
                const ValueId o = m == n ? one : emit(Op::Select, it, {emit(Op::Ge, bt, {rank[k], ci(n - m)}, loc), one, zero}, loc);
                off.push_back(o);
                d.push_back(emit(Op::Add, s, {emit(Op::Sub, s, {d0[k], m == n ? c(1.0) : emit(Op::Convert, s, {o}, loc)}, loc), mg}, loc));
            }
            total = emit(Op::Add, s, {total, corner(off, d)}, loc);
        }
        return emit(Op::Mul, s, {c(K), total}, loc);
    }
    // simplex_fbm(p, octaves, seed): octaves clamped to 1..16; sum = sum + amp * simplex(q, seed + i),
    // norm = norm + amp, amp = amp * 0.5, q = q * 2 per octave (fbm's order, noise.cpp); sum / norm.
    ValueId simplexFbm(ValueId pv, ValueId octaves, ValueId seed, SourceLoc loc) {
        const Type vt = f_[pv].type, s = vt.element(), it = Type::intType();
        const ValueId count = emit(Op::Call, it, {octaves, constant(it, {1.0}), constant(it, {16.0})}, loc, static_cast<int>(BuiltinFn::Clamp));
        const ValueId zeroI = constant(it, {0.0}), oneI = constant(it, {1.0});
        const ValueId zero = constant(s, {0.0}), one = constant(s, {1.0});
        const BlockId header = newBlock(), bodyB = newBlock(), exit = newBlock();
        emitBr(header);
        cur_ = header;
        const ValueId i = newPhi(header, it), q = newPhi(header, vt), sum = newPhi(header, s), norm = newPhi(header, s),
                      amp = newPhi(header, s);
        emitCondBr(emit(Op::Lt, Type::boolType(), {i, count}, loc), bodyB, exit);
        seal(bodyB);
        cur_ = bodyB;
        const ValueId nv = simplex(q, emit(Op::Add, it, {seed, i}, loc), loc);
        const ValueId sum2 = emit(Op::Add, s, {sum, emit(Op::Mul, s, {amp, nv}, loc)}, loc);
        const ValueId norm2 = emit(Op::Add, s, {norm, amp}, loc);
        const ValueId amp2 = emit(Op::Mul, s, {amp, constant(s, {0.5})}, loc);
        const ValueId q2 = emit(Op::Mul, vt, {q, emit(Op::Convert, vt, {constant(s, {2.0})}, loc)}, loc);
        const ValueId next = emit(Op::Add, it, {i, oneI}, loc);
        emitBr(header);
        f_[i].operands = {zeroI, next};
        f_[q].operands = {pv, q2};
        f_[sum].operands = {zero, sum2};
        f_[norm].operands = {zero, norm2};
        f_[amp].operands = {one, amp2};
        seal(header);
        seal(exit);
        cur_ = exit;
        return emit(Op::Div, s, {sum, norm}, loc);
    }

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
                if (isTerminator(f_[v].op) || f_[v].op == Op::Splat || f_[v].op == Op::Reduce || f_[v].op == Op::Store) {  // effects are roots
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

Function lowerMeasure(const Ast& ast, const HostInterface& host) {
    HostInterface h = host;
    h.kind = KernelKind::Measure;
    return Lowering(ast, h).run();
}

}  // namespace tc::expr
