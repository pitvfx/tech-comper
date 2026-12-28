#include "tc/expr/sema.h"

#include "tc/expr/path.h"

#include "tc/color/color.h"
#include "tc/expr/camera.h"
#include "tc/expr/circle.h"
#include "tc/expr/color_math.h"
#include "tc/expr/filters.h"
#include "tc/expr/ir.h"

#include <algorithm>
#include <cctype>
#include <array>
#include <optional>
#include <utility>
#include <string>
#include <unordered_map>

namespace tc::expr {

namespace {

constexpr Type kError = Type::voidType();

bool isError(Type t) { return t.isVoid(); }

std::string quoted(std::string_view s) { return "'" + std::string(s) + "'"; }

// "a float", "an int".
std::string withArticle(Type t) {
    const std::string n = typeName(t);
    return (n[0] == 'i' ? "an " : "a ") + n;
}

// Channel shortcuts on an input sample: 1-4 of r, g, b, a in any order (.r, .rgb, .bgr, .ra).
std::optional<std::vector<std::string>> shortcutChannels(std::string_view m) {
    if (m.empty() || m.size() > 4) return std::nullopt;
    std::vector<std::string> out;
    for (char c : m) {
        switch (c) {
        case 'r': out.emplace_back("rgba.red"); break;
        case 'g': out.emplace_back("rgba.green"); break;
        case 'b': out.emplace_back("rgba.blue"); break;
        case 'a': out.emplace_back("rgba.alpha"); break;
        default: return std::nullopt;
        }
    }
    return out;
}

// Swizzle letters: one of the sets xyzw / rgba, not mixed. Empty on failure.
std::vector<int> swizzle(std::string_view m, int size) {
    static constexpr std::string_view sets[] = {"xyzw", "rgba"};
    for (std::string_view set : sets) {
        std::vector<int> out;
        for (char c : m) {
            const std::size_t i = set.find(c);
            if (i == std::string_view::npos || static_cast<int>(i) >= size) {
                out.clear();
                break;
            }
            out.push_back(static_cast<int>(i));
        }
        if (!out.empty() && out.size() <= 4) return out;
    }
    return {};
}

std::optional<BuiltinFn> builtinFn(std::string_view name) {
    if (name == "hypot") return BuiltinFn::Length;  // hypot(vec2 / vec3): length, kept for its name
    for (std::size_t i = 0; i < std::size(kBuiltinFnNames); ++i)
        if (kBuiltinFnNames[i] == name) return static_cast<BuiltinFn>(i);
    return std::nullopt;
}

std::optional<BuiltinVar> builtinVar(std::string_view name) {
    for (std::size_t i = 0; i < std::size(kBuiltinVarNames); ++i)
        if (kBuiltinVarNames[i] == name) return static_cast<BuiltinVar>(i);
    return std::nullopt;
}

// Common component kind of two numeric types, std::nullopt if either isn't numeric.
std::optional<Scalar> commonKind(Type a, Type b) {
    if (!a.isNumeric() || !b.isNumeric()) return std::nullopt;
    const bool ua = a.scalar == Scalar::UntypedReal, ub = b.scalar == Scalar::UntypedReal;
    if (ua && ub) return Scalar::UntypedReal;
    if (ua) return b.scalar == Scalar::Int ? Scalar::Float : b.scalar;
    if (ub) return a.scalar == Scalar::Int ? Scalar::Float : a.scalar;
    return std::max(a.scalar, b.scalar);  // Int < Float < Double
}

// Implicit (widening) conversion allowed?
bool implicitOk(Type from, Type to) {
    if (from == to) return true;
    if (from.rows != to.rows || from.cols != to.cols) return false;
    switch (from.scalar) {
    case Scalar::Int: return to.scalar == Scalar::Float || to.scalar == Scalar::Double;
    case Scalar::Float: return to.scalar == Scalar::Double;
    case Scalar::UntypedReal: return to.scalar == Scalar::Float || to.scalar == Scalar::Double;
    default: return false;
    }
}

class Sema {
public:
    Sema(Ast& ast, const HostInterface& host, Diagnostics& diags) : ast_(ast), host_(host), d_(diags) {}

    void run() {
        ast_.varTypes.clear();
        const std::vector<std::string> names = ast_.structNames();
        const StructNames scope(&names);  // typeName() spells struct names in messages
        inputs();
        params();
        structs();
        funcUse_.resize(ast_.functions.size());
        outputParams();
        block(ast_.root, false);
        measureBlock();
    }

private:
    // What a function does, itself or through its calls, that the measure block can't.
    struct FuncUse {
        bool writes = false;
        std::string readsOutput, readsFeedback;  // the name, empty: none
    };

    // ---- helpers -------------------------------------------------------------------------

    Type fail(Expr* e, SourceLoc loc, std::string msg) {
        d_.error(loc, std::move(msg));
        e->type = kError;
        return kError;
    }

    // Give an untyped real expression (literals and arithmetic on them) a concrete kind.
    static void settle(Expr* e, Scalar k) {
        if (e->type.scalar != Scalar::UntypedReal) return;
        e->type = e->type.withScalar(k);
        for (Expr* o : e->operands) settle(o, k);
    }

    // Make slot's expression exactly type `to` (assumes the conversion is allowed), inserting a
    // Convert node if needed. Also splats a scalar to a vector or matrix.
    void coerce(Expr*& slot, Type to) {
        Expr* e = slot;
        if (isError(e->type) || isError(to)) return;
        if (e->type.scalar == Scalar::UntypedReal) settle(e, to.isReal() && to.scalar != Scalar::UntypedReal ? to.scalar : Scalar::Float);
        if (e->type == to) return;
        Expr* c = ast_.newExpr(ExprKind::Convert, e->loc);
        c->operands = {e};
        c->type = to;
        slot = c;
    }

    // An untyped expression that ends up on its own (`let k = 0.5;`) is float.
    static void finish(Expr* e) { settle(e, Scalar::Float); }

    // Implicit conversion for assignment, initialisation, return. `what` starts the message:
    // "return needs a vec4, found a dvec4; convert it with vec4(...)".
    bool assignable(Expr*& slot, Type to, SourceLoc loc, std::string_view what) {
        const Type from = slot->type;
        if (isError(from) || isError(to)) return false;
        if (!implicitOk(from, to)) {
            std::string msg = std::string(what) + " needs " + withArticle(to) + ", found " + withArticle(from);
            if (from.isNumeric() && to.isNumeric() && from.rows == to.rows && from.cols == to.cols)
                msg += "; convert it with " + typeName(to) + "(...)";
            d_.error(loc, msg);
            return false;
        }
        coerce(slot, to);
        return true;
    }

    std::vector<std::string> visibleNames() const {
        std::vector<std::string> names;
        for (const auto& scope : scopes_)
            for (const auto& [n, id] : scope) names.emplace_back(n);
        for (std::string_view n : kBuiltinVarNames) names.emplace_back(n);
        names.emplace_back("in");
        names.emplace_back("out");
        for (const UniformDecl& u : host_.uniforms) names.push_back(u.name);
        for (const std::string& in : host_.inputs) names.push_back(in);
        return names;
    }

    std::string didYouMean(std::string_view name, const std::vector<std::string>& candidates) const {
        const std::string m = closestMatch(name, candidates);
        return m.empty() ? std::string() : "; did you mean " + quoted(m) + "?";
    }

    int findLocal(std::string_view name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            const auto f = it->find(name);
            if (f != it->end()) return f->second;
        }
        return -1;
    }
    // ---- structs ---------------------------------------------------------------------------

    static constexpr long long kMaxStructValues = 65536;

    // The struct named n (or nullopt).
    std::optional<Type> structNamed(std::string_view n) const {
        for (std::size_t i = 0; i < ast_.structs.size(); ++i)
            if (ast_.structs[i].name == n) return Type::structType(static_cast<int>(i));
        return std::nullopt;
    }
    const StructDecl& structOf(Type t) const { return ast_.structs[static_cast<std::size_t>(t.structIndex())]; }

    // A new variable of type t: a struct's fields are consecutive variables (the id is the first).
    int newVar(Type t) {
        const int id = static_cast<int>(ast_.varTypes.size());
        if (t.isStruct()) {
            ast_.structLeaves(t, ast_.varTypes);
            structVars_[id] = t;
        } else {
            ast_.varTypes.push_back(t);
        }
        return id;
    }
    Type varType(int id) const {
        if (const auto it = structVars_.find(id); it != structVars_.end()) return it->second;
        return ast_.varTypes[static_cast<std::size_t>(id)];
    }

    // The declarations: free names, distinct fields, value fields.
    void structs() {
        for (std::size_t i = 0; i < ast_.structs.size(); ++i) {
            StructDecl& d = ast_.structs[i];
            std::string clash;
            if (builtinVar(d.name) || d.name == "in" || d.name == "out") clash = "a built-in value";
            else if (findInput(d.name) >= 0 || isInputArray(d.name)) clash = "an input";
            else if (const int u = findUniform(d.name); u >= 0) clash = host_.uniforms[static_cast<std::size_t>(u)].param ? "a param" : "a uniform";
            else if (isCamera(d.name) || isColorspaceParam(d.name) || pathParam(d.name) >= 0) clash = "a param";
            else if (d.name == "camera" || d.name == "circle" || d.name == "colorspace" || d.name == "channel" || d.name == "path" || d.name == "choice" || d.name == "void") clash = "a type";
            else if (parseRotOrder(d.name)) clash = "a rotation order";
            else if (isColorKeyword(d.name)) clash = "a colour keyword";
            else if (builtinFn(d.name) || d.name == "write" || isColorFunction(d.name) || d.name == "connected") clash = "a built-in function";
            else if (parseFilter(d.name)) clash = "a filter";
            if (!clash.empty()) d_.error(d.nameLoc, quoted(d.name) + " is " + clash + "; pick another name");
            long long values = 0;  // leaves, capped so offsets stay ints
            for (StructDecl::Field& f : d.fields) {
                const long long n = (f.type.isStruct() && f.type.structIndex() < static_cast<int>(i) ? ast_.leafCount(f.type) : 1) * std::max(f.arrayLength, 1);
                if (values + n > kMaxStructValues) {
                    d_.error(f.loc, quoted(d.name) + " holds more than " + std::to_string(kMaxStructValues) + " values with " + quoted(f.name) + "; a struct holds at most " +
                                        std::to_string(kMaxStructValues));
                    f.arrayLength = std::min(f.arrayLength, 1);
                    continue;
                }
                values += n;
            }
            for (std::size_t k = 0; k < d.fields.size(); ++k) {
                const StructDecl::Field& f = d.fields[k];
                if (f.type.isStruct() && f.type.structIndex() >= static_cast<int>(i))  // only earlier structs: no cycles
                    d_.error(f.loc, "a struct can't contain itself (" + quoted(f.name) + " in " + quoted(d.name) + ")");
                for (std::size_t j = 0; j < k; ++j)
                    if (d.fields[j].name == f.name) {
                        d_.error(f.loc, quoted(d.name) + " already has a field " + quoted(f.name));
                        break;
                    }
            }
        }
    }

    // Hit(p, d): every field, in order, converted like assignments.
    void structConstruct(Expr* e, Type t) {
        const StructDecl& d = structOf(t);
        for (std::size_t k = 0; k < e->operands.size(); ++k) {
            if (e->operands.size() == d.fields.size() && d.fields[k].arrayLength > 0) arrayArgument(e->operands[k], "field " + quoted(d.fields[k].name) + " of " + quoted(d.name) + " is an array: pass");
            else expr(e->operands[k]);
        }
        for (Expr* a : e->operands)
            if (isError(a->type)) {
                e->type = kError;
                return;
            }
        if (e->operands.size() != d.fields.size()) {
            std::string list;
            for (const StructDecl::Field& f : d.fields)
                list += (list.empty() ? "" : ", ") + typeName(f.type) + " " + std::string(f.name) + (f.arrayLength > 0 ? "[" + std::to_string(f.arrayLength) + "]" : "");
            fail(e, e->loc, quoted(d.name) + " takes " + std::to_string(d.fields.size()) + " value" + (d.fields.size() == 1 ? "" : "s") + " (" + list +
                                "), got " + std::to_string(e->operands.size()));
            return;
        }
        bool ok = true;
        for (std::size_t k = 0; k < d.fields.size(); ++k) {
            const StructDecl::Field& f = d.fields[k];
            Expr* a = e->operands[k];
            if (f.arrayLength == 0) {
                ok = assignable(a, f.type, a->loc, "field " + quoted(f.name) + " of " + quoted(d.name)) && ok;
            } else if (a->arrayLength != f.arrayLength || a->type != f.type) {
                d_.error(a->loc, "field " + quoted(f.name) + " of " + quoted(d.name) + " is " + typeName(f.type) + "[" + std::to_string(f.arrayLength) +
                                     "]; pass an array of that type and length");
                ok = false;
            }
        }
        if (!ok) {
            e->type = kError;
            return;
        }
        e->kind = ExprKind::Construct;
        e->type = t;
    }

    // obj.name where obj is a struct: a variable's field becomes that field's variable, other
    // values' (calls, constructors, ?:) a StructField read.
    void structMember(Expr* e, Expr* obj, bool arrayOk) {
        const StructDecl& d = structOf(obj->type);
        int k = -1;
        for (std::size_t i = 0; i < d.fields.size(); ++i)
            if (d.fields[i].name == e->name) k = static_cast<int>(i);
        if (k < 0) {
            std::string list;
            for (const StructDecl::Field& f : d.fields) list += (list.empty() ? "" : ", ") + std::string(f.name);
            fail(e, e->loc, quoted(d.name) + " has no field " + quoted(e->name) + " (it has " + list + ")");
            return;
        }
        const Type ft = d.fields[static_cast<std::size_t>(k)].type;
        const int length = d.fields[static_cast<std::size_t>(k)].arrayLength;
        if (length > 0 && !arrayOk) {
            fail(e, e->loc, quoted(e->name) + " is an array field; pick an element like ." + std::string(e->name) + "[i] (." + std::string(e->name) +
                                ".length is how many there are)");
            return;
        }
        // A variable's field is its own variable, unless the struct holds arrays: lowering keeps
        // those in arrays and finds every field from the variable (a StructField chain).
        if (obj->kind == ExprKind::Name && obj->ref == NameRef::Local && !ast_.hasArrays(obj->type)) {
            e->kind = ExprKind::Name;
            e->ref = NameRef::Local;
            e->refIndex = obj->refIndex + ast_.fieldOffset(obj->type, k);
            e->operands.clear();
            e->type = ft;
            return;
        }
        e->ref = NameRef::StructField;
        e->refIndex = k;
        e->arrayLength = length;
        e->type = ft;
    }
    // A struct's array field (s.pts, hs[i].pts) after structMember.
    static bool fieldArray(const Expr* x) { return x->kind == ExprKind::Member && x->ref == NameRef::StructField && x->arrayLength > 0; }
    // A place in a local variable: the variable, or struct fields and elements of local arrays and
    // array fields under it (s.pts[i], hs[k].a.w). steps: whether there is at least one.
    static bool localPlace(const Expr* x, bool needStep) {
        bool step = false;
        for (;;) {
            if (x->kind == ExprKind::Member && x->ref == NameRef::StructField) x = x->operands[0];
            else if (x->kind == ExprKind::Index && (x->ref == NameRef::Local || x->ref == NameRef::StructField)) x = x->operands[0];
            else break;
            step = true;
        }
        return (step || !needStep) && x->kind == ExprKind::Name && x->ref == NameRef::Local;
    }

    int findUniform(std::string_view name) const {
        for (std::size_t i = 0; i < host_.uniforms.size(); ++i)
            if (host_.uniforms[i].name == name) return static_cast<int>(i);
        return -1;
    }
    int findInput(std::string_view name) const {
        if (name == "in") return host_.hasFirstInput() ? 0 : -1;  // `in` is the first input
        for (int i = 0; i < host_.numInputs(); ++i)
            if (host_.inputs[static_cast<std::size_t>(i)] == name) return i;
        return -1;
    }

    // ---- statements ----------------------------------------------------------------------

    static bool terminates(const Stmt* s) {
        if (!s) return false;
        switch (s->kind) {
        case StmtKind::Return: return true;
        case StmtKind::Block: return std::any_of(s->body.begin(), s->body.end(), terminates);
        case StmtKind::If: return terminates(s->thenStmt) && terminates(s->elseStmt);
        default: return false;
        }
    }
    static bool jumps(const Stmt* s) {
        return terminates(s) || s->kind == StmtKind::Break || s->kind == StmtKind::Continue;
    }

    // ---- output params and the measure block ----------------------------------------------

    // The index in Ast::outputParams of the output n names (-1: none, or a local of that name).
    int outputParam(std::string_view n) const {
        for (std::size_t k = 0; k < ast_.outputParams.size(); ++k)
            if (ast_.outputParams[k].name == n) return static_cast<int>(k);
        return -1;
    }
    // A uniform the host (not the script) provides.
    bool hostUniform(const UniformDecl& u) const { return !u.param && outputParam(u.name) < 0; }
    // An output `name` or `name.x` (not a local): its index, else -1.
    int outputTarget(const Expr* e) const {
        if (e->kind == ExprKind::Member) e = e->operands[0];
        return e->kind == ExprKind::Name && findLocal(e->name) < 0 ? outputParam(e->name) : -1;
    }
    static std::string measureForms(std::string_view name) {
        const std::string n(name);
        return "'" + n + " += x;', '" + n + " = min(" + n + ", x);' or '" + n + " = max(" + n + ", x);'";
    }
    FuncUse* currentUse() { return func_ ? &funcUse_[static_cast<std::size_t>(func_ - ast_.functions.data())] : nullptr; }

    void outputParams() {
        for (std::size_t k = 0; k < ast_.outputParams.size(); ++k) {
            const OutputDecl& o = ast_.outputParams[k];
            std::string clash;
            for (std::size_t j = 0; j < k; ++j)
                if (ast_.outputParams[j].name == o.name) clash = "already an output (line " + std::to_string(ast_.outputParams[j].nameLoc.line) + ")";
            if (clash.empty())
                for (const ParamDecl& p : ast_.params)
                    if (p.name == o.name) clash = "already a param (line " + std::to_string(p.nameLoc.line) + ")";
            if (clash.empty() && std::count_if(host_.uniforms.begin(), host_.uniforms.end(), [&](const UniformDecl& u) { return u.name == o.name; }) > 1)
                clash = "a uniform the node provides; pick another name";
            if (clash.empty())
                if (const std::string c = clashOf(o.name); !c.empty() && c != "an output") clash = c + "; pick another name";
            if (!clash.empty()) d_.error(o.nameLoc, quoted(o.name) + " is " + clash);
            if (o.frames) radiusOf(o.frames->intValue, o.frames->name, o.frames->loc, true);
        }
    }

    // Checked after the script's code, in a scope of its own: every function is visible, the
    // script's variables aren't.
    void measureBlock() {
        const int before = d_.errorCount();
        if (ast_.measure) {
            if (ast_.outputParams.empty())
                d_.error(ast_.measure->loc, "measure has nothing to compute: declare an output at the top, like 'output float level;'");
            auto saved = std::move(scopes_);
            scopes_.clear();
            loops_ = 0;
            inMeasure_ = true;
            block(ast_.measure);
            inMeasure_ = false;
            scopes_ = std::move(saved);
        }
        if (d_.errorCount() != before) return;  // the writes themselves may be what's wrong
        for (const OutputDecl& o : ast_.outputParams)
            if (o.measuredAt.line == 0)
                d_.error(o.nameLoc, "output " + quoted(o.name) + " is never measured: add measure { " + std::string(o.name) + " += ...; }");
    }

    static bool samePlace(const Expr* a, const Expr* b) {
        if (a->kind != b->kind || a->name != b->name) return false;
        return a->kind == ExprKind::Name || (a->kind == ExprKind::Member && samePlace(a->operands[0], b->operands[0]));
    }

