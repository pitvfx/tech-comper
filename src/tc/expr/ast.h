#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "tc/core/measure_slot.h"
#include "tc/expr/diagnostic.h"
#include "tc/expr/output_frames.h"
#include "tc/expr/types.h"

namespace tc::expr {

// AtFrame (`gain@(f)`, from the parser): param `name` at frame operands[0]; sema rewrites it into
// an Index of the param's hidden per-frame table (see compile.cpp).
// Output (created by sema from `out`, `out.rgb`, `out.depth.Z`): the output channels whose
// variables are listed in `components` (Ast::outputs var ids), float or vecN.
// The three before it are created by sema too: Convert (implicit or explicit conversion, including
// scalar -> vector splats), Construct (vecN/matN from components) and Sample (an input read with
// its channels resolved, replacing the A(...).channel member chain).
enum class ExprKind { IntLit, RealLit, BoolLit, StringLit, Name, Unary, Binary, Ternary, Call, Member, Index,
                      Convert, Construct, Sample, Output, AtFrame };

// What a Name refers to, resolved by sema.
// Function: a Call of a user function (refIndex = its index in Ast::functions).
// InputParam: a user function's input parameter (refIndex = the parameter's index): a Sample read
// through it, or (Name) its `.length` (builtin 0) or `connected(p)` (builtin 1); lowering resolves
// it to the input its call passed. As an argument for an input parameter, Input (refIndex = the
// slot; arrayLength > 0: an input array's elements from refIndex) or InputParam (the caller's).
// StructField: a Member reading field refIndex of a struct value that isn't a variable (a call's
// result, a constructor, ?:); a variable's field is rewritten into a Name (its own variable).
enum class NameRef : std::uint8_t { None, Local, Builtin, Uniform, Input, Function, ArrayParam, InputParam, StructField };

// How sema typed a '*': componentwise (both operands the same type) or a matrix product.
enum class MulKind : std::uint8_t { Componentwise, MatVec, VecMat, MatMat };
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
    char realSuffix = 0;  // RealLit: 'f' (float), 'd' (double) or 0 (untyped until it meets a type)
    bool boolValue = false;
    // StringLit: the text, unescaped (only names colorspaces, displays and views).
    std::string text;

    // Name: identifier. Call: callee name. Member: member name ("rgb", "x", "depth").
    std::string_view name;

    UnaryOp unaryOp = UnaryOp::Neg;
    BinaryOp binaryOp = BinaryOp::Add;

    // Unary: [operand]. Binary: [lhs, rhs]. Ternary: [cond, then, else]. Call: arguments.
    // Member: [object]. Index: [base, index]. Convert: [value]. Construct: components in order.
    // Sample: [x, y] or [x, y, frame].
    std::vector<Expr*> operands;

    // ---- filled in by sema ----
    Type type;  // Scalar::Void after an error, so follow-up errors are suppressed
    // Name: what it is, and its local variable id / BuiltinVar / uniform index / input index.
    // Index: the uniform. Sample: the input.
    NameRef ref = NameRef::None;
    int refIndex = -1;
    MulKind mulKind = MulKind::Componentwise;  // Binary '*'
    std::vector<int> components;               // Member: swizzle component indices
    int builtin = -1;                          // Call: BuiltinFn
    std::vector<std::string> channels;         // Sample: channel names, e.g. {"rgba.red", ...}

    // Call of an input array element, `plates[i](x, y)` (parser): the index. Sample of one with a
    // computed index (sema): the index, the array's length (elements are inputs refIndex ..
    // refIndex + arrayLength - 1) and a variable (an id into Ast::varTypes) that lowering
    // merges the element reads into.
    Expr* arrayIndex = nullptr;
    int arrayLength = 0;
    int arrayVar = -1;
};