    // A write to output k inside measure: `v += x`, `v++`, `v = min(v, x)`, `v = max(v, x)` (or the
    // same on one component), rewritten into a Reduce statement.
    void reduce(Stmt* s, int k) {
        OutputDecl& o = ast_.outputParams[static_cast<std::size_t>(k)];
        using core::Reduction;
        Reduction r = Reduction::Sum;
        Expr* v = nullptr;
        if (s->kind == StmtKind::IncDec) {
            if (s->delta > 0) v = intLit(1, s->loc);
        } else if (s->assignOp == AssignOp::Add) {
            v = s->value;
        } else if (s->assignOp == AssignOp::Set && s->value->kind == ExprKind::Call && (s->value->name == "min" || s->value->name == "max") &&
                   s->value->operands.size() == 2 && samePlace(s->target, s->value->operands[0])) {
            r = s->value->name == "min" ? Reduction::Min : Reduction::Max;
            v = s->value->operands[1];
        }
        if (!v) {
            d_.error(s->loc, "measure combines every pixel in any order, so an output is only written as " + measureForms(o.name));
            return;
        }
        inMeasure_ = false;  // the target itself reads as a uniform
        expr(s->target);
        inMeasure_ = true;
        expr(v);
        if (isError(s->target->type) || isError(v->type)) return;
        if (s->target->kind == ExprKind::Member && s->target->components.size() != 1) {
            d_.error(s->target->loc, "measure one component at a time, e.g. '" + std::string(o.name) + ".x += ...;', or the whole output");
            return;
        }
        const Type t = s->target->type;
        const std::string what = "measuring " + quoted(o.name);
        if (t.isVector() && v->type.isScalar() && v->type.isNumeric()) {  // one number for every component
            if (!assignable(v, t.element(), v->loc, what)) return;
            coerce(v, t);
        } else if (!assignable(v, t, v->loc, what)) {
            return;
        }
        if (o.measuredAt.line > 0 && o.reduction != r) {
            const char* names[] = {"a sum", "a minimum", "a maximum"};
            d_.error(s->loc, quoted(o.name) + " is already " + names[static_cast<int>(o.reduction)] + " (line " + std::to_string(o.measuredAt.line) +
                                 "): use one output per kind");
            return;
        }
        if (o.measuredAt.line == 0) o.measuredAt = s->loc;
        o.reduction = r;
        s->kind = StmtKind::Reduce;
        s->reduction = r;
        s->value = v;
    }

    void block(Stmt* s, bool newScope = true) {
        if (newScope) scopes_.emplace_back();
        else if (scopes_.empty()) scopes_.emplace_back();
        bool warned = false;
        for (std::size_t i = 0; i < s->body.size(); ++i) {
            if (!warned && i > 0 && jumps(s->body[i - 1])) {
                d_.warning(s->body[i]->loc, "this code is never reached");
                warned = true;
            }
            stmt(s->body[i]);
        }
        if (newScope) scopes_.pop_back();
    }