// Splat is created by sema from an ExprStmt `splat(...)`: value = the call, with operands
// [px, py, value (dvec4), weight (double)] and builtin = the Filter.
// FuncDef: a user function's definition, at its place in the top-level code (func = its index in
// Ast::functions); code after it may call it.
enum class StmtKind { Block, VarDecl, Assign, IncDec, ExprStmt, If, For, While, Break, Continue, Return, Splat, FuncDef,
                      Reduce };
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
    // VarDecl of a local array (2026-12-07): `float v[9];` (zeros) or `float v[3] = {a, b, c};`
    // (`float v[] = {...}` takes the list's length; the parser leaves -1 for sema). varId names
    // the array (its type: the element's); lowering gives it per pixel storage (Op::Load / Store).
    int arrayLength = 0;
    std::vector<Expr*> inits;

    // If: thenStmt / elseStmt (null if none). For: initStmt, stepStmt (nullable), loopBody.
    // While: loopBody.
    Stmt* thenStmt = nullptr;
    Stmt* elseStmt = nullptr;
    Stmt* initStmt = nullptr;
    Stmt* stepStmt = nullptr;
    Stmt* loopBody = nullptr;

    // Reduce (made by sema inside `measure`): target is an output (or one component of one), value
    // what this pixel contributes to it, of the target's type.
    core::Reduction reduction = core::Reduction::Sum;

    // Filled in by sema: VarDecl -> unique variable id.
    int varId = -1;
    // FuncDef: index into Ast::functions.
    int func = -1;
};

// `float luma(vec3 c) { ... }` (or `void name(...)`) at the top level of a script. Calls are
// inlined; a function sees its parameters and its own locals, the built-ins, params, uniforms and
// inputs, not the script's variables or `out`. No recursion: a function can only call functions
// defined before it.
struct FuncDecl {
    std::string_view name;
    SourceLoc loc, nameLoc;
    Type returnType;  // Scalar::Void for void
    // in (default): a copy of the argument; out: starts at 0 and is copied to the argument when
    // the call returns; inout: both. out / inout arguments are variables (or one component of a
    // local vector, or output channels) of exactly the parameter's type.
    enum class Mode : std::uint8_t { In, Out, InOut };
    struct Param {
        Type type;
        std::string_view name;
        SourceLoc loc;
        Mode mode = Mode::In;
        // `float v[4]`: an array parameter (0 = a value). It names a uniform array (a param, or a
        // host uniform) that the call passes: read-only, in only, exact length and element type.
        // No variable: v[i] reads the argument's uniform (lowering's alias frames).
        int arrayLength = 0;
        // `input src` / `input src[]`: an input parameter. The argument is an input, an element of
        // an input array (any index), or the caller's input parameter; `input p[]` takes a whole
        // input array (or the caller's array parameter). No variable: reads go to the argument's
        // input (lowering's alias frames).
        bool input = false;
        bool inputArray = false;
        int varId = -1;  // sema
    };
    std::vector<Param> params;
    Stmt* body = nullptr;  // a Block
    int returnVar = -1;    // sema: the variable a non-void call's result goes through
    bool ok = false;       // sema: the definition checked without errors
};

// `struct Hit { vec3 p; float d; };` at the top level, before its uses: a value of several named
// fields (a field may be an earlier struct, and a fixed array: `vec2 pts[8];`). Hit(p, d)
// constructs one (every field, in order; an array field takes an array of its type and length).
struct StructDecl {
    std::string_view name;
    SourceLoc loc, nameLoc;
    struct Field {
        Type type;
        std::string_view name;
        SourceLoc loc;
        int arrayLength = 0;  // > 0: an array field of that many elements
    };
    std::vector<Field> fields;
};

// `param <type> name[N] = <default>;` at the top of a script: a knob the node creates. `init` is
// null when there is no default (0), and is only folded by compile (params.h), never lowered.
// A read of a `param channel` names this, then the param's name, as its channel; the host
// replaces it with the picked channel per call (ExecContext::channelParams).
inline constexpr std::string_view kChannelParamPrefix = "@ch:";

struct ParamDecl {
    SourceLoc loc;      // the 'param' keyword
    Type type;
    SourceLoc typeLoc;
    std::string_view name;
    SourceLoc nameLoc;
    int arrayLength = 0;  // 0 = not an array
    Expr* init = nullptr;
    // UI hints: `[lo, hi]` (a slider's range) and `"Label"`, both optional, after the default.
    bool hasRange = false;
    double rangeLo = 0.0, rangeHi = 0.0;
    SourceLoc rangeLoc;
    std::string label;
    // More hints (2026-11-30), keywords after the default, range and label in any order:
    // `color` (vec3 / vec4: a colour swatch and picker), `hidden` (no row in the knobs panel),
    // `tooltip "text"`.
    bool color = false, hidden = false;
    std::string tooltip;
    // `param choice fit {"Min", "Max", "Average"} = 2;` (2026-12-11): an int param (`type` int)
    // whose value is an option's index, clamped to [0, options - 1]; the panel shows a menu.
    // The default is an index or an option's text (`= "Average"`, kept in choiceDefault).
    bool choice = false;
    std::vector<std::string> choices;
    std::string choiceDefault;
    SourceLoc choiceDefaultLoc;
    // `param camera cam;`: a camera knob (camera.h), not a value; `type` is unused.
    bool camera = false;
    // `param circle c [= circle(center, radius[, rotation])];`: a circle knob (circle.h), read as
    // c.center, c.radius, c.rotation; `type` is unused, `init` the circle(...) call (or null).
    bool circle = false;
    // `param colorspace src = "ACEScg";`: a text knob naming a colorspace, not a value (used in
    // color_transform / color_display); `type` is unused, the default is a StringLit (or none:
    // the working space).
    bool colorspace = false;
    // `param display dv;`: a text knob holding a display and a view ("display\nview"; empty: the
    // config's defaults), used as color_display(c, dv, forward). Also `colorspace` (a text knob).
    bool display = false;
    // `param channel ch = "rgba.alpha" from matte;` (2026-12-14): a text knob naming a channel (also
    // `colorspace`: a text knob), read as matte(x, y).ch; `from` names the input whose channels the
    // panel lists (empty: the first input).
    bool channel = false;
    std::string_view channelFrom;
    SourceLoc channelFromLoc;
    // `param path p;` (path.h): a Bezier path knob, not a value; used in draw(p, w), fill(p),
    // path_distance(p), path_at(p, t), path_tangent(p, t), path_length(p). `type` is unused.
    bool path = false;
};

// `output float level frames 2 "Level" tooltip "..." hidden;` at the top of a script: a value the
// script's `measure { ... }` block computes from every pixel. Outside the block it is a uniform.
struct OutputDecl {
    SourceLoc loc, nameLoc;
    Type type;  // int, float, double or a vector of them
    std::string_view name;
    std::string label, tooltip;
    bool hidden = false;
    Expr* frames = nullptr;  // `frames N` (an IntLit) or `frames r` (a Name: an int param)
    // Sema: how the block combines it.
    core::Reduction reduction = core::Reduction::Sum;
    SourceLoc measuredAt;  // the first write (line 0: never)
};

// `input plate;` at the top of a script: an image input the node gets a slot for, read as
// plate(x, y), plate(px, py, frame, cubic).rgb, ...
struct InputDecl {
    std::string_view name;
    SourceLoc loc;
    // `optional input matte;`: may stay unconnected (reads 0). Required inputs left unconnected
    // stop the node rendering.
    bool optional = false;
    // `input plates[];`: an input array, grown by the node as inputs are connected (its length
    // is HostInterface::inputArrayLengths[name]); any number, anywhere among the inputs.
    bool array = false;
    // `input plate max 20;` / `input plate max r;` (an int param): reads of this input reach at
    // most that many pixels from the pixel on each axis (filtered reads: from its centre); farther
    // positions are clamped to it (lowering inserts the clamp, so the range analysis proves the
    // bound: an exact ROI and a window whatever the script computes).
    bool hasRadius = false;
    std::int64_t radius = 0;          // the constant, when radiusName is empty
    std::string_view radiusName;      // an int param
    SourceLoc radiusLoc;
    // `input plate frames 2;` / `frames r` (2026-11-29): frames read are clamped to
    // [frame - r, frame + r], and the node loads those (computed frames need no frame window).
    bool hasFrames = false;
    std::int64_t frames = 0;
    std::string_view framesName;
    SourceLoc framesLoc;
    // UI hints (2026-12-08), as a param's: `input plate "Plate" tooltip "The background";`.
    std::string label, tooltip;
    // `feedback prev start 1001;` (2026-12-10): the node's own output, read at earlier frames
    // only (prev(x, y, frame - 1)); frames before the start read 0. Always the last input slot.
    bool feedback = false;
    bool hasStart = false;
    std::int64_t start = 0;       // the constant, when startName is empty
    std::string_view startName;   // an int param
    SourceLoc startLoc;
};