    void stmt(Stmt* s) {
        if (inMeasure_ && (s->kind == StmtKind::Assign || s->kind == StmtKind::IncDec))
            if (const int k = outputTarget(s->target); k >= 0) return reduce(s, k);
        switch (s->kind) {
        case StmtKind::Block: block(s); return;
        case StmtKind::VarDecl: declare(s); return;
        case StmtKind::Assign: assign(s); return;
        case StmtKind::Reduce:
        case StmtKind::Splat: return;  // already checked (created by splatStmt)
        case StmtKind::IncDec: {
            // a++ -> a = a + 1
            Expr* one = ast_.newExpr(ExprKind::IntLit, s->loc);
            one->intValue = 1;
            s->kind = StmtKind::Assign;
            s->assignOp = s->delta > 0 ? AssignOp::Add : AssignOp::Sub;
            s->value = one;
            if (!lvalue(s->target)) return;
            if (!s->target->type.isScalar() || !s->target->type.isNumeric()) {
                d_.error(s->loc, "'" + std::string(s->delta > 0 ? "++" : "--") + "' needs a number, found " +
                                     typeName(s->target->type));
                return;
            }
            assign(s, true);
            return;
        }
        case StmtKind::FuncDef: defineFunction(s); return;
        case StmtKind::ExprStmt:
            if (s->value->kind == ExprKind::Call && s->value->name == "write") {
                if (inMeasure_) {
                    d_.error(s->loc, "measure can't write pixels: it only computes outputs");
                    return;
                }
                if (FuncUse* use = currentUse()) use->writes = true;
                splatStmt(s);
                return;
            }
            if (s->value->kind == ExprKind::Call && functions_.count(s->value->name) && findLocal(s->value->name) < 0) {
                voidCallOk_ = true;  // a call on its own line: a void function (e.g. one that write()s)
                expr(s->value);
                voidCallOk_ = false;
                if (s->value->ref == NameRef::Function && !s->value->type.isVoid()) {
                    // Fine when it gives results through out / inout parameters.
                    const FuncDecl& fd = ast_.functions[static_cast<std::size_t>(s->value->refIndex)];
                    const bool outs = std::any_of(fd.params.begin(), fd.params.end(), [](const FuncDecl::Param& p) { return p.mode != FuncDecl::Mode::In; });
                    if (!outs) d_.error(s->loc, "the value " + quoted(s->value->name) + " returns isn't used; assign it to a variable");
                }
                return;
            }
            expr(s->value);
            if (!isError(s->value->type)) d_.error(s->loc, "this expression does nothing; assign it to a variable or return it");
            return;
        case StmtKind::If:
            condition(s->cond, "if");
            scoped(s->thenStmt);
            if (s->elseStmt) scoped(s->elseStmt);
            return;
        case StmtKind::While:
            condition(s->cond, "while");
            ++loops_;
            scoped(s->loopBody);
            --loops_;
            return;
        case StmtKind::For:
            scopes_.emplace_back();  // the loop variable lives in the loop
            if (s->initStmt) stmt(s->initStmt);
            if (s->cond) condition(s->cond, "for");
            if (s->stepStmt) stmt(s->stepStmt);
            ++loops_;
            scoped(s->loopBody);
            --loops_;
            scopes_.pop_back();
            return;
        case StmtKind::Break:
        case StmtKind::Continue:
            if (loops_ == 0)
                d_.error(s->loc, quoted(s->kind == StmtKind::Break ? "break" : "continue") + " is only allowed inside a loop");
            return;
        case StmtKind::Return:
            if (func_) {  // returns from the function
                const Type rt = func_->returnType;
                if (rt.isVoid()) {
                    if (s->value) {
                        expr(s->value);
                        d_.error(s->value->loc, quoted(func_->name) + " is void: it returns no value; use 'return;'");
                    }
                    return;
                }
                if (!s->value) {
                    d_.error(s->loc, quoted(func_->name) + " must return " + withArticle(rt));
                    return;
                }
                expr(s->value);
                assignable(s->value, rt, s->value->loc, "'return' in " + quoted(func_->name));
                return;
            }
            if (inMeasure_) {
                if (s->value) d_.error(s->value->loc, "measure returns nothing; use 'return;' to skip the rest for this pixel");
                return;
            }
            if (host_.kind == KernelKind::Splat) {
                if (s->value) {
                    expr(s->value);
                    d_.error(s->value->loc, "this script writes pixels with write(...), so it doesn't return a colour; "
                                            "use 'return;' to stop early");
                }
                return;
            }
            if (!s->value) return;  // ends the code with `out` as it is
            // `return v;` is `out = v; return;`: rgba from a vec4, or one number for all four.
            expr(s->value);
            if (isError(s->value->type)) return;
            for (const char* c : {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"}) outVar(c);
            if (s->value->type.isScalar() && s->value->type.isNumeric()) {
                if (assignable(s->value, Type::floatType(), s->value->loc, "'return'")) coerce(s->value, Type::vec(Scalar::Float, 4));
                return;
            }
            if (!s->value->type.isVector() || s->value->type.rows != 4) {
                finish(s->value);
                d_.error(s->value->loc, "return needs a vec4 (r, g, b, a) or one number, found " + typeName(s->value->type));
                return;
            }
            assignable(s->value, Type::vec(Scalar::Float, 4), s->value->loc, "'return'");
            return;
        }
    }

    // A statement in its own scope (if/loop bodies), so `if (c) float t = 1;` doesn't leak t.
    void scoped(Stmt* s) {
        scopes_.emplace_back();
        stmt(s);
        scopes_.pop_back();
    }

    void condition(Expr*& c, std::string_view what) {
        expr(c);
        if (isError(c->type)) return;
        if (!c->type.isBool()) {
            finish(c);
            d_.error(c->loc, "the " + quoted(what) + " condition must be true/false, found " + typeName(c->type) +
                                 "; compare it, e.g. 'v > 0.0'");
        }
    }

    void declare(Stmt* s) {
        Type t;
        if (s->arrayLength != 0) {  // a local array: each element a variable
            t = s->declType;
            for (std::size_t i = 0; i < s->inits.size(); ++i) {
                expr(s->inits[i]);
                assignable(s->inits[i], t, s->inits[i]->loc, "element " + std::to_string(i) + " of " + quoted(s->name));
            }
            if (s->arrayLength < 0) s->arrayLength = static_cast<int>(s->inits.size());
            if (!s->inits.empty() && s->inits.size() != static_cast<std::size_t>(s->arrayLength))
                d_.error(s->inits.size() > static_cast<std::size_t>(s->arrayLength) ? s->inits[static_cast<std::size_t>(s->arrayLength)]->loc : s->nameLoc,
                         quoted(s->name) + " has " + std::to_string(s->arrayLength) + " element" + (s->arrayLength == 1 ? "" : "s") + ", and the list has " +
                             std::to_string(s->inits.size()) + " value" + (s->inits.size() == 1 ? "" : "s"));
        } else if (s->init) {
            expr(s->init);
        }
        if (s->arrayLength != 0 || !s->init) {
            t = s->declType;  // an array, or a struct starting at zeros
        } else if (s->isLet) {
            finish(s->init);
            t = s->init->type;  // kError after an error: later uses stay quiet
        } else {
            t = s->declType;
            assignable(s->init, t, s->init->loc, "the initial value of " + quoted(s->name));
        }
        // Names that would shadow something the artist can't get back.
        std::string clash;
        if (builtinVar(s->name) || s->name == "in" || s->name == "out") clash = "a built-in value";
        else if (const int u = findUniform(s->name); u >= 0)
            clash = host_.uniforms[static_cast<std::size_t>(u)].param ? "a param" : outputParam(s->name) >= 0 ? "an output" : "a uniform";
        else if (findInput(s->name) >= 0 || isInputArray(s->name)) clash = "an input";
        else if (isCamera(s->name) || isColorspaceParam(s->name) || pathParam(s->name) >= 0) clash = "a param";
        else if (parseTypeName(s->name) || structNamed(s->name) || s->name == "camera" || s->name == "circle" || s->name == "colorspace" || s->name == "channel" || s->name == "path" || s->name == "choice") clash = "a type";
        else if (parseRotOrder(s->name)) clash = "a rotation order";
        else if (isColorKeyword(s->name)) clash = "a colour keyword";
        else if (builtinFn(s->name) || isColorFunction(s->name)) clash = "a function";
        else if (parseFilter(s->name)) clash = "a filter";
        else if (s->name == "write" || functions_.count(s->name)) clash = "a function";
        if (!clash.empty()) {
            d_.error(s->nameLoc, quoted(s->name) + " is " + clash + "; pick another name");
        } else if (scopes_.back().count(s->name)) {
            d_.error(s->nameLoc, quoted(s->name) + " is already declared here");
        }
        if (s->arrayLength > 0 && t.isStruct() && static_cast<long long>(s->arrayLength) * ast_.leafCount(t) > kMaxStructValues)
            d_.error(s->nameLoc, quoted(s->name) + " holds " + std::to_string(static_cast<long long>(s->arrayLength) * ast_.leafCount(t)) + " values; a local array holds at most " +
                                     std::to_string(kMaxStructValues));
        s->varId = newVar(t);  // an array: the element's type (lowering gives it storage, an array per leaf of a struct); a struct: its leaves
        if (s->arrayLength > 0) localArrays_[s->varId] = s->arrayLength;
        scopes_.back()[s->name] = s->varId;
    }

    // The length of the local array a variable id starts (0: not an array).
    int localArrayLength(int id) const {
        const auto it = localArrays_.find(id);
        return it == localArrays_.end() ? 0 : it->second;
    }
    // The local array named n in scope: its first variable id and length (length 0: none).
    std::pair<int, int> localArray(std::string_view n) const {
        const int id = findLocal(n);
        return {id, id >= 0 ? localArrayLength(id) : 0};
    }

    // The script's inputs: the last ast_.inputs.size() of host_.inputs. Names must be free.
    void inputs() {
        // The script's inputs are the last of host_.inputs: a slot each, an array's elements.
        auto elements = [&](std::string_view name) {
            const std::string prefix = std::string(name) + "[";
            int n = 0;
            for (const std::string& h : host_.inputs) n += h.rfind(prefix, 0) == 0 ? 1 : 0;
            return n;
        };
        std::size_t slots = 0;
        for (const InputDecl& d : ast_.inputs) slots += d.array ? static_cast<std::size_t>(elements(d.name)) : 1;
        const std::size_t first = host_.inputs.size() - std::min(slots, host_.inputs.size());
        int slot = static_cast<int>(first);
        ast_.inputRadius.assign(host_.inputs.size(), nullptr);
        ast_.inputFrameRadius.assign(host_.inputs.size(), nullptr);
        for (std::size_t k = 0; k < ast_.inputs.size(); ++k) {
            const InputDecl& d = ast_.inputs[k];
            const int n = d.array ? elements(d.name) : 1;
            if (d.hasRadius) {
                const Expr* r = radiusOf(d.radius, d.radiusName, d.radiusLoc, false);
                for (int i = 0; i < n && static_cast<std::size_t>(slot + i) < ast_.inputRadius.size(); ++i)
                    ast_.inputRadius[static_cast<std::size_t>(slot + i)] = r;
            }
            if (d.feedback) {
                if (host_.kind == KernelKind::Splat)
                    d_.error(d.loc, "a scatter (a script that calls write) can't read its own output; feedback works in gathers");
                if (!d.startName.empty()) {
                    const int u = findUniform(d.startName);
                    const UniformDecl* decl = u >= 0 ? &host_.uniforms[static_cast<std::size_t>(u)] : nullptr;
                    if (!decl || !decl->param || !(decl->type == Type::intType()) || decl->arrayLength > 0) {
                        std::vector<std::string> ints;
                        for (const UniformDecl& h : host_.uniforms)
                            if (h.param && h.type == Type::intType() && h.arrayLength == 0) ints.push_back(h.name);
                        d_.error(d.startLoc, "a start frame is a whole number or an int param, and " + quoted(d.startName) + " is " +
                                                 (decl ? "not an int param" : "not a param") + didYouMean(d.startName, ints));
                    }
                }
            }
            if (d.hasFrames) {
                const Expr* r = radiusOf(d.frames, d.framesName, d.framesLoc, true);
                for (int i = 0; i < n && static_cast<std::size_t>(slot + i) < ast_.inputFrameRadius.size(); ++i)
                    ast_.inputFrameRadius[static_cast<std::size_t>(slot + i)] = r;
            }
            if (d.array) {
                if (!findArray(d.name)) arrays_.push_back(ArrayInput{std::string(d.name), slot, n});  // a repeat is reported below
                slot += n;
            } else {
                ++slot;
            }
            std::string clash;
            if (builtinVar(d.name) || d.name == "in" || d.name == "out") clash = "a built-in value";
            else if (parseTypeName(d.name) || d.name == "camera" || d.name == "circle") clash = "a type";
            else if (parseRotOrder(d.name)) clash = "a rotation order";
            else if (builtinFn(d.name)) clash = "a function";
            else if (parseFilter(d.name)) clash = "a filter";
            else if (d.name == "write") clash = "a function";
            else if (std::any_of(host_.uniforms.begin(), host_.uniforms.end(),
                                 [&](const UniformDecl& u) { return hostUniform(u) && u.name == d.name; }))
                clash = "a uniform the node provides";  // a param of that name is reported at the param
            if (!clash.empty()) {
                d_.error(d.loc, quoted(d.name) + " is " + clash + "; pick another name");
                continue;
            }
            bool taken = false;
            for (std::size_t j = 0; j < first; ++j) taken = taken || host_.inputs[j] == d.name;
            for (std::size_t j = 0; j < k; ++j) taken = taken || ast_.inputs[j].name == d.name;
            if (taken) d_.error(d.loc, quoted(d.name) + " is already an input");
        }
    }

    // `max 20` or `max r` (an int param, not an array): the radius as an int expression; the
    // same for `frames 2` / `frames r` (frames: kMaxFrameRadius).
    static constexpr std::int64_t kMaxRadius = 1 << 16;
    static constexpr std::int64_t kMaxFrameRadius = 256;
    const Expr* radiusOf(std::int64_t value, std::string_view name, SourceLoc loc, bool frames) {
        const char* what = frames ? "a frame radius" : "a read radius";
        if (name.empty()) {
            const std::int64_t limit = frames ? kMaxFrameRadius : kMaxRadius;
            if (value < 0 || value > limit) {
                d_.error(loc, std::string(what) + " is 0 to " + std::to_string(limit) + (frames ? " frames" : " pixels"));
                return nullptr;
            }
            Expr* c = ast_.newExpr(ExprKind::IntLit, loc);
            c->intValue = value;
            c->type = Type::intType();
            return c;
        }
        const int u = findUniform(name);
        const UniformDecl* decl = u >= 0 ? &host_.uniforms[static_cast<std::size_t>(u)] : nullptr;
        if (!decl || !decl->param || !(decl->type == Type::intType()) || decl->arrayLength > 0) {
            std::vector<std::string> ints;
            for (const UniformDecl& h : host_.uniforms)
                if (h.param && h.type == Type::intType() && h.arrayLength == 0) ints.push_back(h.name);
            d_.error(loc, std::string(what) + " is a number of " + (frames ? "frames" : "pixels") + " or an int param, and " +
                                      quoted(name) + " is " + (decl ? "not an int param" : "not a param") + didYouMean(name, ints));
            return nullptr;
        }
        return uniformRead(u, loc);
    }

    // ---- input arrays and connected() -----------------------------------------------------

    struct ArrayInput {
        std::string name;
        int first = 0, length = 0;
    };
    const ArrayInput* findArray(std::string_view n) const {
        for (const ArrayInput& a : arrays_)
            if (a.name == n) return &a;
        return nullptr;
    }
    bool isInputArray(std::string_view n) const { return findArray(n) && findLocal(n) < 0; }

    Expr* uniformRead(int u, SourceLoc loc) {
        Expr* r = ast_.newExpr(ExprKind::Name, loc);
        r->name = host_.uniforms[static_cast<std::size_t>(u)].name;
        r->ref = NameRef::Uniform;
        r->refIndex = u;
        r->type = host_.uniforms[static_cast<std::size_t>(u)].type;
        return r;
    }
    Expr* intLit(std::int64_t v, SourceLoc loc) {
        Expr* r = ast_.newExpr(ExprKind::IntLit, loc);
        r->intValue = v;
        r->type = Type::intType();
        return r;
    }

    // connected(matte), connected(in), connected(plates[i]): the hidden uniform compile() declared,
    // != 0 (an array's has a 0 at each end, read at i + 1, so indices out of range give false).
    void connectedCall(Expr* e) {
        if (e->operands.size() != 1) {
            for (Expr*& a : e->operands) expr(a);
            fail(e, e->loc, "'connected' takes one input: connected(matte) or connected(plates[i])");
            return;
        }
        Expr* a = e->operands[0];
        Expr* read = nullptr;
        {  // an input parameter: the uniform of the input the call passes (lowering)
            const bool idx = a->kind == ExprKind::Index && a->operands[0]->kind == ExprKind::Name;
            const std::string_view n = idx ? a->operands[0]->name : a->kind == ExprKind::Name ? a->name : std::string_view();
            const int k = !n.empty() && findLocal(n) < 0 ? inputParamIndex(n) : -1;
            if (k >= 0) {
                if (func_->params[static_cast<std::size_t>(k)].inputArray != idx) {
                    if (idx) expr(a->operands[1]);
                    fail(e, a->loc, idx ? quoted(n) + " is one input, not an array: connected(" + std::string(n) + ")"
                                        : quoted(n) + " is an array of inputs: ask about one, connected(" + std::string(n) + "[i])");
                    return;
                }
                Expr* ix = nullptr;
                if (idx) {
                    ix = a->operands[1];
                    expr(ix);
                    if (isError(ix->type)) {
                        e->type = kError;
                        return;
                    }
                    if (ix->type != Type::intType()) {
                        finish(ix);
                        fail(e, ix->loc, "an input array's index must be an int, found " + typeName(ix->type));
                        return;
                    }
                }
                connectedTable();
                e->kind = ExprKind::Name;
                e->name = n;
                e->ref = NameRef::InputParam;
                e->refIndex = k;
                e->builtin = 1;
                e->arrayIndex = ix;
                e->operands.clear();
                e->type = Type::boolType();
                return;
            }
        }
        if (a->kind == ExprKind::Index && a->operands[0]->kind == ExprKind::Name && isInputArray(a->operands[0]->name)) {
            Expr*& ix = a->operands[1];
            expr(ix);
            if (isError(ix->type)) {
                e->type = kError;
                return;
            }
            if (ix->type != Type::intType()) {
                finish(ix);
                fail(e, ix->loc, "an input array's index must be an int, found " + typeName(ix->type));
                return;
            }
            const int u = findUniform(findArray(a->operands[0]->name)->name + "@connected");
            Expr* idx = ast_.newExpr(ExprKind::Binary, ix->loc);
            idx->binaryOp = BinaryOp::Add;
            idx->operands = {ix, intLit(1, ix->loc)};
            binaryTyped(idx);
            read = ast_.newExpr(ExprKind::Index, a->loc);
            read->operands = {uniformRead(u, a->loc), idx};
            read->ref = NameRef::Uniform;
            read->refIndex = u;
            read->type = Type::intType();
        } else if (a->kind == ExprKind::Name && findLocal(a->name) < 0 && findInput(a->name) >= 0 && findInput(a->name) == host_.feedback) {
            fail(e, a->loc, quoted(a->name) + " is this node's own output, always there (0 before its start); 'connected' asks about inputs");
            return;
        } else if (a->kind == ExprKind::Name && findLocal(a->name) < 0 && findInput(a->name) >= 0) {
            const std::string slot = host_.inputs[static_cast<std::size_t>(findInput(a->name))];
            read = uniformRead(findUniform(slot + "@connected"), a->loc);
            read->type = Type::intType();
        } else {
            if (a->kind != ExprKind::Name) expr(e->operands[0]);
            fail(e, a->loc, "'connected' takes an input: connected(matte), connected(in) or connected(plates[i])");
            return;
        }
        Expr* ne = ast_.newExpr(ExprKind::Binary, e->loc);
        ne->binaryOp = BinaryOp::Ne;
        ne->operands = {read, intLit(0, e->loc)};
        binaryTyped(ne);
        *e = *ne;
    }

    // The script's params: names, and defaults typed as the param (compile folds them to numbers).
    void params() {
        for (std::size_t k = 0; k < ast_.params.size(); ++k) {
            ParamDecl& p = ast_.params[k];
            std::string clash;
            if (builtinVar(p.name) || p.name == "in" || p.name == "out") clash = "a built-in value";
            else if (findInput(p.name) >= 0 || isInputArray(p.name)) clash = "an input";
            else if (parseTypeName(p.name) || p.name == "camera" || p.name == "circle" || p.name == "colorspace" || p.name == "channel" || p.name == "choice") clash = "a type";
            else if (parseRotOrder(p.name)) clash = "a rotation order";
            else if (isColorKeyword(p.name)) clash = "a colour keyword";
            else if (builtinFn(p.name) || isColorFunction(p.name)) clash = "a function";
            else if (parseFilter(p.name)) clash = "a filter";
            else if (p.name == "write") clash = "a function";
            else if (std::any_of(host_.uniforms.begin(), host_.uniforms.end(),
                                 [&](const UniformDecl& u) { return hostUniform(u) && u.name == p.name; }))
                clash = "a uniform the node provides";
            if (!clash.empty()) {
                d_.error(p.nameLoc, quoted(p.name) + " is " + clash + "; pick another name");
            } else {
                for (std::size_t j = 0; j < k; ++j)
                    if (ast_.params[j].name == p.name) {
                        d_.error(p.nameLoc, quoted(p.name) + " is already a param (line " +
                                                std::to_string(ast_.params[j].nameLoc.line) + ")");
                        break;
                    }
            }
            if (p.camera || p.path) continue;
            if (p.circle) {
                // = circle(center, radius[, rotation]): numbers or vec2s, folded by compile.
                if (!p.init) continue;
                if (p.init->kind != ExprKind::Call || p.init->name != "circle" || p.init->operands.size() < 2 || p.init->operands.size() > 3) {
                    d_.error(p.init->loc, "a circle param's default is circle(center, radius[, rotation]), like "
                                          "circle(vec2(960, 540), vec2(200), 0.0)");
                    continue;
                }
                for (std::size_t m = 0; m < p.init->operands.size(); ++m) {
                    Expr* o = p.init->operands[m];
                    expr(o);
                    finish(o);
                    const Type t = o->type;
                    if (isError(t)) continue;
                    const bool fits = t.isNumeric() && (t.components() == 1 || (m < 2 && t.isVector() && t.rows == 2));
                    if (!fits)
                        d_.error(o->loc, std::string(m == 2 ? "the rotation (turns)" : m == 0 ? "the center" : "the radius") + " of '" +
                                             std::string(p.name) + "' is " + (m == 2 ? "a number" : "a vec2 or a number") + ", found " + typeName(t));
                }
                continue;
            }
            if (p.channel) {
                // Read as input(x, y).name: it can't look like a channel itself.
                if (shortcutChannels(p.name)) d_.error(p.nameLoc, "a channel param can't be named like channels (" + quoted(p.name) + " reads r, g, b, a)");
                if (!p.channelFrom.empty() && findInput(p.channelFrom) < 0)
                    d_.error(p.channelFromLoc, quoted(p.channelFrom) + " isn't an input of this script (`from` names the input whose channels to list)");
                continue;
            }
            if (p.colorspace) {
                if (!p.display && p.init && p.init->kind == ExprKind::StringLit) colorspaceName(p.init, p.init->text, "the default of " + quoted(p.name));
                continue;
            }
            if (p.hasRange) {
                if (p.type.isBool()) d_.error(p.rangeLoc, "a bool param has no range");
                else if (!(p.rangeLo < p.rangeHi)) d_.error(p.rangeLoc, "a range goes from low to high, like [0, 4]");
            }
            if (!p.init) continue;
            if (p.arrayLength > 0) {
                d_.error(p.init->loc, "an array param has no default: its elements start at 0");
                continue;
            }
            expr(p.init);
            assignable(p.init, p.type, p.init->loc, "the default of " + quoted(p.name));
        }
    }

    // Checks that e is assignable (a local variable or one component of one) and types it.
    bool lvalue(Expr* e) {
        if (isOutForm(e)) {
            expr(e);
            if (isError(e->type)) return false;
            for (std::size_t i = 0; i < e->components.size(); ++i)
                for (std::size_t j = 0; j < i; ++j)
                    if (e->components[i] == e->components[j]) {
                        d_.error(e->loc, "this writes the channel " + e->channels[i] + " twice");
                        return false;
                    }
            return true;
        }
        Expr* base = e->kind == ExprKind::Member ? e->operands[0] : e;
        if (e->kind == ExprKind::Index && e->operands[0]->kind == ExprKind::Name && findLocal(e->operands[0]->name) < 0 &&
            arrayParamIndex(e->operands[0]->name) >= 0) {
            d_.error(e->loc, "can't assign to " + quoted(e->operands[0]->name) + "[...]: it's an array parameter (read-only)");
            return false;
        }
        bool viaArrayField = false;  // s.pts[i], hs[k].pts[i].x: an element of an array field somewhere on the way
        for (const Expr* x = base; x->kind == ExprKind::Member || x->kind == ExprKind::Index; x = x->operands[0])
            if (x->kind == ExprKind::Index && x->operands[0]->kind == ExprKind::Member) viaArrayField = true;
        if (viaArrayField) {
            expr(e);
            if (isError(e->type)) return false;
            const Expr* place = e->kind == ExprKind::Member && e->ref != NameRef::StructField ? e->operands[0] : e;
            if (!localPlace(place, true)) {
                d_.error(e->loc, "can only assign to a variable, an element of a local array, or one component of one");
                return false;
            }
            if (place != e && e->components.size() != 1) {
                d_.error(e->loc, "assign one component at a time, e.g. 'v[i].x = ...;'");
                return false;
            }
            return true;
        }
        const Expr* elem = base;  // hs[i].p.x: the element under struct fields
        while (elem->kind == ExprKind::Member) elem = elem->operands[0];
        if (elem->kind == ExprKind::Index && elem->operands[0]->kind == ExprKind::Name && localArray(elem->operands[0]->name).second > 0) {
            expr(e);  // an element of a local array, a struct field of one, or one component of those
            if (isError(e->type)) return false;
            if (e->kind == ExprKind::Member && e->ref != NameRef::StructField &&
                (e->components.size() != 1 || (e->operands[0]->kind == ExprKind::Member && e->operands[0]->ref != NameRef::StructField))) {
                d_.error(e->loc, "assign one component at a time, e.g. 'v[i].x = ...;'");
                return false;
            }
            return true;
        }
        const Expr* root = base;
        while (root->kind == ExprKind::Member) root = root->operands[0];
        if (base->kind == ExprKind::Member && root->kind == ExprKind::Name && findLocal(root->name) >= 0 && varType(findLocal(root->name)).isStruct()) {
            expr(e);  // h.p.x, o.a.p.x: one component of a struct variable's field (h.p becomes the field's variable), or a field (s.n)
            if (isError(e->type)) return false;
            if (e->kind == ExprKind::Member && e->ref != NameRef::StructField && e->components.size() != 1) {
                d_.error(e->loc, "assign one component at a time, e.g. 'v.x = ...;'");
                return false;
            }
            return true;
        }
        if (base->kind != ExprKind::Name) {
            d_.error(e->loc, "can only assign to a variable, an element of a local array, or one component of one");
            return false;
        }
        if (findLocal(base->name) < 0) {
            if (outputParam(base->name) >= 0) {
                d_.error(base->loc, quoted(base->name) + " is an output: only measure writes it");
                return false;
            }
            expr(base);  // reports unknown names
            if (isError(base->type)) return false;
            std::string what = base->ref == NameRef::Builtin   ? "it's a built-in value"
                               : base->ref == NameRef::Uniform ? "it's a uniform (read-only)"
                               : base->ref == NameRef::ArrayParam ? "it's an array parameter (read-only)"
                                                               : "it's an input";
            d_.error(base->loc, "can't assign to " + quoted(base->name) + ": " + what);
            return false;
        }
        expr(e);  // a variable, one component of one, or a field of a struct holding arrays (s.n: a StructField)
        if (isError(e->type)) return false;
        if (e->kind == ExprKind::Member && e->ref != NameRef::StructField && e->components.size() != 1) {
            d_.error(e->loc, "assign one component at a time, e.g. 'v.x = ...;'");
            return false;
        }
        return true;
    }

    // `t = v`, or `t op= v` rewritten to `t = t op v`. typedTarget: target already checked.
    void assign(Stmt* s, bool typedTarget = false) {
        if (!typedTarget && !lvalue(s->target)) {
            expr(s->value);
            return;
        }
        if (!typedTarget) expr(s->value);
        if (s->assignOp != AssignOp::Set) {
            static constexpr BinaryOp ops[] = {BinaryOp::Add, BinaryOp::Add, BinaryOp::Sub, BinaryOp::Mul, BinaryOp::Div};
            Expr* bin = ast_.newExpr(ExprKind::Binary, s->loc);
            bin->binaryOp = ops[static_cast<int>(s->assignOp)];
            bin->operands = {cloneLValue(s->target), s->value};
            if (typedTarget) expr(bin->operands[1]);
            binaryTyped(bin);
            s->value = bin;
            s->assignOp = AssignOp::Set;
        }
        if (isError(s->value->type) || isError(s->target->type)) return;
        if (s->target->kind == ExprKind::Output) {
            // One number fills every channel written: `out = 1.0`, `out.rgb = 0.5`.
            const Type t = s->target->type;
            if (!t.isScalar() && s->value->type.isScalar() && s->value->type.isNumeric()) {
                if (assignable(s->value, Type::floatType(), s->value->loc, "assigning to 'out'")) coerce(s->value, t);
                return;
            }
            assignable(s->value, t, s->value->loc, "assigning to 'out'");
            return;
        }
        const Expr* base = s->target->kind == ExprKind::Member ? s->target->operands[0] : s->target;
        const std::string name = base->kind == ExprKind::Index ? std::string(base->operands[0]->name) + "[...]" : std::string(base->name);
        assignable(s->value, s->target->type, s->value->loc, "assigning to " + quoted(name));
    }

    Expr* cloneLValue(const Expr* t) {
        Expr* c = ast_.newExpr(t->kind, t->loc);
        *c = *t;
        if (t->kind == ExprKind::Member) c->operands = {cloneLValue(t->operands[0])};
        return c;
    }

    // ---- expressions ---------------------------------------------------------------------

    void expr(Expr*& e) {
        switch (e->kind) {
        case ExprKind::IntLit: e->type = Type::intType(); return;
        case ExprKind::RealLit:
            e->type = e->realSuffix == 'f'   ? Type::floatType()
                      : e->realSuffix == 'd' ? Type::doubleType()
                                             : Type::untypedReal();
            return;
        case ExprKind::BoolLit: e->type = Type::boolType(); return;
        case ExprKind::Name: name(e); return;
        case ExprKind::Unary: unary(e); return;
        case ExprKind::Binary:
            expr(e->operands[0]);
            expr(e->operands[1]);
            binaryTyped(e);
            return;
        case ExprKind::Ternary: ternary(e); return;
        case ExprKind::Call: call(e); return;
        case ExprKind::StringLit:
            fail(e, e->loc, "text in quotes only names a colorspace, display or view, e.g. color_transform(c, \"ACEScg\", \"ACES2065-1\")");
            return;
        case ExprKind::Member: member(e); return;
        case ExprKind::Index: index(e); return;
        case ExprKind::Convert:
        case ExprKind::Construct:
        case ExprKind::AtFrame: atFrame(e); return;
        case ExprKind::Sample:
        case ExprKind::Output: return;  // created by sema, already typed
        }
    }

    void name(Expr* e) {
        if (desugarIn(e)) return call(e);
        if (e->name == "in") {
            fail(e, e->loc, "'in' is the first input at (x, y), but the script declares no inputs; declare one, e.g. 'input src;'");
            return;
        }
        if (isOutForm(e)) return output(e, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"});
        if (findLocal(e->name) < 0 && arrayParamIndex(e->name) >= 0) {
            fail(e, e->loc, quoted(e->name) + " is an array parameter; pick an element like " + std::string(e->name) + "[i]");
            return;
        }
        if (const int k = findLocal(e->name) < 0 ? inputParamIndex(e->name) : -1; k >= 0) {
            const std::string n(e->name);
            fail(e, e->loc, func_->params[static_cast<std::size_t>(k)].inputArray
                                ? quoted(n) + " is an array of inputs: read one as " + n + "[i](x, y); " + n + ".length is how many there are"
                                : "input " + quoted(n) + " is read with a position and channel, e.g. " + n + "(x, y).rgb");
            return;
        }
        if (const int id = findLocal(e->name); id >= 0) {
            if (localArrayLength(id) > 0) {
                fail(e, e->loc, quoted(e->name) + " is an array; pick an element like " + std::string(e->name) + "[i] (" + std::string(e->name) +
                                    ".length is how many there are)");
                return;
            }
            e->ref = NameRef::Local;
            e->refIndex = id;
            e->type = varType(id);
            return;
        }
        if (auto v = builtinVar(e->name)) {
            e->ref = NameRef::Builtin;
            e->refIndex = static_cast<int>(*v);
            e->type = Type::intType();
            return;
        }
        if (isCamera(e->name)) {
            fail(e, e->loc, cameraUse(e->name));
            return;
        }
        if (isCircle(e->name)) {
            fail(e, e->loc, circleUse(e->name));
            return;
        }
        if (isInputArray(e->name)) {
            fail(e, e->loc, quoted(e->name) + " is an array of inputs: read one as " + std::string(e->name) + "[i](x, y); " +
                                std::string(e->name) + ".length is how many there are");
            return;
        }
        if (parseRotOrder(e->name)) {
            fail(e, e->loc, quoted(e->name) + " is a rotation order; use it as rotation(angles, " + std::string(e->name) + ")");
            return;
        }
        if (displayParam(e->name) >= 0) {
            fail(e, e->loc, quoted(e->name) + " is a display and view, not a value: use it in color_display(c, " + std::string(e->name) + ", forward)");
            return;
        }
        if (pathParam(e->name) >= 0) {
            const std::string n(e->name);
            fail(e, e->loc, quoted(n) + " is a path, not a value: use it in draw(" + n + ", width), fill(" + n + "), path_distance(" + n +
                                "), path_at(" + n + ", t), path_tangent(" + n + ", t) or path_length(" + n + ")");
            return;
        }
        if (channelParam(e->name) >= 0) {
            fail(e, e->loc, quoted(e->name) + " is a channel, not a value: read it as an input's channel, e.g. matte(x, y)." + std::string(e->name));
            return;
        }
        if (isColorspaceParam(e->name)) {
            fail(e, e->loc, quoted(e->name) + " is a colorspace, not a value: use it in color_transform(c, " + std::string(e->name) +
                                ", \"...\") or color_display(c, display, view, forward, " + std::string(e->name) + ")");
            return;
        }
        if (isColorKeyword(e->name)) {
            const bool dir = e->name == "forward" || e->name == "inverse";
            fail(e, e->loc, quoted(e->name) + (dir ? " is a direction: use it in color_display(c, display, view, " : " is a standard: use it in rgb_to_ycbcr(c, ") +
                                std::string(e->name) + ")");
            return;
        }
        if (const int u = findUniform(e->name); u >= 0) {
            e->ref = NameRef::Uniform;
            e->refIndex = u;
            const UniformDecl& d = host_.uniforms[static_cast<std::size_t>(u)];
            if (outputParam(e->name) >= 0) {
                if (inMeasure_) {
                    fail(e, e->loc, "measure can't read " + quoted(e->name) + " (it's only known once every pixel is measured): write it as " +
                                        measureForms(e->name));
                    return;
                }
                if (FuncUse* use = currentUse(); use && use->readsOutput.empty()) use->readsOutput = e->name;
            }
            if (d.arrayLength > 0) {
                fail(e, e->loc, quoted(e->name) + " is an array; pick an element like " + std::string(e->name) + "[i]");
                return;
            }
            e->type = d.type;
            return;
        }
        if (const int in = findInput(e->name); in >= 0) {
            e->ref = NameRef::Input;
            e->refIndex = in;
            fail(e, e->loc, "input " + quoted(e->name) + " is read with a position and channel, e.g. " +
                                std::string(e->name) + "(x, y).rgb");
            return;
        }
        if (parseTypeName(e->name)) {
            fail(e, e->loc, quoted(e->name) + " is a type; make a value with " + std::string(e->name) + "(...)");
            return;
        }
        if (builtinFn(e->name)) {
            fail(e, e->loc, quoted(e->name) + " is a function; call it like " + std::string(e->name) + "(...)");
            return;
        }
        fail(e, e->loc, "unknown name " + quoted(e->name) + didYouMean(e->name, visibleNames()));
    }

    void unary(Expr* e) {
        expr(e->operands[0]);
        const Type t = e->operands[0]->type;
        if (isError(t)) {
            e->type = kError;
            return;
        }
        if (e->unaryOp == UnaryOp::Not) {
            if (!t.isBool()) {
                finish(e->operands[0]);
                fail(e, e->loc, "'!' needs true/false, found " + typeName(e->operands[0]->type));
                return;
            }
            e->type = t;
            return;
        }
        if (!t.isNumeric()) {
            fail(e, e->loc, quoted(opSpelling(e->unaryOp)) + " needs a number, found " + typeName(t));
            return;
        }
        e->type = t;  // stays untyped for -0.5
    }

    // Types a Binary whose operands are already typed.
    void binaryTyped(Expr* e) {
        Expr*& L = e->operands[0];
        Expr*& R = e->operands[1];
        const Type a = L->type, b = R->type;
        if (isError(a) || isError(b)) {
            e->type = kError;
            return;
        }
        const std::string op = quoted(opSpelling(e->binaryOp));
        auto mismatch = [&] {
            finish(L);
            finish(R);
            fail(e, e->loc, "can't use " + op + " on " + typeName(L->type) + " and " + typeName(R->type));
        };

        switch (e->binaryOp) {
        case BinaryOp::And:
        case BinaryOp::Or:
            if (!a.isBool() || !b.isBool()) return mismatch();
            e->type = Type::boolType();
            return;
        case BinaryOp::Eq:
        case BinaryOp::Ne:
        case BinaryOp::Lt:
        case BinaryOp::Le:
        case BinaryOp::Gt:
        case BinaryOp::Ge: {
            const bool eq = e->binaryOp == BinaryOp::Eq || e->binaryOp == BinaryOp::Ne;
            if (eq && a.isBool() && b.isBool()) {
                e->type = Type::boolType();
                return;
            }
            if (!a.isScalar() || !b.isScalar()) {
                if (a.isNumeric() && b.isNumeric()) {
                    finish(L);
                    finish(R);
                    fail(e, e->loc, op + " compares single numbers, not " + typeName(L->type) + " and " +
                                        typeName(R->type) + "; compare components, e.g. 'a.x " +
                                        std::string(opSpelling(e->binaryOp)) + " b.x'");
                    return;
                }
                return mismatch();
            }
            const auto k = commonKind(a, b);
            if (!k) return mismatch();
            const Scalar kind = *k == Scalar::UntypedReal ? Scalar::Float : *k;
            coerce(L, Type{kind, 1, 1});
            coerce(R, Type{kind, 1, 1});
            e->type = Type::boolType();
            return;
        }
        case BinaryOp::Mod: {
            if (a != Type::intType() || b != Type::intType()) {
                finish(L);
                finish(R);
                fail(e, e->loc, "'%' needs two ints, found " + typeName(L->type) + " and " + typeName(R->type));
                return;
            }
            e->type = Type::intType();
            return;
        }
        case BinaryOp::Add:
        case BinaryOp::Sub:
        case BinaryOp::Mul:
        case BinaryOp::Div: break;
        }

        const auto k = commonKind(a, b);
        if (!k) return mismatch();
        if (e->binaryOp == BinaryOp::Mul && (a.isMatrix() || b.isMatrix()) && !a.isScalar() && !b.isScalar()) {
            const Scalar kind = *k == Scalar::UntypedReal ? Scalar::Float : *k;
            const int n = a.isMatrix() ? a.rows : b.rows;  // 3 or 4: both sides must agree
            const Type m = Type::mat(kind, n), v = Type::vec(kind, n);
            if (a.isMatrix() && b.isMatrix() && a.rows == b.rows) {
                e->mulKind = MulKind::MatMat;
                e->type = m;
                coerce(L, m);
                coerce(R, m);
            } else if (a.isMatrix() && b.isVector() && b.rows == n) {
                e->mulKind = MulKind::MatVec;
                e->type = v;
                coerce(L, m);
                coerce(R, v);
            } else if (b.isMatrix() && a.isVector() && a.rows == n) {
                e->mulKind = MulKind::VecMat;
                e->type = v;
                coerce(L, v);
                coerce(R, m);
            } else {
                return mismatch();
            }
            return;
        }
        // Componentwise: same shape, or one side a scalar that is splatted.
        Type shape;
        if (a.rows == b.rows && a.cols == b.cols) shape = a;
        else if (a.isScalar()) shape = b;
        else if (b.isScalar()) shape = a;
        else return mismatch();
        if (shape.isMatrix() && e->binaryOp == BinaryOp::Div && !b.isScalar()) return mismatch();
        if (*k == Scalar::UntypedReal) {  // both untyped scalars: stays untyped until it meets a type
            e->type = Type::untypedReal();
            return;
        }
        e->type = shape.withScalar(*k);
        coerce(L, e->type);
        coerce(R, e->type);
    }

    void ternary(Expr* e) {
        condition(e->operands[0], "?:");
        expr(e->operands[1]);
        expr(e->operands[2]);
        Expr*& A = e->operands[1];
        Expr*& B = e->operands[2];
        if (isError(e->operands[0]->type) || isError(A->type) || isError(B->type)) {
            e->type = kError;
            return;
        }
        if (A->type.isBool() && B->type.isBool()) {
            e->type = Type::boolType();
            return;
        }
        if ((A->type.isStruct() || B->type.isStruct()) && A->type == B->type) {
            e->type = A->type;
            return;
        }
        const auto k = commonKind(A->type, B->type);
        const bool sameShape = A->type.rows == B->type.rows && A->type.cols == B->type.cols;
        if (!k || !sameShape) {
            finish(A);
            finish(B);
            fail(e, e->loc, "the two sides of '?:' have different types: " + typeName(A->type) + " and " + typeName(B->type));
            return;
        }
        if (*k == Scalar::UntypedReal) {
            e->type = Type::untypedReal();
            return;
        }
        e->type = A->type.withScalar(*k);
        coerce(A, e->type);
        coerce(B, e->type);
    }

    void index(Expr* e) {
        Expr* base = e->operands[0];
        expr(e->operands[1]);
        if (base->kind == ExprKind::Member) {  // an array field's element: s.pts[i], hs[k].pts[i]
            arrayOk_ = true;
            expr(e->operands[0]);
            arrayOk_ = false;
            base = e->operands[0];
            if (isError(base->type)) return void(e->type = kError);
            if (!fieldArray(base)) return void(fail(e, e->loc, "only arrays can be indexed with [...]"));
            e->ref = NameRef::StructField;
            e->arrayLength = base->arrayLength;
            if (isError(e->operands[1]->type)) return void(e->type = kError);
            if (e->operands[1]->type != Type::intType()) {
                finish(e->operands[1]);
                fail(e, e->operands[1]->loc, "an array index must be an int, found " + typeName(e->operands[1]->type) + "; use int(...)");
                return;
            }
            e->type = base->type;
            return;
        }
        if (base->kind == ExprKind::Name) {
            if (const auto [id, length] = localArray(base->name); length > 0) {  // a local array's element
                const Type t = varType(id);
                base->ref = NameRef::Local;
                base->refIndex = id;
                base->type = t;
                base->arrayLength = length;
                e->ref = NameRef::Local;
                e->refIndex = id;
                e->arrayLength = length;
                if (isError(e->operands[1]->type)) return void(e->type = kError);
                if (e->operands[1]->type != Type::intType()) {
                    finish(e->operands[1]);
                    fail(e, e->operands[1]->loc, "an array index must be an int, found " + typeName(e->operands[1]->type) + "; use int(...)");
                    return;
                }
                e->type = t;
                return;
            }
        }
        if (base->kind == ExprKind::Name && findLocal(base->name) < 0 && arrayParamIndex(base->name) >= 0) {
            const int k = arrayParamIndex(base->name);
            const FuncDecl::Param& p = func_->params[static_cast<std::size_t>(k)];
            base->ref = NameRef::ArrayParam;
            base->refIndex = k;
            base->type = p.type;
            base->arrayLength = p.arrayLength;
            e->ref = NameRef::ArrayParam;
            e->refIndex = k;
            if (isError(e->operands[1]->type)) return void(e->type = kError);
            if (e->operands[1]->type != Type::intType()) {
                finish(e->operands[1]);
                fail(e, e->operands[1]->loc, "an array index must be an int, found " + typeName(e->operands[1]->type) + "; use int(...)");
                return;
            }
            e->type = p.type;
            return;
        }
        const int u = base->kind == ExprKind::Name ? findUniform(base->name) : -1;
        if (u < 0 || host_.uniforms[static_cast<std::size_t>(u)].arrayLength == 0 || findLocal(base->name) >= 0) {
            if (base->kind == ExprKind::Name) expr(e->operands[0]);  // report unknown names first
            if (!isError(e->operands[0]->type)) fail(e, e->loc, "only uniform arrays can be indexed with [...]");
            else e->type = kError;
            return;
        }
        base->ref = NameRef::Uniform;
        base->refIndex = u;
        base->type = host_.uniforms[static_cast<std::size_t>(u)].type;
        e->ref = NameRef::Uniform;
        e->refIndex = u;
        const Type it = e->operands[1]->type;
        if (isError(it)) {
            e->type = kError;
            return;
        }
        if (it != Type::intType()) {
            finish(e->operands[1]);
            fail(e, e->operands[1]->loc, "an array index must be an int, found " + typeName(e->operands[1]->type) + "; use int(...)");
            return;
        }
        e->type = base->type;
    }

    // ---- param@(frame) ------------------------------------------------------------------------

    // `gain@(f)` -> `gain@frames[f - @frame0]`: the hidden per-frame table compile() declared for
    // the param, indexed from the table's first frame (the node fills both per call).
    void atFrame(Expr* e) {
        const std::string name(e->name);
        if (isCamera(name)) {
            expr(e->operands[0]);
            fail(e, e->loc, cameraUse(name + "@(...)"));
            return;
        }
        if (isCircle(name)) {
            expr(e->operands[0]);
            fail(e, e->loc, circleUse(name + "@(...)"));
            return;
        }
        if (channelParam(name) >= 0) {
            expr(e->operands[0]);
            fail(e, e->loc, quoted(name) + " is a channel: it has one value for every frame (not animatable), so it has no @(...); read another frame as matte(x, y, f)." + name);
            return;
        }
        if (isColorspaceParam(name) || displayParam(name) >= 0) {
            expr(e->operands[0]);
            fail(e, e->loc, quoted(name) + " is a colorspace or display: it has one value for every frame (not animatable), so it has no @(...)");
            return;
        }
        if (pathParam(name) >= 0) {
            expr(e->operands[0]);
            fail(e, e->loc, quoted(name) + " is a path: draw it or read it at the current frame (path_at(" + name + ", t)); it has no @(...)");
            return;
        }
        const int u = findUniform(name);
        Expr*& f = e->operands[0];
        const int out = outputParam(name);
        std::optional<FrameFormula> formula;
        if (out >= 0) formula = FrameFormula::from(*f, ast_);
        expr(f);
        if (out >= 0) return outputAtFrame(e, out, formula);
        if (u < 0 || !host_.uniforms[static_cast<std::size_t>(u)].param) {
            fail(e, e->loc, quoted(name) + "@(...) reads a param at another frame, but " + quoted(name) + " isn't a param");
            return;
        }
        if (host_.uniforms[static_cast<std::size_t>(u)].arrayLength > 0) {
            fail(e, e->loc, "array params can't be read at another frame (" + quoted(name) + " is an array)");
            return;
        }
        if (isError(f->type)) {
            e->type = kError;
            return;
        }
        if (f->type != Type::intType()) {
            finish(f);
            fail(e, f->loc, "the frame in " + name + "@(...) must be an int, found " + typeName(f->type) + "; use int(...)");
            return;
        }
        // Which frames: exact offsets from `frame`, or computed (the node's frame window).
        auto isFrame = [](const Expr* x) { return x->kind == ExprKind::Name && x->ref == NameRef::Builtin && x->refIndex == int(BuiltinVar::Frame); };
        std::optional<int> offset;
        if (isFrame(f)) offset = 0;
        else if (f->kind == ExprKind::Binary && (f->binaryOp == BinaryOp::Add || f->binaryOp == BinaryOp::Sub) && isFrame(f->operands[0]) &&
                 f->operands[1]->kind == ExprKind::IntLit && f->operands[1]->intValue < (1 << 20))
            offset = int(f->binaryOp == BinaryOp::Add ? f->operands[1]->intValue : -f->operands[1]->intValue);
        else if (f->kind == ExprKind::Binary && f->binaryOp == BinaryOp::Add && isFrame(f->operands[1]) &&
                 f->operands[0]->kind == ExprKind::IntLit && f->operands[0]->intValue < (1 << 20))
            offset = int(f->operands[0]->intValue);
        Ast::ParamFrames& pf = ast_.paramFrames;
        if (offset) {
            pf.minOffset = pf.exact ? std::min(pf.minOffset, *offset) : *offset;
            pf.maxOffset = pf.exact ? std::max(pf.maxOffset, *offset) : *offset;
            pf.exact = true;
        } else if (!pf.computed) {
            pf.computed = true;
            pf.computedAt = f->loc;
        }
        pf.used = true;

        tableRead(e, findUniform(name + "@frames"), uniformName(findUniform("@frame0"), e->loc));
    }

    Expr* uniformName(int u, SourceLoc loc) {
        Expr* n = ast_.newExpr(ExprKind::Name, loc);
        n->name = host_.uniforms[static_cast<std::size_t>(u)].name;
        n->ref = NameRef::Uniform;
        n->refIndex = u;
        n->type = host_.uniforms[static_cast<std::size_t>(u)].type;
        return n;
    }

    // e (its operand the typed frame f) becomes `table[f - first]`.
    void tableRead(Expr* e, int table, Expr* first) {
        Expr* f = e->operands[0];
        Expr* base = uniformName(table, e->loc);
        Expr* idx = ast_.newExpr(ExprKind::Binary, f->loc);
        idx->binaryOp = BinaryOp::Sub;
        idx->operands = {f, first};
        binaryTyped(idx);
        e->kind = ExprKind::Index;
        e->operands = {base, idx};
        e->ref = NameRef::Uniform;
        e->refIndex = table;
        e->type = base->type;
    }

    // `level@(f)` of output k: the hidden uniform compile() declared for the formula, or its table.
    void outputAtFrame(Expr* e, int k, const std::optional<FrameFormula>& formula) {
        const OutputDecl& o = ast_.outputParams[static_cast<std::size_t>(k)];
        const std::string name(o.name);
        Expr* f = e->operands[0];
        if (inMeasure_) {
            fail(e, e->loc, "measure can't read " + quoted(name) + ", at any frame: a value that depends on its own earlier ones would need every frame before it");
            return;
        }
        if (FuncUse* use = currentUse(); use && use->readsOutput.empty()) use->readsOutput = name;
        if (isError(f->type)) {
            e->type = kError;
            return;
        }
        if (f->type != Type::intType()) {
            finish(f);
            fail(e, f->loc, "the frame in " + name + "@(...) must be an int, found " + typeName(f->type) + "; use int(...)");
            return;
        }
        if (!formula && !o.frames) {
            fail(e, f->loc, "the frames an output is read at must be known before rendering (`frame`, whole numbers and int params with + - min max clamp); "
                            "for any other frame add 'frames N' to the declaration of " + quoted(name) + " (N frames either side)");
            return;
        }
        for (const OutputRead& r : ast_.outputReads) {
            if (r.output != k || r.at != formula) continue;
            if (!formula) return tableRead(e, r.uniform, uniformName(r.firstUniform, e->loc));
            Expr* v = uniformName(r.uniform, e->loc);
            *e = *v;
            return;
        }
        fail(e, e->loc, "internal: no uniform for " + name + "@(...)");
    }

    // ---- in / out ---------------------------------------------------------------------------

    static bool isOutName(const Expr* e) { return e->kind == ExprKind::Name && e->name == "out"; }

    // `out`, `out.rgb`, `out.depth.Z` (`out` can't be a local: declare() rejects the name).
    bool isOutForm(const Expr* e) const {
        if (isOutName(e)) return true;
        if (e->kind != ExprKind::Member) return false;
        const Expr* o = e->operands[0];
        if (isOutName(o)) return true;
        return o->kind == ExprKind::Member && isOutName(o->operands[0]) && !shortcutChannels(o->name);
    }

    // The variable holding output channel `name`, created on first use.
    int outVar(const std::string& name) {
        for (const auto& o : ast_.outputs)
            if (o.name == name) return o.var;
        const int id = static_cast<int>(ast_.varTypes.size());
        ast_.varTypes.push_back(Type::floatType());
        ast_.outputs.push_back({name, id});
        return id;
    }

    // Turn an out form into an Output node over `channels`.
    void output(Expr* e, std::vector<std::string> channels) {
        if (func_) {
            fail(e, e->loc, "a function can't use 'out': return the value, and set 'out' in the script");
            return;
        }
        if (inMeasure_) {
            fail(e, e->loc, "measure can't write out (or read it): it runs before the image is made, and only computes outputs");
            return;
        }
        ast_.splatUsesOut = true;
        e->kind = ExprKind::Output;
        e->name = "out";
        e->operands.clear();
        e->components.clear();
        for (const std::string& c : channels) e->components.push_back(outVar(c));
        e->channels = std::move(channels);
        const int n = static_cast<int>(e->components.size());
        e->type = n == 1 ? Type::floatType() : Type::vec(Scalar::Float, n);
    }

    // `in` is input A at this pixel: rewritten in place to the call A(x, y). False if e isn't `in`.
    bool desugarIn(Expr* e) {
        if (e->kind != ExprKind::Name || e->name != "in" || !host_.hasFirstInput()) return false;
        Expr* px = ast_.newExpr(ExprKind::Name, e->loc);
        px->name = "x";
        Expr* py = ast_.newExpr(ExprKind::Name, e->loc);
        py->name = "y";
        e->kind = ExprKind::Call;  // keeps the name `in`, which findInput() maps to input 0
        e->operands = {px, py};
        return true;
    }

    // ---- member access: swizzles and input samples ---------------------------------------

    bool isInputCall(const Expr* e) const {
        if (e->kind != ExprKind::Call || findLocal(e->name) >= 0) return false;
        if (const int k = inputParamIndex(e->name); k >= 0) return func_->params[static_cast<std::size_t>(k)].inputArray == (e->arrayIndex != nullptr);
        return e->arrayIndex ? isInputArray(e->name) : findInput(e->name) >= 0;
    }

    void member(Expr* e) {
        const bool arrayOk = std::exchange(arrayOk_, false);  // an array field is wanted here (s.pts[i], arguments)
        Expr* obj = e->operands[0];
        if (obj->kind == ExprKind::Name && findLocal(obj->name) < 0) {
            if (const int k = inputParamIndex(obj->name); k >= 0 && func_->params[static_cast<std::size_t>(k)].inputArray) {
                if (e->name != "length") {
                    fail(e, e->loc, "an input array has '.length' (how many there are); read an element as " + std::string(obj->name) + "[i](x, y)");
                    return;
                }
                e->kind = ExprKind::Name;  // the passed array's length: a constant per call (lowering)
                e->ref = NameRef::InputParam;
                e->refIndex = k;
                e->builtin = 0;
                e->operands.clear();
                e->type = Type::intType();
                return;
            }
        }
        if (obj->kind == ExprKind::Name && isInputArray(obj->name)) {
            const ArrayInput& array = *findArray(obj->name);
            if (e->name != "length") {
                fail(e, e->loc, "an input array has '.length' (how many there are); read an element as " + array.name + "[i](x, y)");
                return;
            }
            e->kind = ExprKind::IntLit;  // a constant: the node recompiles when the count changes
            e->intValue = array.length;
            e->operands.clear();
            e->type = Type::intType();
            return;
        }
        // An array's length (a parameter or a uniform array, or an array parameter): a constant.
        if (obj->kind == ExprKind::Name && e->name == "length" && (findLocal(obj->name) < 0 || localArray(obj->name).second > 0)) {
            int length = 0;
            if (const int n = localArray(obj->name).second; n > 0) length = n;
            else if (const int k = arrayParamIndex(obj->name); k >= 0) length = func_->params[static_cast<std::size_t>(k)].arrayLength;
            else if (const int u = findUniform(obj->name); u >= 0) length = host_.uniforms[static_cast<std::size_t>(u)].arrayLength;
            if (length > 0) {
                e->kind = ExprKind::IntLit;
                e->intValue = length;
                e->operands.clear();
                e->type = Type::intType();
                return;
            }
        }
        if (obj->kind == ExprKind::Name) {
            if (const int param = pathParam(obj->name); param >= 0) {
                if (e->name != "shapes") {
                    fail(e, e->loc, "a path has no '." + std::string(e->name) + "'; it has .shapes (how many shapes it holds)");
                    return;
                }
                const SourceLoc loc = e->loc;
                e->kind = ExprKind::Call;
                e->name = "@shapes";
                e->operands = {intLit(pathSite(param), loc)};
                e->builtin = static_cast<int>(BuiltinFn::PathShapes);
                e->type = Type::intType();
                return;
            }
        }
        if (isCameraExpr(obj)) {
            const auto m = std::find(std::begin(kCameraMembers), std::end(kCameraMembers), e->name);
            if (m == std::end(kCameraMembers)) {
                if (obj->kind == ExprKind::AtFrame) expr(obj->operands[0]);
                fail(e, e->loc, "a camera has no '." + std::string(e->name) + "'; it has .rotation (dmat3, camera -> world), "
                                ".position (dvec3), .focal and .haperture (double, mm)");
                return;
            }
            std::array<Expr*, 4> parts{};
            if (!cameraParts(obj, parts)) {
                e->type = kError;
                return;
            }
            *e = *parts[static_cast<std::size_t>(m - std::begin(kCameraMembers))];
            return;
        }
        if ((obj->kind == ExprKind::Name || obj->kind == ExprKind::AtFrame) && isCircle(obj->name)) {
            const auto m = std::find(std::begin(kCircleMembers), std::end(kCircleMembers), e->name);
            if (m == std::end(kCircleMembers)) {
                if (obj->kind == ExprKind::AtFrame) expr(obj->operands[0]);
                fail(e, e->loc, "a circle has no '." + std::string(e->name) + "'; it has .center and .radius (vec2, pixels) and "
                                ".rotation (float, turns: 1 = 360 degrees)");
                return;
            }
            const std::size_t member = static_cast<std::size_t>(m - std::begin(kCircleMembers));
            std::vector<std::string> names;
            for (std::size_t k = 0; k < std::size(kCircleMembers); ++k) names.push_back(circleMemberName(obj->name, k));
            std::vector<Expr*> parts(names.size());
            if (!memberParts(obj, names, parts)) {
                e->type = kError;
                return;
            }
            *e = *parts[member];
            return;
        }
        desugarIn(obj);
        if (obj->kind == ExprKind::Member) desugarIn(obj->operands[0]);
        if (isOutForm(e)) {
            // out.layer.chan, or out.rgb / out.a ...
            if (obj->kind == ExprKind::Member) return output(e, {std::string(obj->name) + "." + std::string(e->name)});
            if (auto ch = shortcutChannels(e->name)) return output(e, std::move(*ch));
            fail(e, e->loc, "'." + std::string(e->name) + "' isn't a channel; use r, g, b, a (e.g. out.rgb), or layer and channel like out." +
                                std::string(e->name) + ".Z");
            return;
        }
        // A(x, y).layer.chan
        if (obj->kind == ExprKind::Member && isInputCall(obj->operands[0]) && !shortcutChannels(obj->name)) {
            sample(e, obj->operands[0], {std::string(obj->name) + "." + std::string(e->name)});
            return;
        }
        // A(x, y).rgb / .r / ... ; A(x, y).depth alone is a layer without a channel
        if (isInputCall(obj)) {
            if (auto ch = shortcutChannels(e->name)) {
                sample(e, obj, std::move(*ch));
                return;
            }
            // A channel param: the node puts the picked channel's name in place of "@ch:name" per call.
            if (channelParam(e->name) >= 0) {
                sample(e, obj, {std::string(kChannelParamPrefix) + std::string(e->name)});
                return;
            }
            fail(e, e->loc, "'." + std::string(e->name) + "' isn't a channel; use r, g, b, a (e.g. .rgb), or layer and channel like ." +
                                std::string(e->name) + ".Z");
            return;
        }
        if (e->name == "length" && obj->kind == ExprKind::Member) arrayOk_ = true;  // s.pts.length
        expr(e->operands[0]);
        arrayOk_ = false;
        const Type t = e->operands[0]->type;
        if (isError(t)) {
            e->type = kError;
            return;
        }
        if (fieldArray(e->operands[0])) {  // only .length gets here
            e->kind = ExprKind::IntLit;
            e->intValue = e->operands[0]->arrayLength;
            e->operands.clear();
            e->type = Type::intType();
            return;
        }
        if (t.isStruct()) return structMember(e, e->operands[0], arrayOk);
        if (!t.isVector()) {
            fail(e, e->loc, "'." + std::string(e->name) + "' needs a vector, found " + typeName(t));
            return;
        }
        e->components = swizzle(e->name, t.rows);
        if (e->components.empty()) {
            fail(e, e->loc, typeName(t) + " has no component '." + std::string(e->name) + "' (use x, y" +
                                (t.rows > 2 ? ", z" : "") + (t.rows > 3 ? ", w" : "") + " or r, g" +
                                (t.rows > 2 ? ", b" : "") + (t.rows > 3 ? ", a" : "") + ")");
            return;
        }
        const int n = static_cast<int>(e->components.size());
        e->type = n == 1 ? t.element() : Type::vec(t.scalar, n);
    }

    // Rewrite member node e into a Sample of input call `c` with the given channels.
    // Rewrite member node e into a Sample of input call `c` with the given channels.
    //   A(x, y[, frame])                 ints: the exact pixel
    //   A(px, py[, frame][, filter])     reals: a filtered read (default bilinear), computed in double
    //                                    if a position is double, else float
    // Input `in` is read (or handed to a function that reads it): measure can't read the feedback
    // input, as every measurement would then need every frame before it. False: reported.
    bool feedbackUse(Expr* e, int in) {
        if (host_.feedback < 0 || in != host_.feedback) return true;
        const std::string& n = host_.inputs[static_cast<std::size_t>(in)];
        if (inMeasure_) {
            fail(e, e->loc, "measure can't read " + quoted(n) + ": it's this node's own output");
            return false;
        }
        if (FuncUse* use = currentUse()) use->readsFeedback = n;
        return true;
    }

    void sample(Expr* e, Expr* c, std::vector<std::string> channels) {
        int in = findInput(c->name);
        Expr* arrayIndex = c->arrayIndex;
        const int inputParam = inputParamIndex(c->name);
        const ArrayInput* array = arrayIndex && inputParam < 0 ? findArray(c->name) : nullptr;
        if (inputParam >= 0) {  // through a function's input parameter: lowering picks the input
            in = inputParam;
            if (arrayIndex) {
                expr(arrayIndex);
                if (isError(arrayIndex->type)) {
                    e->type = kError;
                    return;
                }
                if (arrayIndex->type != Type::intType()) {
                    finish(arrayIndex);
                    fail(e, arrayIndex->loc, "an input array's index must be an int, found " + typeName(arrayIndex->type));
                    return;
                }
            }
        } else if (arrayIndex) {  // plates[i](...): a constant index in range reads that input; others pick at run time
            expr(arrayIndex);
            if (isError(arrayIndex->type)) {
                e->type = kError;
                return;
            }
            if (arrayIndex->type != Type::intType()) {
                finish(arrayIndex);
                fail(e, arrayIndex->loc, "an input array's index must be an int, found " + typeName(arrayIndex->type));
                return;
            }
            in = array->first;
            if (arrayIndex->kind == ExprKind::IntLit && arrayIndex->intValue >= 0 && arrayIndex->intValue < array->length) {
                in = array->first + static_cast<int>(arrayIndex->intValue);
                arrayIndex = nullptr;
            }
        }
        if (inputParam < 0 && !feedbackUse(e, in)) return;
        std::vector<Expr*> args = c->operands;
        e->kind = ExprKind::Sample;
        e->name = c->name;  // the input's name as written (for messages and dumps)
        e->refIndex = in;
        e->ref = inputParam >= 0 ? NameRef::InputParam : NameRef::Input;
        e->channels = std::move(channels);
        e->builtin = static_cast<int>(Filter::None);
        e->arrayIndex = arrayIndex;
        e->arrayLength = arrayIndex && array ? array->length : 0;
        const std::size_t n = e->channels.size();
        const std::string name(c->name);
        // A trailing filter name: only recognised as the last argument, after a position.
        Filter filter = Filter::None;
        if (!trailingFilter(e, args, 3, filter)) return;
        e->operands = args;
        e->type = n == 1 ? Type::floatType() : Type::vec(Scalar::Float, static_cast<int>(n));
        if (args.size() < 2 || args.size() > 3) {
            fail(e, c->loc, quoted(name) + " takes a position, optionally a frame and a filter: " + name + "(x, y), " +
                                name + "(x, y, frame) or " + name + "(px, py, frame, cubic)");
            return;
        }
        bool ok = true;
        for (Expr*& a : e->operands) {
            expr(a);
            if (isError(a->type)) ok = false;
        }
        if (!ok) {
            e->type = kError;
            return;
        }
        Expr*& px = e->operands[0];
        Expr*& py = e->operands[1];
        for (Expr* p : {px, py})
            if (!p->type.isScalar() || !p->type.isNumeric()) {
                finish(p);
                fail(e, p->loc, "a pixel position must be a number, found " + typeName(p->type));
                return;
            }
        if (e->operands.size() > 2 && e->operands[2]->type != Type::intType()) {
            finish(e->operands[2]);
            fail(e, e->operands[2]->loc, "the frame must be an int, found " + typeName(e->operands[2]->type) + "; use int(...)");
            return;
        }
        const bool exact = px->type == Type::intType() && py->type == Type::intType();
        if (exact) {
            if (filter != Filter::None) {
                fail(e, c->loc, "a filter needs real positions, e.g. " + name + "(float(x) + 0.5, float(y) + 0.5, " +
                                    std::string(filterName(filter)) + ")");
                return;
            }
            arrayVar(e);
            return;  // exact read: float channels
        }
        // Filtered: positions in one real kind; double if either is double.
        const Scalar kind = px->type.scalar == Scalar::Double || py->type.scalar == Scalar::Double ? Scalar::Double : Scalar::Float;
        coerce(px, Type{kind, 1, 1});
        coerce(py, Type{kind, 1, 1});
        e->builtin = static_cast<int>(filter == Filter::None ? Filter::Bilinear : filter);
        e->type = n == 1 ? Type{kind, 1, 1} : Type::vec(kind, static_cast<int>(n));
        arrayVar(e);
    }

    // A read of an input array element picked at run time merges into a variable of its type.
    void arrayVar(Expr* e) {
        if (!e->arrayIndex && e->ref != NameRef::InputParam) return;  // an input parameter may name an element picked at run time
        e->arrayVar = static_cast<int>(ast_.varTypes.size());
        ast_.varTypes.push_back(e->type);
    }

    // A filter keyword as the last of at least `minArgs` arguments: removed from args into `filter`.
    // A near-miss of a filter name that isn't a variable is an error ("did you mean").
    bool trailingFilter(Expr* e, std::vector<Expr*>& args, std::size_t minArgs, Filter& filter) {
        if (args.size() < minArgs || args.back()->kind != ExprKind::Name) return true;
        const std::string_view last = args.back()->name;
        if (auto f = parseFilter(last)) {
            filter = *f;
            args.pop_back();
            return true;
        }
        if (findLocal(last) < 0 && !builtinVar(last) && findUniform(last) < 0) {
            std::vector<std::string> names(std::begin(kFilterNames) + 1, std::end(kFilterNames));
            const std::string guess = closestMatch(last, names);
            if (!guess.empty()) {
                fail(e, args.back()->loc, "unknown filter " + quoted(last) + "; did you mean " + quoted(guess) + "?");
                return false;
            }
        }
        return true;
    }

    // write(px, py[, z][, value[, weight]][, filter]): adds the pixel `out` (every channel the
    // script uses, starting as the source pixel; the source's other channels are added by the
    // node) at (px, py). A number before the value is depth (depth-tested); the value is `out` or
    // a vec4, which replaces rgba in what this write adds (out itself is unchanged); a number after
    // it is the weight. Rewritten to a Splat statement whose call has exactly [px, py, weight
    // (double), z (double, 0 without depth)] plus the vec4 value as dvec4 when one was given;
    // builtin = the filter | kSplatDepth for depth-tested writes. Int positions write that exact
    // pixel (impulse at the pixel's centre, i + 0.5); real positions default to bilinear, and take
    // any filter.
    void splatStmt(Stmt* s) {
        Expr* c = s->value;
        const SourceLoc loc = c->loc;
        std::vector<Expr*> args = c->operands;
        Filter filter = Filter::None;
        if (!trailingFilter(c, args, 3, filter)) return;
        const auto usage = [&] {
            d_.error(loc, "write takes a position, optionally a depth, optionally a value (out or a vec4) and a weight, and "
                          "a filter: write(px, py), write(px, py, z), write(px, py, out, weight), write(px, py, z, in, 1.0, cubic)");
        };
        if (args.size() < 2 || args.size() > 5) return usage();
        // `out` as the value: the pixel as it is (the same as leaving the value out).
        int outAt = -1;
        bool ok = true;
        for (std::size_t k = 0; k < args.size(); ++k) {
            if (k >= 2 && isOutName(args[k]) && outAt < 0) {
                outAt = static_cast<int>(k);
                continue;
            }
            expr(args[k]);
            ok = ok && !isError(args[k]->type);
        }
        if (!ok) return;
        // The value: `out`, or the first vector after the position.
        int valueAt = outAt;
        if (valueAt < 0)
            for (std::size_t k = 2; k < args.size(); ++k)
                if (!args[k]->type.isScalar()) {
                    valueAt = static_cast<int>(k);
                    break;
                }
        const int numArgs = static_cast<int>(args.size());
        const int before = (valueAt < 0 ? numArgs : valueAt) - 2;  // numbers between the position and the value
        const int after = valueAt < 0 ? 0 : numArgs - valueAt - 1;
        if (before > 1 || after > 1) return usage();
        if (valueAt < 0 && func_) {
            d_.error(loc, "inside a function, write needs a vec4 value: write(px, py, value) ('out' belongs to the script)");
            return;
        }
        Expr* z = before == 1 ? args[2] : nullptr;
        Expr* w = after == 1 ? args[static_cast<std::size_t>(valueAt) + 1] : nullptr;
        Expr* value = valueAt >= 0 && valueAt != outAt ? args[static_cast<std::size_t>(valueAt)] : nullptr;
        if (!value) ast_.splatUsesOut = true;  // write(px, py) / write(px, py, out): the whole pixel
        if (outAt >= 0 && outAt != valueAt) return usage();
        if (outAt >= 0 && func_) {
            d_.error(args[static_cast<std::size_t>(outAt)]->loc, "a function can't use 'out': give write a vec4 value");
            return;
        }
        Expr* px = args[0];
        Expr* py = args[1];
        for (Expr* p : {px, py})
            if (!p->type.isScalar() || !p->type.isNumeric()) {
                finish(p);
                d_.error(p->loc, "a write position must be a number, found " + typeName(p->type));
                return;
            }
        const bool ix = px->type == Type::intType(), iy = py->type == Type::intType();
        if (ix != iy) {
            d_.error(loc, "write positions must both be whole pixels (ints) or both real (pixel centres at i + 0.5)");
            return;
        }
        if (ix) {
            if (filter != Filter::None) {
                d_.error(loc, "a filter needs real positions, e.g. write(float(x) + 0.5, float(y) + 0.5, v, " +
                                  std::string(filterName(filter)) + ")");
                return;
            }
            // The exact pixel: an impulse at its centre.
            filter = Filter::Impulse;
            for (Expr** p : {&px, &py}) {
                coerce(*p, Type::doubleType());
                Expr* half = ast_.newExpr(ExprKind::RealLit, (*p)->loc);
                half->realValue = 0.5;
                half->type = Type::doubleType();
                Expr* sum = ast_.newExpr(ExprKind::Binary, (*p)->loc);
                sum->binaryOp = BinaryOp::Add;
                sum->operands = {*p, half};
                sum->type = Type::doubleType();
                *p = sum;
            }
        }
        if (filter == Filter::None) filter = Filter::Bilinear;
        const Scalar kind = px->type.scalar == Scalar::Double || py->type.scalar == Scalar::Double ? Scalar::Double : Scalar::Float;
        coerce(px, Type{kind, 1, 1});
        coerce(py, Type{kind, 1, 1});
        if (value && (!value->type.isVector() || value->type.rows != 4 || !value->type.isReal())) {
            finish(value);
            d_.error(value->loc, "write takes a vec4 value (r, g, b, a) or out, found " + typeName(value->type) +
                                     (z ? "" : "; for a depth-tested write, the depth goes before it: write(px, py, z, value)"));
            return;
        }
        for (Expr* n : {z, w})
            if (n && (!n->type.isScalar() || !n->type.isNumeric())) {
                finish(n);
                d_.error(n->loc, std::string(n == z ? "a write depth" : "a write weight") + " must be a number, found " + typeName(n->type));
                return;
            }
        auto real = [&](double v) {
            Expr* e = ast_.newExpr(ExprKind::RealLit, loc);
            e->realValue = v;
            e->type = Type::doubleType();
            return e;
        };
        if (w) coerce(w, Type::doubleType());
        else w = real(1.0);
        if (z) coerce(z, Type::doubleType());
        c->operands = {px, py, w, z ? z : real(0.0)};
        if (value) {
            coerce(value, Type::vec(Scalar::Double, 4));
            c->operands.push_back(value);
        }
        // Every scatter adds rgba (the value replaces it); out's other channels as the script uses them.
        for (const char* ch : {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"}) outVar(ch);
        c->builtin = static_cast<int>(filter) | (z ? ir::kSplatDepth : 0);
        c->type = Type::voidType();
        s->kind = StmtKind::Splat;
    }

    // ---- calls: constructors, built-ins, inputs ------------------------------------------

    void call(Expr* e) {
        if (e->name == "write" && findLocal(e->name) < 0) {
            for (Expr*& a : e->operands) expr(a);
            fail(e, e->loc, "write(...) is a statement: put it on its own, not inside an expression");
            return;
        }
        if (isInputCall(e)) return sample(e, e, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"});  // bare: rgba
        if (findLocal(e->name) < 0 && inputParamIndex(e->name) >= 0) {  // isInputCall said no: the index is missing or extra
            if (e->arrayIndex) expr(e->arrayIndex);
            for (Expr*& a : e->operands) expr(a);
            const std::string n(e->name);
            fail(e, e->loc, e->arrayIndex ? quoted(n) + " is one input, not an array: read it as " + n + "(x, y)"
                                          : quoted(n) + " is an array of inputs: read one as " + n + "[i](x, y)");
            return;
        }
        if (!e->arrayIndex && isInputArray(e->name)) {
            for (Expr*& a : e->operands) expr(a);
            fail(e, e->loc, quoted(e->name) + " is an array of inputs: read one as " + std::string(e->name) + "[i](x, y)");
            return;
        }
        if (e->arrayIndex) {
            expr(e->arrayIndex);
            for (Expr*& a : e->operands) expr(a);
            fail(e, e->loc, quoted(e->name) + " isn't an input array; only those are called with an index, e.g. plates[i](x, y) "
                                              "after `input plates[];`");
            return;
        }
        if (e->name == "connected" && !functions_.count(e->name)) return connectedCall(e);
        if (auto t = parseTypeName(e->name)) return construct(e, *t);
        if (auto t = findLocal(e->name) < 0 ? structNamed(e->name) : std::nullopt) return structConstruct(e, *t);
        if ((e->name == "project" || e->name == "unproject" || e->name == "rotation") && !functions_.count(e->name))
            return cameraCall(e);
        if (isColorFunction(e->name) && !functions_.count(e->name)) return colorCall(e);
        if (isPathFunction(e->name) && !functions_.count(e->name)) return pathCall(e);
        const bool voidOk = voidCallOk_;  // only this call may be void, not one in its arguments
        voidCallOk_ = false;
        const auto userFn = functions_.find(e->name);
        for (std::size_t i = 0; i < e->operands.size(); ++i) {
            const FuncDecl::Param* p = userFn != functions_.end() && i < ast_.functions[static_cast<std::size_t>(userFn->second)].params.size()
                                           ? &ast_.functions[static_cast<std::size_t>(userFn->second)].params[i]
                                           : nullptr;
            if (p && p->input) inputArgument(e->operands[i], p->inputArray);
            else if (p && p->arrayLength > 0) arrayArgument(e->operands[i]);
            else expr(e->operands[i]);
        }
        voidCallOk_ = voidOk;
        for (Expr* a : e->operands)
            if (isError(a->type)) {
                e->type = kError;
                return;
            }
        if (auto it = functions_.find(e->name); it != functions_.end()) return userCall(e, it->second);
        if (func_ && e->name == func_->name) {
            fail(e, e->loc, quoted(e->name) + " can't call itself: recursion isn't supported");
            return;
        }
        if (auto fn = builtinFn(e->name)) return builtin(e, *fn);
        if (e->name == "**") return builtin(e, BuiltinFn::Pow);  // the operator (parser)
        std::vector<std::string> fns(std::begin(kBuiltinFnNames), std::end(kBuiltinFnNames));
        for (const auto& [n, i] : functions_) fns.emplace_back(n);
        for (const FuncDecl& f : ast_.functions)  // defined later in the script: say so
            if (f.name == e->name) {
                fail(e, e->loc, quoted(e->name) + " is defined further down (line " + std::to_string(f.nameLoc.line) +
                                    "); define a function before the code that calls it");
                return;
            }
        fail(e, e->loc, "unknown function " + quoted(e->name) + didYouMean(e->name, fns));
    }

    // ---- paths (path.h) ------------------------------------------------------------------------

    static bool isPathFunction(std::string_view n) {
        return n == "draw" || n == "fill" || n == "path_distance" || n == "path_at" || n == "path_tangent" || n == "path_length";
    }
    // A `param path` (its index in ast_.params, or -1), not hidden by a local.
    int pathParam(std::string_view n) const {
        if (findLocal(n) >= 0) return -1;
        for (std::size_t k = 0; k < ast_.params.size(); ++k)
            if (ast_.params[k].path && ast_.params[k].name == n) return static_cast<int>(k);
        return -1;
    }
    Expr* realLit(double v, SourceLoc loc) {
        Expr* r = ast_.newExpr(ExprKind::RealLit, loc);
        r->realValue = v;
        r->type = Type::floatType();
        return r;
    }
    // vec2(float(x) + 0.5, float(y) + 0.5): the pixel's centre, typed like any expression.
    Expr* pixelCentre(SourceLoc loc) {
        Expr* v = ast_.newExpr(ExprKind::Call, loc);
        v->name = "vec2";
        for (const char* axis : {"x", "y"}) {
            Expr* n = ast_.newExpr(ExprKind::Name, loc);
            n->name = axis;
            Expr* f = ast_.newExpr(ExprKind::Call, loc);
            f->name = "float";
            f->operands = {n};
            Expr* half = ast_.newExpr(ExprKind::RealLit, loc);
            half->realValue = 0.5;
            Expr* sum = ast_.newExpr(ExprKind::Binary, loc);
            sum->binaryOp = BinaryOp::Add;
            sum->operands = {f, half};
            v->operands.push_back(sum);
        }
        expr(v);
        return v;
    }

    // The site of a path param (one per param used).
    int pathSite(int param) {
        for (std::size_t k = 0; k < ast_.pathSites.size(); ++k)
            if (ast_.pathSites[k] == param) return static_cast<int>(k);
        ast_.pathSites.push_back(param);
        return static_cast<int>(ast_.pathSites.size() - 1);
    }

    // draw(p, width[, softness[, t0, t1]]), fill(p[, softness]), path_distance(p[, pos]),
    // path_at(p, t), path_tangent(p, t), path_length(p): the path param becomes its site (one per
    // param), the rest floats, with defaults filled in (BuiltinFn's operand lists).
    void pathCall(Expr* e) {
        const std::string name(e->name);
        // draw: cap and join keywords last (round, butt, square / round, miter, bevel), and the
        // width may be taper(start, end) (along the length).
        StrokeCap cap = StrokeCap::Round;
        StrokeJoin join = StrokeJoin::Round;
        Expr* taperEnd = nullptr;
        // fill: nonzero (0) or evenodd (1), and the feather's falloff (linear, smooth, smoother:
        // bits 1-2), keywords last in either order.
        int fillRule = 0;
        if (name == "fill") {
            auto keyword = [&](const Expr* a) {
                return a->kind == ExprKind::Name && findLocal(a->name) < 0 && findUniform(a->name) < 0 &&
                       (a->name == "evenodd" || a->name == "nonzero" || a->name == "linear" || a->name == "smooth" || a->name == "smoother");
            };
            bool ruleSet = false, falloffSet = false;
            while (e->operands.size() > 1 && keyword(e->operands.back())) {
                const Expr* k = e->operands.back();
                const bool isRule = k->name == "evenodd" || k->name == "nonzero";
                if ((isRule && ruleSet) || (!isRule && falloffSet)) {
                    fail(e, k->loc, isRule ? "fill takes one rule (nonzero or evenodd)" : "fill takes one feather falloff (linear, smooth or smoother)");
                    return;
                }
                if (isRule) fillRule |= k->name == "evenodd" ? 1 : 0, ruleSet = true;
                else fillRule |= (k->name == "linear" ? 1 : k->name == "smoother" ? 2 : 0) << 1, falloffSet = true;
                e->operands.pop_back();
            }
            for (std::size_t i = 1; i < e->operands.size(); ++i)
                if (keyword(e->operands[i])) {
                    fail(e, e->operands[i]->loc, "fill's rule and falloff keywords come after its numbers: fill(p, softness, evenodd, linear)");
                    return;
                }
        }
        if (name == "draw") {
            auto keyword = [&](const Expr* a) {
                return a->kind == ExprKind::Name && findLocal(a->name) < 0 && findUniform(a->name) < 0 &&
                       (a->name == "round" || a->name == "butt" || a->name == "square" || a->name == "miter" || a->name == "bevel");
            };
            bool capSet = false, joinSet = false;
            while (e->operands.size() > 1 && keyword(e->operands.back())) {
                const Expr* k = e->operands.back();
                const bool isCap = k->name == "butt" || k->name == "square", isJoin = k->name == "miter" || k->name == "bevel";
                if ((isCap && capSet) || (isJoin && joinSet)) {
                    fail(e, k->loc, std::string("draw takes one ") + (isCap ? "cap (round, butt or square)" : "join (round, miter or bevel)"));
                    return;
                }
                if (isCap) cap = k->name == "butt" ? StrokeCap::Butt : StrokeCap::Square, capSet = true;
                if (isJoin) join = k->name == "miter" ? StrokeJoin::Miter : StrokeJoin::Bevel, joinSet = true;
                e->operands.pop_back();
            }
            for (std::size_t i = 1; i < e->operands.size(); ++i)
                if (keyword(e->operands[i])) {
                    fail(e, e->operands[i]->loc, "draw's cap and join keywords come after its numbers: draw(p, width, softness, butt, miter)");
                    return;
                }
            if (e->operands.size() > 1) {
                Expr* w = e->operands[1];
                if (w->kind == ExprKind::Call && w->name == "taper" && !functions_.count("taper")) {
                    if (w->operands.size() != 2) {
                        fail(e, w->loc, "taper(start, end) takes the widths at the path's start and end");
                        return;
                    }
                    e->operands[1] = w->operands[0];
                    taperEnd = w->operands[1];
                    expr(taperEnd);
                    if (isError(taperEnd->type) || !assignable(taperEnd, Type::floatType(), taperEnd->loc, "the end width of taper")) {
                        e->type = kError;
                        return;
                    }
                }
            }
        }
        const std::size_t n = e->operands.size();
        auto usage = [&]() -> std::string {
            if (name == "draw")
                return "draw(p, width), draw(p, width, softness) or draw(p, width, softness, t0, t1), then optionally a cap "
                       "(round, butt, square) and a join (round, miter, bevel); width may be taper(start, end)";
            if (name == "fill") return "fill(p) or fill(p, softness), then optionally nonzero or evenodd and a feather falloff (linear, smooth, smoother)";
            if (name == "path_distance") return "path_distance(p) or path_distance(p, pos)";
            if (name == "path_length") return "path_length(p) or path_length(p, shape)";
            return name + "(p, t) or " + name + "(p, t, shape)";
        };
        Expr* first = n > 0 ? e->operands[0] : nullptr;
        const int param = first && first->kind == ExprKind::Name ? pathParam(first->name) : -1;
        for (std::size_t i = 1; i < n; ++i) expr(e->operands[i]);
        if (param < 0) {
            fail(e, first ? first->loc : e->loc, quoted(name) + " takes a path param first (`param path p;`): " + usage());
            return;
        }
        const bool ok = name == "draw"            ? (n == 2 || n == 3 || n == 5)
                        : name == "fill"          ? (n == 1 || n == 2)
                        : name == "path_distance" ? (n == 1 || n == 2)
                        : name == "path_length"   ? (n == 1 || n == 2)
                                                  : (n == 2 || n == 3);
        if (!ok) {
            fail(e, e->loc, quoted(name) + " is " + usage() + ", got " + std::to_string(n) + " arguments");
            return;
        }
        for (std::size_t i = 1; i < n; ++i)
            if (isError(e->operands[i]->type)) {
                e->type = kError;
                return;
            }
        // Arguments: numbers become float (pos a vec2, a shape index an int).
        std::vector<Expr*> args(e->operands.begin() + 1, e->operands.end());
        const bool posArg = name == "path_distance" && n == 2;
        const std::size_t shapeArg = name == "path_length" ? 0 : (name == "path_at" || name == "path_tangent") ? 1 : 99;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const Type want = posArg && i == 0 ? Type::vec(Scalar::Float, 2) : i == shapeArg ? Type::intType() : Type::floatType();
            if (!assignable(args[i], want, args[i]->loc, "this argument of " + quoted(name))) {
                e->type = kError;
                return;
            }
        }
        std::vector<Expr*> ops{intLit(pathSite(param), e->loc)};
        BuiltinFn fn;
        if (name == "draw") {
            fn = BuiltinFn::PathDraw;
            ops.push_back(pixelCentre(e->loc));
            ops.push_back(args[0]);                                      // width at the start
            ops.push_back(taperEnd ? taperEnd : realLit(0.0, e->loc));  // and at the end (taper; else unused)
            ops.push_back(args.size() > 1 ? args[1] : realLit(1.0, e->loc));
            ops.push_back(args.size() > 2 ? args[2] : realLit(0.0, e->loc));
            ops.push_back(args.size() > 3 ? args[3] : realLit(1.0, e->loc));
            ops.push_back(intLit(strokeStyle(cap, join) | (taperEnd ? kStrokeTaper : 0), e->loc));
        } else if (name == "fill") {
            fn = BuiltinFn::PathFill;
            ops.push_back(pixelCentre(e->loc));
            ops.push_back(args.empty() ? realLit(1.0, e->loc) : args[0]);
            ops.push_back(intLit(fillRule, e->loc));
        } else if (name == "path_distance") {
            fn = BuiltinFn::PathDistance;
            ops.push_back(args.empty() ? pixelCentre(e->loc) : args[0]);
        } else if (name == "path_at" || name == "path_tangent") {
            fn = name == "path_at" ? BuiltinFn::PathAt : BuiltinFn::PathTangent;
            ops.push_back(args[0]);
            ops.push_back(args.size() > 1 ? args[1] : intLit(-1, e->loc));
        } else {
            fn = BuiltinFn::PathLength;
            ops.push_back(args.empty() ? intLit(-1, e->loc) : args[0]);
        }
        e->operands = std::move(ops);
        e->builtin = static_cast<int>(fn);
        e->type = fn == BuiltinFn::PathAt || fn == BuiltinFn::PathTangent ? Type::vec(Scalar::Float, 2) : Type::floatType();
    }

    // ---- colour (color_math.h, color/color.h) ------------------------------------------------

    static bool isColorFunction(std::string_view n) {
        return n == "color_transform" || n == "color_display" || n == "color_look" || parseColorOp(n).has_value();
    }
    static bool isColorKeyword(std::string_view n) { return n == "forward" || n == "inverse" || parseColorStandard(n).has_value(); }
    // A `param colorspace` (its index in ast_.params, or -1), not hidden by a local.
    int colorspaceParam(std::string_view n) const {
        if (findLocal(n) >= 0) return -1;
        for (std::size_t k = 0; k < ast_.params.size(); ++k)
            if (ast_.params[k].colorspace && !ast_.params[k].display && !ast_.params[k].channel && ast_.params[k].name == n) return static_cast<int>(k);
        return -1;
    }
    // A `param channel` (its index in ast_.params, or -1), not hidden by a local.
    int channelParam(std::string_view n) const {
        if (findLocal(n) >= 0) return -1;
        for (std::size_t k = 0; k < ast_.params.size(); ++k)
            if (ast_.params[k].channel && ast_.params[k].name == n) return static_cast<int>(k);
        return -1;
    }
    int displayParam(std::string_view n) const {
        if (findLocal(n) >= 0) return -1;
        for (std::size_t k = 0; k < ast_.params.size(); ++k)
            if (ast_.params[k].display && ast_.params[k].name == n) return static_cast<int>(k);
        return -1;
    }
    bool isColorspaceParam(std::string_view n) const { return colorspaceParam(n) >= 0; }

    // A suggestion among long names (colorspaces, views): the closest by spelling, else the first
    // that contains the text (case-insensitive: "sRGB Encoded Rec.709" -> "sRGB Encoded Rec.709 (sRGB)").
    std::string suggestName(std::string_view name, const std::vector<std::string>& candidates) const {
        if (std::string s = didYouMean(name, candidates); !s.empty()) return s;
        auto lower = [](std::string_view v) {
            std::string r(v);
            for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return r;
        };
        const std::string n = lower(name);
        if (n.size() >= 3)
            for (const std::string& c : candidates)
                if (lower(c).find(n) != std::string::npos) return "; did you mean " + quoted(c) + "?";
        return {};
    }
    // A colorspace name the config must have (roles count): an error with suggestions if not.
    bool colorspaceName(const Expr* at, const std::string& name, const std::string& what) {
        const auto config = color::Config::current();
        if (config->hasColorSpace(name)) return true;
        d_.error(at->loc, what + ": no colorspace " + quoted(name) + " in the OCIO config (" + config->source() + ")" +
                              suggestName(name, config->colorSpaces()));
        return false;
    }
    // A colorspace argument: a name in quotes, or a colorspace param. Fills text or param.
    bool colorspaceArg(Expr* e, Expr* a, const std::string& what, std::string& text, int& param) {
        if (a->kind == ExprKind::StringLit) {
            text = a->text;
            if (colorspaceName(a, a->text, what)) return true;
            e->type = kError;
            return false;
        }
        if (a->kind == ExprKind::Name && (param = colorspaceParam(a->name)) >= 0) return true;
        if (a->kind != ExprKind::Name) expr(a);
        fail(e, a->loc, what + " is a colorspace: its name in quotes (\"ACEScg\") or a `param colorspace`");
        return false;
    }
    // The colour value: vec3 / vec4 (float or double; a fourth component, alpha, passes through).
    bool colorValue(Expr* e, Expr*& c, const std::string& fn) {
        expr(c);
        if (isError(c->type)) {
            e->type = kError;
            return false;
        }
        finish(c);
        if (!(c->type.isVector() && c->type.isReal() && (c->type.rows == 3 || c->type.rows == 4))) {
            fail(e, c->loc, quoted(fn) + " takes a colour: a vec3 or vec4 (or dvec3, dvec4), found " + withArticle(c->type));
            return false;
        }
        return true;
    }

    // rgb_to_hsv(c), rgb_to_ycbcr(c[, rec601 | rec709 | rec2020]), color_transform(c, from, to),
    // color_display(c, display, view, forward | inverse[, space]) -> c's type: a ColorCall
    // [c, op, arg (site or standard)].
    void colorCall(Expr* e) {
        const std::string fn(e->name);
        auto rewrite = [&](ColorOp op, int arg) {
            Expr* c = e->operands[0];
            e->operands = {c, intLit(static_cast<int>(op), e->loc), intLit(arg, e->loc)};
            e->builtin = static_cast<int>(BuiltinFn::ColorCall);
            e->type = c->type;
        };
        if (const auto op = parseColorOp(fn)) {
            const bool standard = colorOpTakesStandard(*op);
            const std::size_t n = e->operands.size();
            if (n < 1 || n > (standard ? 2u : 1u)) {
                for (Expr* a : e->operands)
                    if (a->kind != ExprKind::Name) expr(a);
                fail(e, e->loc, quoted(fn) + (standard ? " takes a colour and optionally a standard: " + fn + "(c) or " + fn + "(c, rec601)"
                                                       : " takes one colour: " + fn + "(c)"));
                return;
            }
            int s = 1;  // rec709
            if (n == 2) {
                const Expr* k = e->operands[1];
                const auto parsed = k->kind == ExprKind::Name && findLocal(k->name) < 0 ? parseColorStandard(k->name) : std::nullopt;
                if (!parsed) {
                    fail(e, k->loc, "the standard of " + quoted(fn) + " is rec601, rec709 or rec2020");
                    return;
                }
                s = *parsed;
            }
            if (!colorValue(e, e->operands[0], fn)) return;
            if (colorOpUsesXyz(*op)) ast_.usesColorMatrix = true;
            e->operands.resize(1);
            return rewrite(*op, s);
        }
        ColorSite site;
        site.loc = e->loc;
        if (fn == "color_transform") {
            if (e->operands.size() != 3) {
                fail(e, e->loc, "'color_transform' takes a colour and two colorspaces: color_transform(c, \"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\")");
                return;
            }
            if (!colorValue(e, e->operands[0], fn)) return;
            if (!colorspaceArg(e, e->operands[1], "the colorspace to convert from", site.from, site.fromParam)) return;
            if (!colorspaceArg(e, e->operands[2], "the colorspace to convert to", site.to, site.toParam)) return;
        } else if (fn == "color_look") {
            // color_look(c, "Look", forward | inverse[, space])
            const std::size_t n = e->operands.size();
            if (n != 3 && n != 4) {
                fail(e, e->loc, "'color_look' takes a colour, a look, a direction and optionally a colorspace: color_look(c, \"Look\", forward)");
                return;
            }
            if (!colorValue(e, e->operands[0], fn)) return;
            const Expr* l = e->operands[1];
            const auto config = color::Config::current();
            const auto looks = config->looks();
            if (l->kind != ExprKind::StringLit) {
                fail(e, l->loc, "the look of 'color_look' is its name in quotes" + (looks.empty() ? std::string() : ", e.g. \"" + looks.front() + "\""));
                return;
            }
            if (std::find(looks.begin(), looks.end(), l->text) == looks.end()) {
                fail(e, l->loc, "no look " + quoted(l->text) + " in the OCIO config (" + config->source() + ")" +
                                    (looks.empty() ? std::string("; it has none") : suggestName(l->text, looks)));
                return;
            }
            site.look = l->text;
            const Expr* dir = e->operands[2];
            if (dir->kind != ExprKind::Name || (dir->name != "forward" && dir->name != "inverse") || findLocal(dir->name) >= 0) {
                fail(e, dir->loc, "the direction of 'color_look' is forward or inverse");
                return;
            }
            site.inverse = dir->name == "inverse";
            if (n == 4 && !colorspaceArg(e, e->operands[3], "the colorspace the look works in", site.from, site.fromParam)) return;
        } else if (e->operands.size() >= 2 && e->operands[1]->kind == ExprKind::Name && displayParam(e->operands[1]->name) >= 0) {
            // color_display(c, dv, forward | inverse[, space]) with a `param display dv`
            site.display = true;
            site.displayParam = displayParam(e->operands[1]->name);
            const std::size_t n = e->operands.size();
            if (n != 3 && n != 4) {
                fail(e, e->loc, "'color_display' with a display param takes a colour, the param, a direction and optionally a colorspace: "
                                "color_display(c, dv, forward)");
                return;
            }
            if (!colorValue(e, e->operands[0], fn)) return;
            const Expr* dir = e->operands[2];
            if (dir->kind != ExprKind::Name || (dir->name != "forward" && dir->name != "inverse") || findLocal(dir->name) >= 0) {
                fail(e, dir->loc, "the direction of 'color_display' is forward (to the display) or inverse (from it)");
                return;
            }
            site.inverse = dir->name == "inverse";
            if (n == 4 && !colorspaceArg(e, e->operands[3], site.inverse ? "the colorspace to convert to" : "the colorspace to convert from",
                                         site.from, site.fromParam))
                return;
        } else {  // color_display
            site.display = true;
            const std::size_t n = e->operands.size();
            if (n != 4 && n != 5) {
                fail(e, e->loc, "'color_display' takes a colour, a display, a view, a direction and optionally a colorspace: "
                                "color_display(c, \"sRGB - Display\", \"ACES 1.0 - SDR Video\", forward)");
                return;
            }
            if (!colorValue(e, e->operands[0], fn)) return;
            const auto config = color::Config::current();
            const Expr* d = e->operands[1];
            const Expr* v = e->operands[2];
            if (d->kind != ExprKind::StringLit) {
                fail(e, d->loc, "the display of 'color_display' is its name in quotes, e.g. \"" + config->defaultDisplay() + "\"");
                return;
            }
            const auto displays = config->displays();
            if (std::find(displays.begin(), displays.end(), d->text) == displays.end()) {
                fail(e, d->loc, "no display " + quoted(d->text) + " in the OCIO config (" + config->source() + ")" + suggestName(d->text, displays));
                return;
            }
            if (v->kind != ExprKind::StringLit) {
                fail(e, v->loc, "the view of 'color_display' is its name in quotes, e.g. \"" + config->defaultView(d->text) + "\"");
                return;
            }
            const auto views = config->views(d->text);
            if (std::find(views.begin(), views.end(), v->text) == views.end()) {
                fail(e, v->loc, "the display " + quoted(d->text) + " has no view " + quoted(v->text) + suggestName(v->text, views));
                return;
            }
            site.displayName = d->text;
            site.view = v->text;
            const Expr* dir = e->operands[3];
            if (dir->kind != ExprKind::Name || (dir->name != "forward" && dir->name != "inverse") || findLocal(dir->name) >= 0) {
                fail(e, dir->loc, "the direction of 'color_display' is forward (to the display) or inverse (from it)");
                return;
            }
            site.inverse = dir->name == "inverse";
            if (n == 5 && !colorspaceArg(e, e->operands[4], site.inverse ? "the colorspace to convert to" : "the colorspace to convert from",
                                         site.from, site.fromParam))
                return;
        }
        ast_.colorSites.push_back(std::move(site));
        e->operands.resize(1);
        rewrite(ColorOp::Transform, static_cast<int>(ast_.colorSites.size()) - 1);
    }

    // ---- cameras (camera.h) -----------------------------------------------------------------

    // A camera param's name (`param camera cam;`), not hidden by a local.
    bool isCamera(std::string_view n) const {
        if (findLocal(n) >= 0) return false;
        return std::any_of(ast_.params.begin(), ast_.params.end(), [&](const ParamDecl& p) { return p.camera && p.name == n; });
    }
    bool isCameraExpr(const Expr* e) const {
        return (e->kind == ExprKind::Name || e->kind == ExprKind::AtFrame) && isCamera(e->name);
    }
    static std::string cameraUse(std::string_view what) {
        return quoted(what) + " is a camera, not a value: use it in project(cam, P) or unproject(cam, px, py, depth), "
               "or read cam.rotation, cam.position, cam.focal, cam.haperture";
    }

    // The camera's four uniforms (rotation, position, focal, haperture) as typed expressions: plain
    // reads for `cam`, reads of the per-frame tables for `cam@(f)` (the frame is checked and typed
    // once, then shared).
    bool cameraParts(Expr* c, std::array<Expr*, 4>& parts) {
        std::vector<std::string> names;
        for (std::size_t m = 0; m < parts.size(); ++m) names.push_back(cameraMemberName(c->name, m));
        std::vector<Expr*> out(parts.size());
        if (!memberParts(c, names, out)) return false;
        std::copy(out.begin(), out.end(), parts.begin());
        return true;
    }

    // A circle param's name (`param circle c;`), not hidden by a local.
    bool isCircle(std::string_view n) const {
        if (findLocal(n) >= 0) return false;
        return std::any_of(ast_.params.begin(), ast_.params.end(), [&](const ParamDecl& p) { return p.circle && p.name == n; });
    }
    static std::string circleUse(std::string_view what) {
        return quoted(what) + " is a circle, not a value: read its .center, .radius (vec2) or .rotation (turns)";
    }

    // The uniforms of a param with members (a camera, a circle), named `names`, as typed
    // expressions: plain reads for `c`, reads of the per-frame tables for `c@(f)` (the frame is
    // checked and typed once, then shared).
    bool memberParts(Expr* c, const std::vector<std::string>& names, std::vector<Expr*>& parts) {
        if (c->kind == ExprKind::Name) {
            for (std::size_t m = 0; m < parts.size(); ++m) {
                const int u = findUniform(names[m]);
                Expr* n = ast_.newExpr(ExprKind::Name, c->loc);
                n->name = host_.uniforms[static_cast<std::size_t>(u)].name;
                n->ref = NameRef::Uniform;
                n->refIndex = u;
                n->type = host_.uniforms[static_cast<std::size_t>(u)].type;
                parts[m] = n;
            }
            return true;
        }
        Expr* first = ast_.newExpr(ExprKind::AtFrame, c->loc);
        first->name = host_.uniforms[static_cast<std::size_t>(findUniform(names[0]))].name;
        first->operands = {c->operands[0]};
        atFrame(first);
        if (isError(first->type)) return false;
        parts[0] = first;
        Expr* idx = first->operands[1];  // f - @frame0
        for (std::size_t m = 1; m < parts.size(); ++m) {
            const int table = findUniform(names[m] + "@frames");
            const UniformDecl& d = host_.uniforms[static_cast<std::size_t>(table)];
            Expr* base = ast_.newExpr(ExprKind::Name, c->loc);
            base->name = d.name;
            base->ref = NameRef::Uniform;
            base->refIndex = table;
            base->type = d.type;
            Expr* ix = ast_.newExpr(ExprKind::Index, c->loc);
            ix->operands = {base, idx};
            ix->ref = NameRef::Uniform;
            ix->refIndex = table;
            ix->type = d.type;
            parts[m] = ix;
        }
        return true;
    }

    // project(cam, P) -> dvec3(px, py, depth); unproject(cam, px, py, depth) -> world dvec3;
    // rotation(angles[, order]) -> mat3 (dmat3 for dvec3 angles), degrees, default order zxy.
    void cameraCall(Expr* e) {
        const std::string fn(e->name);
        auto typeRest = [&](std::size_t from) {
            bool ok = true;
            for (std::size_t i = from; i < e->operands.size(); ++i) {
                expr(e->operands[i]);
                ok = !isError(e->operands[i]->type) && ok;
            }
            return ok;
        };
        if (fn == "rotation") {
            e->builtin = static_cast<int>(BuiltinFn::Rotation);
            e->refIndex = static_cast<int>(kDefaultRotOrder);
            if (e->operands.size() == 2 && e->operands[1]->kind == ExprKind::Name && findLocal(e->operands[1]->name) < 0) {
                if (auto o = parseRotOrder(e->operands[1]->name)) {
                    e->refIndex = static_cast<int>(*o);
                    e->operands.pop_back();
                } else {
                    std::vector<std::string> names(std::begin(kRotOrderNames), std::end(kRotOrderNames));
                    fail(e, e->operands[1]->loc, "unknown rotation order " + quoted(e->operands[1]->name) + didYouMean(e->operands[1]->name, names) +
                                                     " (xyz, xzy, yxz, yzx, zxy or zyx)");
                    return;
                }
            }
            if (e->operands.size() != 1) {
                typeRest(0);
                fail(e, e->loc, "'rotation' takes angles in degrees and optionally an order: rotation(vec3(rx, ry, rz)) or rotation(r, xzy)");
                return;
            }
            if (!typeRest(0)) {
                e->type = kError;
                return;
            }
            Expr*& a = e->operands[0];
            finish(a);
            if (!(a->type.isVector() && a->type.rows == 3 && a->type.isReal())) {
                fail(e, a->loc, "'rotation' needs a vec3 or dvec3 of angles in degrees, found " + withArticle(a->type));
                return;
            }
            e->type = Type::mat3(a->type.scalar);
            return;
        }
        const bool project = fn == "project";
        const std::size_t want = project ? 2 : 4;
        const char* usage = project ? "project(cam, P) or project(cam@(f), P), with P a world position (dvec3)"
                                    : "unproject(cam, px, py, depth), with a pixel position and the depth along the view axis";
        if (e->operands.empty() || !isCameraExpr(e->operands[0])) {
            typeRest(e->operands.empty() || e->operands[0]->kind == ExprKind::Name ? 1 : 0);
            fail(e, e->operands.empty() ? e->loc : e->operands[0]->loc,
                 quoted(fn) + " needs a camera param first (declare `param camera cam;`): " + usage);
            return;
        }
        if (e->operands.size() != want) {
            typeRest(1);
            fail(e, e->loc, quoted(fn) + " takes " + std::to_string(want) + " arguments: " + usage);
            return;
        }
        std::array<Expr*, 4> parts{};
        const bool camOk = cameraParts(e->operands[0], parts);
        if (!typeRest(1) || !camOk) {
            e->type = kError;
            return;
        }
        std::vector<Expr*> ops(parts.begin(), parts.end());
        bool ok = true;
        if (project) {
            ok = assignable(e->operands[1], Type::vec(Scalar::Double, 3), e->operands[1]->loc, "the point of 'project'");
            ops.push_back(e->operands[1]);
        } else {
            const char* what[] = {"px of 'unproject'", "py of 'unproject'", "the depth of 'unproject'"};
            for (std::size_t i = 1; i < 4; ++i) {
                ok = assignable(e->operands[i], Type::doubleType(), e->operands[i]->loc, what[i - 1]) && ok;
                ops.push_back(e->operands[i]);
            }
        }
        if (!ok) {
            e->type = kError;
            return;
        }
        e->operands = std::move(ops);
        e->builtin = static_cast<int>(project ? BuiltinFn::Project : BuiltinFn::Unproject);
        e->type = Type::vec(Scalar::Double, 3);
    }

    // The index of the current function's input parameter named n (-1 if none).
    int inputParamIndex(std::string_view n) const {
        if (!func_) return -1;
        for (std::size_t k = 0; k < func_->params.size(); ++k)
            if (func_->params[k].input && func_->params[k].name == n) return static_cast<int>(k);
        return -1;
    }

    // Ast::connectedUniform, from the uniforms compile() declared for every input when a
    // connected() names something other than a script input (an input parameter).
    void connectedTable() {
        if (!ast_.connectedUniform.empty()) return;
        ast_.connectedUniform.assign(static_cast<std::size_t>(host_.numInputs()), {-1, -1});
        for (int i = 0; i < host_.numInputs(); ++i)
            ast_.connectedUniform[static_cast<std::size_t>(i)] = {findUniform(host_.inputs[static_cast<std::size_t>(i)] + "@connected"), -1};
        for (const ArrayInput& a : arrays_)
            for (int j = 0; j < a.length; ++j) ast_.connectedUniform[static_cast<std::size_t>(a.first + j)] = {findUniform(a.name + "@connected"), j + 1};
    }

    // An argument for an input parameter: a script input (or `in`), an input array's element (any
    // index), or the current function's input parameter (an element of an array one); for an
    // input array parameter, a whole input array or the current function's array one. Marked as
    // NameRef::Input (refIndex the slot, or the array's first with arrayLength) or InputParam.
    void inputArgument(Expr* a, bool array) {
        const bool idx = a->kind == ExprKind::Index && a->operands[0]->kind == ExprKind::Name;
        const std::string_view n = idx ? a->operands[0]->name : a->kind == ExprKind::Name ? a->name : std::string_view();
        auto bad = [&] {
            if (a->kind != ExprKind::Name) expr(a);
            if (a->kind == ExprKind::Name || !isError(a->type))  // names aren't typed here: always report
                fail(a, a->loc, array ? std::string("an input array parameter takes an input array: pass one like `plates` (declared `input plates[];`)")
                                      : std::string("an input parameter takes an input: pass one like `plate`, `in` or `plates[i]`"));
            a->type = kError;
        };
        if (n.empty() || findLocal(n) >= 0) return bad();
        const int k = inputParamIndex(n);
        const bool paramArray = k >= 0 && func_->params[static_cast<std::size_t>(k)].inputArray;
        if (array) {
            if (idx) return bad();
            if (k >= 0 && paramArray) {
                a->ref = NameRef::InputParam;
                a->refIndex = k;
            } else if (const ArrayInput* arr = k < 0 ? findArray(n) : nullptr) {
                a->ref = NameRef::Input;
                a->refIndex = arr->first;
                a->arrayLength = arr->length;
            } else {
                return bad();
            }
            a->type = kInputArg;
            return;
        }
        if (idx) {
            const ArrayInput* arr = k < 0 ? findArray(n) : nullptr;
            if (!(k >= 0 && paramArray) && !arr) return bad();
            Expr*& ix = a->operands[1];
            expr(ix);
            if (isError(ix->type)) {
                a->type = kError;
                return;
            }
            if (ix->type != Type::intType()) {
                finish(ix);
                fail(a, ix->loc, "an input array's index must be an int, found " + typeName(ix->type));
                return;
            }
            if (k >= 0) {
                a->ref = NameRef::InputParam;
                a->refIndex = k;
            } else {
                a->ref = NameRef::Input;
                a->refIndex = arr->first;
                a->arrayLength = arr->length;
            }
            a->type = kInputArg;
            return;
        }
        if (k >= 0 && !paramArray) {
            a->ref = NameRef::InputParam;
            a->refIndex = k;
        } else if (const int in = k < 0 ? findInput(n) : -1; in >= 0) {
            if (!feedbackUse(a, in)) return;
            a->ref = NameRef::Input;
            a->refIndex = in;
            a->arrayLength = 0;
        } else {
            return bad();
        }
        a->type = kInputArg;
    }
    // The type an input argument is given: anything but void (which marks errors); no value.
    static constexpr Type kInputArg = Type::intType();

    // The index of the current function's array parameter named n (-1 if none).
    int arrayParamIndex(std::string_view n) const {
        if (!func_) return -1;
        for (std::size_t k = 0; k < func_->params.size(); ++k)
            if (func_->params[k].arrayLength > 0 && func_->params[k].name == n) return static_cast<int>(k);
        return -1;
    }

    // An argument for an array parameter: a uniform array (a param or a host uniform) or the
    // current function's array parameter. Typed as its element; arrayLength is its length.
    void arrayArgument(Expr* a, const std::string& what = "an array parameter takes an array:") {
        if (a->kind == ExprKind::Member) {  // a struct's array field: s.pts
            arrayOk_ = true;
            expr(a);
            arrayOk_ = false;
            if (isError(a->type) || fieldArray(a)) return;
            fail(a, a->loc, what + " a local array, an array field (s.pts), a param or uniform array (e.g. `gains`), or an array parameter");
            return;
        }
        if (a->kind == ExprKind::Name) {
            if (const auto [id, length] = localArray(a->name); length > 0) {  // a local array (read through its variables)
                a->ref = NameRef::Local;
                a->refIndex = id;
                a->type = varType(id);
                a->arrayLength = length;
                return;
            }
        }
        if (a->kind == ExprKind::Name && findLocal(a->name) < 0) {
            if (const int k = arrayParamIndex(a->name); k >= 0) {
                const FuncDecl::Param& p = func_->params[static_cast<std::size_t>(k)];
                a->ref = NameRef::ArrayParam;
                a->refIndex = k;
                a->type = p.type;
                a->arrayLength = p.arrayLength;
                return;
            }
            if (const int u = findUniform(a->name); u >= 0 && host_.uniforms[static_cast<std::size_t>(u)].arrayLength > 0) {
                const UniformDecl& d = host_.uniforms[static_cast<std::size_t>(u)];
                a->ref = NameRef::Uniform;
                a->refIndex = u;
                a->type = d.type;
                a->arrayLength = d.arrayLength;
                return;
            }
        }
        expr(a);
        if (!isError(a->type)) {
            fail(a, a->loc, what + " a local array, an array field (s.pts), a param or uniform array (e.g. `gains`), or an array parameter");
            return;
        }
    }

    // What a user function's or parameter's name would clash with ("" if free).
    std::string clashOf(std::string_view n) const {
        if (builtinVar(n) || n == "in" || n == "out") return "a built-in value";
        if (findInput(n) >= 0 || isInputArray(n)) return "an input";
        if (outputParam(n) >= 0 && findInput(n) < 0) return "an output";
        if (const int u = findUniform(n); u >= 0) return host_.uniforms[static_cast<std::size_t>(u)].param ? "a param" : "a uniform";
        if (isCamera(n)) return "a param";
        if (isColorspaceParam(n) || pathParam(n) >= 0) return "a param";
        if (parseTypeName(n) || structNamed(n) || n == "void" || n == "camera" || n == "circle" || n == "colorspace" || n == "path" || n == "choice") return "a type";
        if (parseRotOrder(n)) return "a rotation order";
        if (isColorKeyword(n)) return "a colour keyword";
        if (builtinFn(n) || n == "write" || isColorFunction(n)) return "a built-in function";
        if (parseFilter(n)) return "a filter";
        return {};
    }

    void defineFunction(Stmt* s) {
        FuncDecl& f = ast_.functions[static_cast<std::size_t>(s->func)];
        const int errorsBefore = d_.errorCount();
        if (const std::string c = clashOf(f.name); !c.empty()) {
            d_.error(f.nameLoc, quoted(f.name) + " is " + c + "; pick another name");
        } else if (auto it = functions_.find(f.name); it != functions_.end()) {
            d_.error(f.nameLoc, quoted(f.name) + " is already a function (line " +
                                    std::to_string(ast_.functions[static_cast<std::size_t>(it->second)].nameLoc.line) + ")");
        }
        // The body sees its parameters, not the script's variables.
        auto savedScopes = std::move(scopes_);
        const int savedLoops = loops_;
        scopes_.clear();
        scopes_.emplace_back();
        loops_ = 0;
        func_ = &f;
        for (FuncDecl::Param& p : f.params) {
            if (const std::string c = clashOf(p.name); !c.empty() || functions_.count(p.name)) {
                d_.error(p.loc, quoted(p.name) + " is " + (c.empty() ? std::string("a function") : c) + "; pick another name");
            } else if (scopes_.back().count(p.name)) {
                d_.error(p.loc, quoted(p.name) + " is already a parameter");
            }
            if (&p != &f.params.front() && !p.name.empty()) {  // array parameters aren't in scopes_
                for (const FuncDecl::Param* q = f.params.data(); q != &p; ++q)
                    if ((q->arrayLength > 0 || q->input) && q->name == p.name) d_.error(p.loc, quoted(p.name) + " is already a parameter");
            }
            if (p.arrayLength > 0 || p.input) {  // read through the arguments (v[i], src(x, y)), no variable
                continue;
            }
            p.varId = newVar(p.type);
            scopes_.back()[p.name] = p.varId;
        }
        if (!f.returnType.isVoid()) {
            f.returnVar = newVar(f.returnType);
        }
        block(f.body, false);
        if (!f.returnType.isVoid() && !terminates(f.body))
            d_.error(f.nameLoc, quoted(f.name) + " must return " + withArticle(f.returnType) + " on every path");
        func_ = nullptr;
        loops_ = savedLoops;
        scopes_ = std::move(savedScopes);
        f.ok = d_.errorCount() == errorsBefore;
        functions_.try_emplace(f.name, s->func);  // callable from here on (even with errors: no cascade)
    }

    void userCall(Expr* e, int index) {
        const FuncDecl& f = ast_.functions[static_cast<std::size_t>(index)];
        e->ref = NameRef::Function;
        e->refIndex = index;
        const FuncUse& called = funcUse_[static_cast<std::size_t>(index)];
        if (inMeasure_) {
            const std::string by = ", and " + quoted(f.name) + " does";
            if (called.writes) return void(fail(e, e->loc, "measure can't write pixels" + by));
            if (!called.readsOutput.empty()) return void(fail(e, e->loc, "measure can't read " + quoted(called.readsOutput) + by));
            if (!called.readsFeedback.empty()) return void(fail(e, e->loc, "measure can't read " + quoted(called.readsFeedback) + " (this node's own output)" + by));
        } else if (FuncUse* use = currentUse()) {
            use->writes = use->writes || called.writes;
            if (use->readsOutput.empty()) use->readsOutput = called.readsOutput;
            if (use->readsFeedback.empty()) use->readsFeedback = called.readsFeedback;
        }
        if (e->operands.size() != f.params.size()) {
            fail(e, e->loc, quoted(f.name) + " takes " + std::to_string(f.params.size()) + " argument" + (f.params.size() == 1 ? "" : "s") +
                                ", got " + std::to_string(e->operands.size()));
            return;
        }
        bool ok = true;
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            const std::string what = "argument " + std::to_string(i + 1) + " of " + quoted(f.name) + " (" + std::string(f.params[i].name) + ")";
            if (f.params[i].input) continue;  // inputArgument checked it
            if (f.params[i].arrayLength > 0) {
                const Expr* a = e->operands[i];
                if (a->arrayLength != f.params[i].arrayLength || a->type != f.params[i].type) {
                    const std::string want = typeName(f.params[i].type) + "[" + std::to_string(f.params[i].arrayLength) + "]";
                    d_.error(a->loc, what + " is an array parameter of " + want + "; pass an array of that type and length");
                    ok = false;
                }
                continue;
            }
            if (f.params[i].mode == FuncDecl::Mode::In) {
                ok = assignable(e->operands[i], f.params[i].type, e->operands[i]->loc, what) && ok;
                continue;
            }
            // out / inout: something the call can write back to, of exactly the parameter's type.
            const Expr* a = e->operands[i];
            const char* mode = f.params[i].mode == FuncDecl::Mode::Out ? "an out" : "an inout";
            auto element = [](const Expr* x) { return localPlace(x, true); };  // hs[i].p, s.pts[j], s.n
            const bool component = a->kind == ExprKind::Member && a->ref != NameRef::StructField && a->components.size() == 1 &&
                                   ((a->operands[0]->kind == ExprKind::Name && a->operands[0]->ref == NameRef::Local) || element(a->operands[0]));
            const bool local = (a->kind == ExprKind::Name && a->ref == NameRef::Local) || element(a);
            bool output = a->kind == ExprKind::Output && !func_;
            if (output)
                for (std::size_t x = 0; x < a->components.size(); ++x)
                    for (std::size_t y = 0; y < x; ++y) output = output && a->components[x] != a->components[y];
            if (!local && !component && !output) {
                d_.error(a->loc, what + " is " + mode + " parameter: pass a variable (or one component of one, or out channels)");
                ok = false;
            } else if (a->type != f.params[i].type) {
                d_.error(a->loc, what + " is " + mode + " parameter of type " + typeName(f.params[i].type) + ", found " + withArticle(a->type) +
                                     "; out and inout arguments need exactly the parameter's type");
                ok = false;
            }
        }
        if (!ok || !f.ok) {
            e->type = kError;
            return;
        }
        if (f.returnType.isVoid() && !voidCallOk_) {
            fail(e, e->loc, quoted(f.name) + " is void: it returns no value, so it can only be called on its own line");
            return;
        }
        e->type = f.returnType;
    }

    void construct(Expr* e, Type t) {
        for (Expr*& a : e->operands) expr(a);
        for (Expr* a : e->operands)
            if (isError(a->type)) {
                e->type = kError;
                return;
            }
        for (Expr* a : e->operands)
            if (a->type.isStruct()) {
                fail(e, a->loc, typeName(t) + "(...) can't take " + withArticle(a->type) + "; pick one of its fields");
                return;
            }
        const std::string tn = typeName(t);
        auto& args = e->operands;
        // One argument of the same shape (or a scalar to splat): an explicit conversion.
        if (args.size() == 1 && (args[0]->type.isScalar() || (args[0]->type.rows == t.rows && args[0]->type.cols == t.cols))) {
            const Type at = args[0]->type;
            if (t.isMatrix() && at.isScalar()) {
                fail(e, e->loc, tn + " needs " + std::to_string(t.rows * t.rows) + " numbers or " + std::to_string(t.rows) + " rows (vec" +
                                    std::to_string(t.rows) + ")");
                return;
            }
            if (at.isBool() != t.isBool()) {
                fail(e, e->loc, "can't convert " + typeName(at) + " to " + tn);
                return;
            }
            Expr* arg = args[0];
            e->kind = ExprKind::Convert;
            e->type = t;
            e->operands = {arg};
            if (arg->type.scalar == Scalar::UntypedReal) settle(arg, t.isReal() ? t.scalar : Scalar::Float);
            if (arg->type.isScalar() && !t.isScalar()) {  // splat: convert the component kind first
                coerce(e->operands[0], arg->type.withScalar(t.scalar));
            }
            return;  // a same-type Convert (vec3(v)) is a no-op
        }
        if (t.isScalar()) {
            fail(e, e->loc, tn + "(...) takes one value, got " + std::to_string(args.size()));
            return;
        }
        // Components from scalars and vectors, in order. Matrices: 9 scalars or 3 vec3 rows.
        int count = 0;
        for (Expr*& a : args) {
            if (!a->type.isNumeric() || a->type.isMatrix()) {
                finish(a);
                fail(e, a->loc, "can't build a " + tn + " from a " + typeName(a->type));
                return;
            }
            count += a->type.components();
            coerce(a, a->type.withScalar(t.scalar == Scalar::Bool ? Scalar::Float : t.scalar));
        }
        const std::size_t n = t.rows;
        const bool matrixRows = t.isMatrix() && args.size() == n &&
                                std::all_of(args.begin(), args.end(), [&](const Expr* a) { return a->type.rows == n && a->type.isVector(); });
        const bool matrixScalars = t.isMatrix() && args.size() == n * n &&
                                   std::all_of(args.begin(), args.end(), [](const Expr* a) { return a->type.isScalar(); });
        if (t.isMatrix() ? !(matrixRows || matrixScalars) : count != t.rows) {
            fail(e, e->loc, t.isMatrix() ? tn + " needs " + std::to_string(n * n) + " numbers or " + std::to_string(n) + " rows (vec" + std::to_string(n) + ")"
                                         : tn + " needs " + std::to_string(t.rows) + " components, got " + std::to_string(count));
            return;
        }
        e->kind = ExprKind::Construct;
        e->type = t;
    }

    // Unify all arguments to one kind and shape (scalars splat). requireReal: ints become float.
    std::optional<Type> unifyArgs(Expr* e, bool requireReal) {
        auto& args = e->operands;
        for (const Expr* a : args)
            if (!a->type.isNumeric() || a->type.isMatrix()) {
                fail(e, a->loc, quoted(e->name) + " needs numbers, found " + typeName(a->type));
                return std::nullopt;
            }
        Type shape = args[0]->type;
        Scalar kind = shape.scalar;
        for (const Expr* a : args) {
            kind = *commonKind(Type{kind, 1, 1}, a->type);  // both numeric: always has a value
            if (shape.isScalar()) shape = a->type;
            else if (!a->type.isScalar() && a->type.rows != shape.rows) {
                fail(e, a->loc, quoted(e->name) + " got vectors of different sizes");
                return std::nullopt;
            }
        }
        if (kind == Scalar::UntypedReal) kind = Scalar::Float;
        if (requireReal && kind == Scalar::Int) kind = Scalar::Float;
        const Type t = shape.withScalar(kind);
        for (Expr*& a : args) coerce(a, t);
        return t;
    }

    void builtin(Expr* e, BuiltinFn fn) {
        e->builtin = static_cast<int>(fn);
        const std::size_t n = e->operands.size();
        auto arity = [&](std::size_t want) {
            if (n == want) return true;
            fail(e, e->loc, quoted(e->name) + " takes " + std::to_string(want) + " argument" + (want == 1 ? "" : "s") +
                                ", got " + std::to_string(n));
            return false;
        };
        auto vectorArg = [&](Expr*& a) -> bool {
            if (a->type.isVector() && a->type.isNumeric()) {
                if (a->type.scalar == Scalar::Int) coerce(a, a->type.withScalar(Scalar::Float));
                return true;
            }
            finish(a);
            fail(e, a->loc, quoted(e->name) + " needs a vector, found " + typeName(a->type));
            return false;
        };
        switch (fn) {
        case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: case BuiltinFn::Sqrt:
        case BuiltinFn::Exp: case BuiltinFn::Log: case BuiltinFn::Floor: case BuiltinFn::Ceil:
            if (!arity(1)) return;
            if (auto t = unifyArgs(e, true)) e->type = *t;
            return;
        case BuiltinFn::Fract:
            if (!arity(1)) return;
            if (auto t = unifyArgs(e, true)) e->type = *t;
            return;
        case BuiltinFn::Abs: case BuiltinFn::Sign:
            if (!arity(1)) return;
            if (auto t = unifyArgs(e, false)) e->type = *t;
            return;
        case BuiltinFn::Atan2: case BuiltinFn::Pow: case BuiltinFn::Step:
            if (!arity(2)) return;
            if (auto t = unifyArgs(e, true)) e->type = *t;
            return;
        case BuiltinFn::Min: case BuiltinFn::Max: case BuiltinFn::Mod:
            if (!arity(2)) return;
            if (auto t = unifyArgs(e, false)) e->type = *t;
            return;
        case BuiltinFn::Clamp:
            if (!arity(3)) return;
            if (auto t = unifyArgs(e, false)) e->type = *t;
            return;
        case BuiltinFn::Lerp:
            if (n == 5) {  // lerp(a, b, c, d, t): the line through (a, b) and (c, d) at t (Nuke's)
                e->builtin = static_cast<int>(BuiltinFn::Lerp5);
                if (auto t = unifyArgs(e, true)) e->type = *t;
                return;
            }
            if (n != 3) {
                fail(e, e->loc, "'lerp' takes 3 arguments (a, b, t) or 5 (a, b, c, d, t), got " + std::to_string(n));
                return;
            }
            if (auto t = unifyArgs(e, true)) e->type = *t;
            return;
        case BuiltinFn::Mix: case BuiltinFn::Smoothstep:
            if (!arity(3)) return;
            if (auto t = unifyArgs(e, true)) e->type = *t;
            return;
        case BuiltinFn::Fit:
            if (!arity(5)) return;
            if (auto t = unifyArgs(e, true)) e->type = *t;
            return;
        case BuiltinFn::Lerp5: return;  // never looked up by name (builtinFn finds Lerp)
        case BuiltinFn::Project: case BuiltinFn::Unproject: case BuiltinFn::Rotation: return;  // cameraCall
        case BuiltinFn::Connected: return;                                                    // connectedCall
        case BuiltinFn::ColorCall: return;                                                    // colorCall
        case BuiltinFn::PathDraw: case BuiltinFn::PathFill: case BuiltinFn::PathDistance:
        case BuiltinFn::PathAt: case BuiltinFn::PathTangent: case BuiltinFn::PathLength:
        case BuiltinFn::PathShapes: return;  // pathCall, member
        case BuiltinFn::Cdl: {
            // color_cdl(c, slope, offset, power, saturation): c a vec3/vec4 (float or double), the
            // next three vec3 or one number each, saturation one number; all in c's precision.
            if (!arity(5)) return;
            Expr*& c = e->operands[0];
            finish(c);
            if (!(c->type.isVector() && c->type.isReal() && (c->type.rows == 3 || c->type.rows == 4))) {
                fail(e, c->loc, "'color_cdl' takes a colour: a vec3 or vec4 (or dvec3, dvec4), found " + withArticle(c->type));
                return;
            }
            const Scalar k = c->type.scalar;
            static const char* const names[] = {"", "slope", "offset", "power", "saturation"};
            for (std::size_t i = 1; i < 5; ++i) {
                Expr*& a = e->operands[i];
                const bool scalarOk = a->type.isScalar() && a->type.isNumeric();
                const bool vecOk = i < 4 && a->type.isVector() && a->type.rows == 3 && a->type.isNumeric();
                if (!scalarOk && !vecOk) {
                    fail(e, a->loc, std::string("the ") + names[i] + " of 'color_cdl' is " + (i < 4 ? "a vec3 or a number" : "a number") +
                                        ", found " + withArticle(a->type));
                    return;
                }
                if (!assignable(a, a->type.withScalar(k), a->loc, std::string("the ") + names[i] + " of 'color_cdl'")) {
                    e->type = kError;
                    return;
                }
            }
            e->type = c->type;
            return;
        }
        case BuiltinFn::Random: {
            if (n < 1 || n > 4) {
                fail(e, e->loc, "'random' takes 1 to 4 numbers to hash, e.g. random(x, y) or random(x, y, frame, seed), got " +
                                    std::to_string(n));
                return;
            }
            for (Expr*& a : e->operands) {
                finish(a);
                if (!a->type.isScalar() || !a->type.isNumeric()) {
                    fail(e, a->loc, "'random' hashes numbers (int, float or double), found " + withArticle(a->type));
                    return;
                }
            }
            e->type = Type::floatType();
            return;
        }
        case BuiltinFn::Noise: case BuiltinFn::Fbm: {
            const bool fbm = fn == BuiltinFn::Fbm;
            const std::size_t lo = fbm ? 2 : 1;
            if (n < lo || n > lo + 1) {
                fail(e, e->loc, fbm ? "'fbm' takes a position, the octaves and optionally a seed: fbm(p, 4) or fbm(p, 4, seed)"
                                    : "'noise' takes a position and optionally a seed: noise(p) or noise(p, seed)");
                return;
            }
            Expr*& p = e->operands[0];
            finish(p);
            if (p->type == Type::intType()) coerce(p, Type::floatType());
            if (!p->type.isReal() || p->type.isMatrix() || p->type.components() > 3) {
                fail(e, p->loc, quoted(e->name) + " needs a position: a float, vec2 or vec3 (or double, dvec2, dvec3), found " +
                                    withArticle(p->type));
                return;
            }
            for (std::size_t i = 1; i < n; ++i)
                if (e->operands[i]->type != Type::intType()) {
                    finish(e->operands[i]);
                    fail(e, e->operands[i]->loc, std::string(fbm && i == 1 ? "the octaves" : "the seed") + " of " + quoted(e->name) +
                                                     " must be an int, found " + withArticle(e->operands[i]->type));
                    return;
                }
            e->type = p->type.element();
            // Lowering's operands: p, then (fbm) octaves, then the seed (0 when left out).
            if (n == lo) {
                Expr* zero = ast_.newExpr(ExprKind::IntLit, e->loc);
                zero->type = Type::intType();
                e->operands.push_back(zero);  // (invalidates p)
            }
            return;
        }
        case BuiltinFn::Simplex: case BuiltinFn::SimplexFbm: {
            // simplex(p[, seed]) / simplex_fbm(p, octaves[, seed]): p a vec2, vec3 or vec4 (or
            // the double kinds); ints for octaves and the seed (0 when left out). Lowering expands both.
            const bool fbm = fn == BuiltinFn::SimplexFbm;
            const std::size_t lo = fbm ? 2 : 1;
            if (n < lo || n > lo + 1) {
                fail(e, e->loc, fbm ? "'simplex_fbm' takes a position, the octaves and optionally a seed: simplex_fbm(p, 4) or simplex_fbm(p, 4, seed)"
                                    : "'simplex' takes a position and optionally a seed: simplex(p) or simplex(p, seed)");
                return;
            }
            Expr*& p = e->operands[0];
            finish(p);
            if (!(p->type.isVector() && p->type.isReal() && p->type.rows >= 2 && p->type.rows <= 4)) {
                fail(e, p->loc, quoted(e->name) + " needs a 2D, 3D or 4D position: a vec2, vec3 or vec4 (or dvec2, dvec3, dvec4), found " +
                                    withArticle(p->type));
                return;
            }
            for (std::size_t i = 1; i < n; ++i) {
                finish(e->operands[i]);
                if (e->operands[i]->type != Type::intType()) {
                    fail(e, e->operands[i]->loc, std::string(fbm && i == 1 ? "the octaves" : "the seed") + " of " + quoted(e->name) +
                                                     " must be an int, found " + withArticle(e->operands[i]->type));
                    return;
                }
            }
            e->type = p->type.element();
            if (n == lo) {
                Expr* zero = ast_.newExpr(ExprKind::IntLit, e->loc);
                zero->type = Type::intType();
                e->operands.push_back(zero);  // (invalidates p)
            }
            return;
        }
        case BuiltinFn::Worley: case BuiltinFn::Curl: {
            // worley(p[, seed]) and curl(p[, seed]): p a vec2, dvec2, vec3 or dvec3; the seed an
            // int (0 when left out, as noise's). Lowering expands both.
            const bool curl = fn == BuiltinFn::Curl;
            if (n < 1 || n > 2) {
                fail(e, e->loc, quoted(e->name) + " takes a position and optionally a seed: " + std::string(e->name) + "(p) or " + std::string(e->name) + "(p, seed)");
                return;
            }
            Expr*& p = e->operands[0];
            finish(p);
            if (!(p->type.isVector() && p->type.isReal() && (p->type.rows == 2 || p->type.rows == 3))) {
                fail(e, p->loc, quoted(e->name) + " needs a 2D or 3D position: a vec2, dvec2, vec3 or dvec3, found " + withArticle(p->type));
                return;
            }
            if (n == 2) {
                finish(e->operands[1]);
                if (e->operands[1]->type != Type::intType()) {
                    fail(e, e->operands[1]->loc, "the seed of " + quoted(e->name) + " must be an int, found " + withArticle(e->operands[1]->type));
                    return;
                }
            } else {
                Expr* zero = ast_.newExpr(ExprKind::IntLit, e->loc);
                zero->type = Type::intType();
                e->operands.push_back(zero);  // (invalidates p)
            }
            e->type = curl ? e->operands[0]->type : e->operands[0]->type.element();
            return;
        }
        case BuiltinFn::Length: case BuiltinFn::Normalize:
            if (!arity(1) || !vectorArg(e->operands[0])) return;
            if (e->name == "hypot" && e->operands[0]->type.rows > 3) {
                fail(e, e->operands[0]->loc, "'hypot' needs a vec2 or a vec3, found " + typeName(e->operands[0]->type));
                return;
            }
            e->type = fn == BuiltinFn::Length ? e->operands[0]->type.element() : e->operands[0]->type;
            return;
        case BuiltinFn::Dot: case BuiltinFn::Cross: {
            if (!arity(2) || !vectorArg(e->operands[0]) || !vectorArg(e->operands[1])) return;
            if (e->operands[0]->type.rows != e->operands[1]->type.rows ||
                (fn == BuiltinFn::Cross && e->operands[0]->type.rows != 3)) {
                fail(e, e->loc, fn == BuiltinFn::Cross ? "'cross' needs two vec3" : "'dot' needs two vectors of the same size");
                return;
            }
            const auto t = unifyArgs(e, true);
            if (t) e->type = fn == BuiltinFn::Dot ? t->element() : *t;
            return;
        }
        case BuiltinFn::Transpose:
        case BuiltinFn::Inverse:
            if (!arity(1)) return;
            if (!e->operands[0]->type.isMatrix()) {
                finish(e->operands[0]);
                fail(e, e->operands[0]->loc, quoted(e->name) + " needs a matrix (mat3, mat4, dmat3, dmat4), found " + typeName(e->operands[0]->type));
                return;
            }
            e->type = e->operands[0]->type;
            return;
        }
    }

    Ast& ast_;
    const HostInterface& host_;
    Diagnostics& d_;
    std::vector<std::unordered_map<std::string_view, int>> scopes_;
    std::unordered_map<int, int> localArrays_;  // first variable id -> length
    std::unordered_map<int, Type> structVars_;  // first variable id -> struct type
    bool arrayOk_ = false;                      // the next member() may be an array field (index(), arrayArgument, .length)
    int loops_ = 0;
    // User functions defined so far (callable), the one being checked, and whether the call being
    // typed may be void (a call on its own line).
    std::unordered_map<std::string_view, int> functions_;
    FuncDecl* func_ = nullptr;
    bool voidCallOk_ = false;
    std::vector<FuncUse> funcUse_;  // per Ast::functions
    bool inMeasure_ = false;        // checking the measure block
    std::vector<ArrayInput> arrays_;  // the script's input arrays, in declaration order
};

}  // namespace

void check(Ast& ast, const HostInterface& host, Diagnostics& diags) { Sema(ast, host, diags).run(); }

}  // namespace tc::expr