// The parsed program: its inputs and params, then a Block of top-level statements (the body).
// A color_transform / color_display call. The colorspaces are text, or a `param colorspace`
// (its index in the params; -1: the text).
struct ColorSite {
    bool display = false;      // color_display, else color_transform
    std::string from, to;      // transform: from -> to; display: from = the scene-side space ("" = the working space)
    int fromParam = -1, toParam = -1;
    std::string displayName, view;
    int displayParam = -1;     // display: a `param display` (its knob holds display and view) instead of the names
    std::string look;          // color_look: the look (display is false)
    bool inverse = false;      // display: display -> from
    SourceLoc loc;
};

struct Ast {
    std::vector<InputDecl> inputs;
    // Filled in by sema: per input slot (HostInterface::inputs), the read radius as an int
    // expression (an IntLit or a param's Name), or null.
    std::vector<const Expr*> inputRadius;
    std::vector<const Expr*> inputFrameRadius;  // the same for `frames r`
    // Per input slot, for connected(p) of an input parameter (sema, when a script asks): the hidden
    // uniform and, for an input array's element, its index in it (element + 1; -1: a plain input).
    std::vector<std::pair<int, int>> connectedUniform;
    // Path sites (sema): per site, the index of its `param path` in `params` (one per path param used).
    std::vector<int> pathSites;
    std::vector<ParamDecl> params;
    std::vector<OutputDecl> outputParams;  // (`outputs` below are the pixel's channels)
    Stmt* measure = nullptr;               // the `measure` block, not part of root; null without one
    std::vector<FuncDecl> functions;
    std::vector<StructDecl> structs;  // Type::structType(i) is structs[i]
    std::vector<std::string> structNames() const {
        std::vector<std::string> n;
        for (const StructDecl& d : structs) n.emplace_back(d.name);
        return n;
    }
    // A struct value is its leaves, the non-struct values of its fields, depth first (a struct
    // field's own leaves in place; an array field's elements one after another). A struct variable
    // is a variable per leaf, consecutive (lowering keeps array fields in arrays, see Layout).
    void structLeaves(Type t, std::vector<Type>& out) const {
        if (!t.isStruct()) {
            out.push_back(t);
            return;
        }
        for (const StructDecl::Field& f : structs[static_cast<std::size_t>(t.structIndex())].fields)
            for (int j = 0; j < std::max(f.arrayLength, 1); ++j) structLeaves(f.type, out);
    }
    int leafCount(Type t) const {
        if (!t.isStruct()) return 1;
        int n = 0;
        for (const StructDecl::Field& f : structs[static_cast<std::size_t>(t.structIndex())].fields) n += fieldLeaves(f);
        return n;
    }
    int fieldLeaves(const StructDecl::Field& f) const { return leafCount(f.type) * std::max(f.arrayLength, 1); }
    // The first leaf of field k of struct t, counted from the struct's first.
    int fieldOffset(Type t, int k) const {
        int n = 0;
        const auto& fields = structs[static_cast<std::size_t>(t.structIndex())].fields;
        for (int i = 0; i < k; ++i) n += fieldLeaves(fields[static_cast<std::size_t>(i)]);
        return n;
    }
    const StructDecl::Field& field(Type t, int k) const {
        return structs[static_cast<std::size_t>(t.structIndex())].fields[static_cast<std::size_t>(k)];
    }
    // Whether a value of type t holds an array field (at any depth).
    bool hasArrays(Type t) const {
        if (!t.isStruct()) return false;
        for (const StructDecl::Field& f : structs[static_cast<std::size_t>(t.structIndex())].fields)
            if (f.arrayLength > 0 || hasArrays(f.type)) return true;
        return false;
    }
    // Storage of a struct type for lowering: its slots are its leaves with the array dimensions
    // folded, one per path of fields to a value (s.pts[j].x is slot "pts" at element j), each
    // `count` elements (the product of the arrays on its path, 1 without); `leaves` gives, per
    // leaf (structLeaves order), its slot and element. A slot with an array on its path (`arrayed`)
    // is an IR array; the others are variables. A value type has one slot and one leaf.
    struct Layout {
        struct Slot {
            Type type;
            int count = 1;
            bool arrayed = false;
        };
        std::vector<Slot> slots;
        std::vector<std::pair<int, int>> leaves;  // slot, element
    };
    Layout layout(Type t) const {
        Layout l;
        if (!t.isStruct()) {
            l.slots.push_back({t, 1, false});
            l.leaves.push_back({0, 0});
            return l;
        }
        for (const StructDecl::Field& f : structs[static_cast<std::size_t>(t.structIndex())].fields) {
            const Layout sub = layout(f.type);
            const int base = static_cast<int>(l.slots.size()), m = std::max(f.arrayLength, 1);
            for (const Layout::Slot& s : sub.slots) l.slots.push_back({s.type, s.count * m, s.arrayed || f.arrayLength > 0});
            for (int j = 0; j < m; ++j)
                for (const auto& [slot, element] : sub.leaves)
                    l.leaves.push_back({base + slot, j * sub.slots[static_cast<std::size_t>(slot)].count + element});
        }
        return l;
    }
    int slotCount(Type t) const {
        if (!t.isStruct()) return 1;
        int n = 0;
        for (const StructDecl::Field& f : structs[static_cast<std::size_t>(t.structIndex())].fields) n += slotCount(f.type);
        return n;
    }
    // The first slot of field k of struct t.
    int slotOffset(Type t, int k) const {
        int n = 0;
        const auto& fields = structs[static_cast<std::size_t>(t.structIndex())].fields;
        for (int i = 0; i < k; ++i) n += slotCount(fields[static_cast<std::size_t>(i)].type);
        return n;
    }
    std::deque<Expr> exprs;  // deque: stable addresses
    std::deque<Stmt> stmts;
    Stmt* root = nullptr;

    // Filled in by sema: type of each local variable, by id.
    std::vector<Type> varTypes;
    // Gather kernels: the output channels the code writes (or returns), in order of first use,
    // each held in a float variable (an id into varTypes) that starts at input A's value.
    struct OutputChannel {
        std::string name;  // "rgba.red", "depth.Z"
        int var = -1;
    };
    std::vector<OutputChannel> outputs;
    // Scatter kernels: the script uses `out` (sets or reads it, or writes it with write(px, py)):
    // its writes move the whole pixel, every channel of the source. Otherwise every write has a
    // vec4 value and adds rgba only.
    bool splatUsesOut = false;
    // Filled in by compile(): the other frames outputs are read at, one entry per hidden uniform.
    std::vector<OutputRead> outputReads;
    // Filled in by sema: the frames `param@(f)` reads use, relative to `frame`. Exact offsets
    // (`@(frame)`, `@(frame - 2)`) widen [minOffset, maxOffset]; anything else is `computed`.
    struct ParamFrames {
        bool used = false, computed = false, exact = false;  // exact: some read at frame + c
        int minOffset = 0, maxOffset = 0;
        SourceLoc computedAt;
    } paramFrames;
    // Filled in by sema: the color_transform / color_display calls, in order (their site index).
    std::vector<ColorSite> colorSites;
    bool usesColorMatrix = false;  // a CIE shorthand (rgb_to_lab, ...) reads the working space's XYZ matrix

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

// S-expression dump for tests and debugging: "(+ a (* b c))". With types (after sema), every
// node gets its type: "(+:double a:double 0.5:double)".
std::string dump(const Expr& e, bool types = false);
std::string dump(const Stmt& s, bool types = false);

}  // namespace tc::expr
