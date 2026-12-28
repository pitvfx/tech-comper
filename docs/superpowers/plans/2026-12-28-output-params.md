# Output Params Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A Script node measures values over its whole image (`output` + `measure { ... }`), reads them in its own pixel code, and other nodes' knobs read them through expressions, at any frame.

**Architecture:** The `measure` block compiles to a second kernel (a nested `Program`) whose only effect is a new IR op, `Reduce`, into accumulator slots. `Evaluator::measure` runs it over fixed 16-row pieces and caches the result by a *measure key*; cache keys hash that key, never the value. Knob evaluation gets the `RenderContext`, which carries a `MeasureSource` able to give keys (always) and values (when rendering).

**Tech Stack:** C++20 (GCC 11), the project's DSL and LLVM ORC JIT, oneTBB, Qt 6, nanobind, Catch2 v3.

**Spec:** `docs/superpowers/specs/2026-12-28-output-params-design.md`

## Global Constraints

- GCC 11 must keep working: no `std::format`, `std::expected` or other C++23 library features. No `M_PI`, no GCC builtins outside `#if`.
- `graph`, `render` and `expr` never include Qt headers. LLVM stays private to `jit.cpp`, TBB to `parallel.cpp`.
- Interpreter and JIT give the same bits; no reassociation, no fast-math. Every interpreter test of the block also runs the JIT.
- Values are identical for any thread count, zoom step and region.
- No heap allocation and no virtual calls inside per-pixel loops.
- Computing a cache key never renders and never measures.
- `output` and `measure` are contextual, not reserved words.
- Value rules, verbatim from the spec: "Sums of floats are kept in double and rounded once at the end. Int sums are kept in 64 bits and limited to the int range at the end." "Minimum and maximum skip NaN. A NaN added to a sum gives NaN." "If no pixel contributes, the value is 0."
- `frames N`: a constant 0-256 or an int param.
- Benchmarks only in `release-native`, at steps 1, 2 and 4 for knob edits; before and after from the same preset.
- Read and write only inside the project folder and `/tmp/claude*`.
- Commit after each task; don't push.

## Review Focus

- **A measured knob inside a chain that would normally be fused** (grade → grade with an expression on a middle one): same pixels as node by node. Test in Task 7.
- **A node with a measured knob that is itself the source of another measurement** (A measures, B's knob reads A, B measures, C reads B): resolves in order, no deadlock on 1 or 12 threads. Test in Task 7.
- **Cancelling mid-measurement**, then asking again: the first throws `RenderCancelled`, nothing partial is stored, the second gives the right value. Test in Task 3.
- **Undo, or editing a script so an output disappears while others read it**: readers use their own value, and get the measurement back on undo. Test in Task 7.
- **Copy/paste and scene load where the reader comes before the source in the file**: the expression resolves once both exist, without a warning. Test in Task 7.

## File map

| File | Responsibility |
|---|---|
| `src/tc/core/measure_slot.h` (new) | `MeasureSlot`, `Reduction`: accumulate, merge, finish rules. Used by both backends and the evaluator |
| `src/tc/expr/ast.h`, `parser.cpp`, `sema.cpp`, `lower.cpp`, `ir.*`, `analysis.cpp` | The syntax, its checks, `Op::Reduce` |
| `src/tc/expr/output_frames.{h,cpp}` (new) | `FrameFormula`: frames of `level@(f)` worked out from the AST |
| `src/tc/expr/compile.{h,cpp}`, `kernel_args.*`, `interpreter.cpp`, `jit.cpp` | `Program::measure`, `executeMeasure`, both backends |
| `src/tc/graph/measure.h` (new) | `NodeOutput`, `Measurable`, `MeasureSource`: what nodes, knobs and the evaluator share |
| `src/tc/graph/dependencies.{h,cpp}` (new) | Following inputs *and* measured references; loop checks |
| `src/tc/graph/knob_expr.*`, `knob.*` | `@(f)` in expressions; evaluating and hashing knobs with a context |
| `src/tc/render/measure_table.{h,cpp}` (new) | Values by measure key, and measurements in progress |
| `src/tc/render/evaluator_measure.cpp` (new) | `Evaluator::measure`, `measureKey`, the two `MeasureSource`s (evaluator.cpp is already 1098 lines) |
| `src/tc/nodes/script_measure.cpp` (new) | Script's `Measurable` side (script.cpp is already 1755 lines) |
| `src/tc/app/measure_runner.{h,cpp}` (new) | Measuring open panels' nodes in the background |
| `tests/test_measure.cpp`, `test_measure_refs.cpp`, `test_measure_frames.cpp`, `bench_measure.cpp`, `tests/app/test_measure.cpp` (new) | Tests by phase |

Add new sources to their module's `CMakeLists.txt`. Tests carry the tag `[measure]`.

**Commands used throughout** (dev = Debug with sanitizers):

```bash
cmake --preset dev && cmake --build --preset dev -j
./build/dev/tests/tc_tests "[measure]~[!benchmark]"
ctest --preset dev
```

---

### Task 1: Syntax and checks

**Files:**
- Modify: `src/tc/expr/ast.h`, `src/tc/expr/ast.cpp` (dump), `src/tc/expr/parser.cpp:25-55`, `src/tc/expr/sema.cpp`, `src/tc/expr/compile.{h,cpp}`
- Test: `tests/test_measure.cpp`

**Interfaces:**
- Produces, in `ast.h`:
  - `struct OutputDecl { SourceLoc loc, nameLoc; Type type; std::string_view name; std::string label, tooltip; bool hidden = false; Expr* frames = nullptr; };` (`frames`: an IntLit or a Name)
  - `Ast::outputParams` (`std::vector<OutputDecl>`; `Ast::outputs` is taken by channels), `Ast::measure` (`Stmt*`, null without a block; not part of `root`)
  - `StmtKind::Reduce`: `target` = the output (or one component), `value` = the contribution, `reduction` = `core::Reduction`
- Produces, in `core/measure_slot.h`: `enum class Reduction : std::uint8_t { Sum, Min, Max };`
- Produces, in `compile.h`: `struct OutputInfo { std::string name; Type type; core::Reduction reduction; int uniform; int firstSlot; std::string label, tooltip; bool hidden; int framesConstant = -1; std::string framesParam; SourceLoc loc; };` and `Program::outputParams` (`std::vector<OutputInfo>`). Each output is one `UniformDecl` (`param = false`) after the script's params; `firstSlot` counts components over the outputs in order.

- [ ] **Step 1: Write the failing tests.** Helper `errorsOf(source)` = the error messages of `expr::compile(source, {}, {.jit = false})`, joined by newlines.

```cpp
TEST_CASE("Measure: outputs are declared and typed", "[measure][expr]") {
    const auto r = compile("input plate;\noutput int whites \"White pixels\" tooltip \"How many\";\noutput dvec3 total hidden;\n"
                           "measure { if (in.r >= 1.0) whites += 1; total += dvec3(in.rgb); }\nout = in / float(max(whites, 1));");
    REQUIRE(r.ok());
    REQUIRE(r.program->outputParams.size() == 2);
    CHECK(r.program->outputParams[0].label == "White pixels");
    CHECK(r.program->outputParams[1].hidden);
    CHECK(r.program->outputParams[1].firstSlot == 1);
}
TEST_CASE("Measure: output and measure stay usable as names", "[measure][expr]") {
    CHECK(compile("param int output = 1;\nfloat measure = 2.0;\nout = vec4(measure * float(output));").ok());
    // every examples/scripts/*.tcx and macros/*.tcx compiles (found through TC_TEST_DATA_DIR, as test_diamond_keyer.cpp:29)
}
```

  A table-driven third case, "Measure: refused scripts say why", checks each message contains the text on the right:

| Script (after `input plate; output float v;`) | Message contains |
|---|---|
| no block | `output 'v' is never measured: add measure { v += ...; }` |
| `measure { }` | `output 'v' is never measured` |
| `measure { v = in.r; }`, `measure { v -= in.r; }`, `measure { v += v; }`, `measure { v = max(in.r, v); }`, `measure { float a = v; v += a; }` | `v += x;`, `v = min(v, x);` and `v = max(v, x);` |
| `measure { v += in.r; v = max(v, in.r); }` | `'v' is already a sum` |
| `measure { v += in.r; out.r = 1.0; }` | `measure can't write out` |
| `measure { v += in.r; write(x, y); }`, also through a function that writes | `measure can't write` |
| a feedback input read in the block | `measure can't read 'prev'` |
| `measure { v += in.r; } v = 1.0;` | `'v' is an output: only measure writes it` |
| two blocks | `only one measure block` |
| `output float v = 1.0;`, `output float v[3];` | `an output has no default` / `can't be an array` |
| `output bool b;`, `output mat3 m;` | `int, float, double or their vectors` |
| `output float gain;` with a param `gain` | `already` |
| `measure` in a function or an `if` | `goes at the top level` |
| a function reading `v` called from the block | `measure can't read 'v'` |
| `frames 300` / `frames g` with a float param `g` | `0 to 256` / `an int param` |

- [ ] **Step 2: Build and run.** `./build/dev/tests/tc_tests "[measure]"`. Expected: FAIL (syntax errors from the parser).
- [ ] **Step 3: Parse.** In the top-level loop: `output` starts a declaration when followed by a type word and an identifier; `measure` a block when followed by `{`. Hints (`frames`, label, `tooltip`, `hidden`) in any order after the name, as inputs' hints. Outputs obey the "at the top of the script, before the code" rule; the block may stand anywhere at the top level and doesn't count as code for that rule.
- [ ] **Step 4: Check.** Sema checks the block after `root` in its own scope (functions visible, the script's locals not) and turns `n += v`, `n++`, `lo = min(lo, v)`, `hi = max(hi, v)` into `StmtKind::Reduce`; the output must be the *first* argument of min/max. Contributions convert as assignments do (widening only). Record per function whether it writes, reads an output or reads a feedback input, for calls from the block. `callsWrite` must not look inside the block. Outside the block an output is a uniform.
- [ ] **Step 5: Run the tests and `"[expr]"`.** Expected: PASS.
- [ ] **Step 6: Commit** `Output params: syntax and checks (output, measure)`.

### Task 2: The measure kernel on the interpreter

**Files:**
- Modify: `src/tc/core/measure_slot.h`, `src/tc/expr/{ir.h,ir.cpp,lower.h,lower.cpp,analysis.cpp,compile.h,compile.cpp,host.h,kernel_args.h,kernel_args.cpp,interpreter.cpp}`
- Test: `tests/test_measure.cpp`

**Interfaces:**
- Consumes: Task 1's `Ast::measure`, `OutputInfo`.
- Produces:

```cpp
// core/measure_slot.h: one component of one output, accumulated over some pixels.
struct MeasureSlot { double real = 0.0; std::int64_t integer = 0; std::int64_t count = 0; };  // 24 bytes
inline void addReal(MeasureSlot&, Reduction, double v);      // min/max skip NaN and leave count alone then
inline void addInt(MeasureSlot&, Reduction, std::int32_t v); // sums and min/max in `integer`; wraps
inline void merge(MeasureSlot& into, const MeasureSlot& next, Reduction, bool isInt);
inline double finish(const MeasureSlot&, bool isInt, bool isFloat);  // count 0: 0; int clamped; float rounded once

// expr: KernelKind::Measure; Op::Reduce [value (scalar)], imm = slot << 2 | reduction
ir::Function lowerMeasure(const Ast&, const HostInterface&);
std::shared_ptr<const Program> Program::measure;             // same host and params; null without outputs
int Program::measureSlots() const;
void executeMeasure(const Program& measure, const ExecContext&, const core::Box2i& box,
                    std::span<core::MeasureSlot> slots, Backend = Backend::Auto);  // adds to slots
```

  `KernelArgs` gains `core::MeasureSlot* measure` at offset 344 (sizeof 352; update the `static_assert`s).

- [ ] **Step 1: Failing tests.** Helper `measureBox(source, image, box, backend)` runs `executeMeasure` on a one-input image and returns the finished components. Cases, each against a plain C++ loop in the test:
  - count of pixels ≥ 1 in a 300x200 image at origin (-37, 11): exactly equal;
  - float sum equals `float` of a double sum in row-major order, bit for bit;
  - min and max of a vec3, and `lo.x = min(lo.x, v)` on one component;
  - NaN pixels: min/max ignore them, the sum is NaN;
  - no pixel contributes: 0 for int, float, min and max; a max whose only contribution is `-inf` gives `-inf`;
  - `n += 2000000000` over 4 pixels gives 2147483647; negated, -2147483648;
  - `return;` skips the rest of the pixel; `+=` inside a loop adds once per iteration.
- [ ] **Step 2: Run.** Expected: compile error (`executeMeasure` missing).
- [ ] **Step 3: Implement.** `Op::Reduce` is a side effect wherever `Op::Splat` is listed: `ir.cpp:41,95,126,151`, `analysis.cpp:125,840,904`, `lower.cpp:1530` (a DCE root). A vector target lowers to one op per component. The nested program goes through the same steps as the main one (uniformity, ranges, access, frame radius, interpreter). `KernelCall` for a measure call has no outputs and `allowSplit_ = false`: a split call would change the order of float sums. The interpreter calls `addReal` / `addInt`.
- [ ] **Step 4: Run** `"[measure],[expr]~[!benchmark]"`. Expected: PASS.
- [ ] **Step 5: Commit** `Output params: the measure kernel on the interpreter`.

### Task 3: Measuring and caching in the evaluator

**Files:**
- Create: `src/tc/graph/measure.h`, `src/tc/render/measure_table.{h,cpp}`, `src/tc/render/evaluator_measure.cpp`, `src/tc/nodes/script_measure.cpp`
- Modify: `src/tc/graph/node.h`, `src/tc/graph/hash_memo.h`, `src/tc/render/evaluator.{h,cpp}`, `src/tc/nodes/script.h`
- Test: `tests/test_measure.cpp`

**Interfaces:**
- Consumes: `executeMeasure`, `Program::measure`.
- Produces, in `graph/measure.h`:

```cpp
struct NodeOutput { std::string name, label, tooltip, typeName; int components = 1; bool integer = false, hidden = false; int first = 0; };
using MeasureValues = std::vector<double>;  // every component of every output, NodeOutput::first indexes it

class Measurable {  // what the evaluator needs to measure a node
public:
    virtual const std::vector<NodeOutput>& outputs() const = 0;
    virtual bool measures(const RenderContext&) const = 0;  // false (disabled, a missing input): all 0
    virtual void hashMeasure(core::Hasher&, const RenderContext&) const = 0;
    virtual FramesNeeded measureFrames(const RenderContext&) const = 0;  // per input
    virtual std::vector<core::Box2i> measureRegions(const RenderContext&, const core::Box2i& box) const = 0;
    virtual std::vector<image::ChannelSet> measureChannels(const RenderContext&) const = 0;
    virtual void measurePiece(const RenderContext&, std::span<const image::TileView>, const core::Box2i& piece,
                              std::span<core::MeasureSlot>) const = 0;
    virtual MeasureValues finishMeasure(std::span<const std::vector<core::MeasureSlot>> pieces) const = 0;  // merged in order
};
class MeasureSource {  // carried by RenderContext::measures
public:
    virtual core::Hash key(const Node&, const RenderContext&) const = 0;  // never renders
    // Rendering: measures if needed, throws if that fails. Known-only: nullptr if not in the table.
    virtual std::shared_ptr<const MeasureValues> values(const Node&, const RenderContext&) const = 0;
};
```

  - `Node`: `virtual const Measurable* measurable() const { return nullptr; }`
  - `RenderContext`: `const MeasureSource* measures = nullptr;` (not hashed). `WithMemo` sets the rendering source when the caller passed none.
  - `Evaluator`: `std::shared_ptr<const graph::MeasureValues> measure(const graph::Node&, const graph::RenderContext&);`, `core::Hash measureKey(const graph::Node&, const graph::RenderContext&) const;`, `const graph::MeasureSource& knownMeasures() const;`, `std::size_t measuresRun() const;` (a counter, for tests)
  - `HashMemo::findMeasure / insertMeasure`, like `find / insert`.

- [ ] **Step 1: Failing tests**, using `measuresRun()`:
  - a 600x500 off-origin noise script measured by a second node: identical bits with 1 and 12 threads;
  - a second `measure` call at the same key doesn't run; a new `Evaluator` does;
  - changing a knob used only by `out` keeps the key; one used by the block changes it; an upstream knob changes it; a rewritten EXR behind a Read (after `reload()`) changes it;
  - the block reading `plate(x, y, frame - 1)` changes key when the previous frame's upstream changes;
  - disabled, required input missing, empty RoD: all 0, `measuresRun()` unchanged;
  - an 8-thread `std::thread` race on one key runs it once;
  - a cancel flag set by an upstream test node on its fifth tile: throws `RenderCancelled`; the next call gives the right value;
  - a missing file fails with the message the render gives;
  - `measureKey` over 1000 frames leaves `measuresRun()` at 0.
- [ ] **Step 2: Run.** Expected: compile error.
- [ ] **Step 3: Implement `evaluator_measure.cpp`.** Pieces = for each tile of `tilesOf(RoD)` in order, its strips of `kStripRows` rows; tiles run in `detail::parallelFor`, each fetching its inputs as `inputViews` does (released when the tile ends), then its strips in a nested `parallelFor`. `throwIfCancelled()` before each tile and piece. Joining works as `InFlight` does for tiles (`detail::OnceFlag`, the table checked again under the map's lock, the value stored before leaving the map). The table is an LRU of 65536 entries.
- [ ] **Step 4: Implement the Script side.** `hashMeasure`: the source, host uniforms, the format, connected flags, the OCIO config id when the block uses colour, and the values at the frame of the params the block uses: `Op::Uniform` indices of the measure function plus uniforms named by its `frameRefs` and `frameRadius`. If the block has path, colour or channel-param reads, every text and path knob is hashed (simple and safe). `measureKey` adds the type name, the frame, the first input's node hash at the frame (it sets the bounds) and each read input's hash at each of `measureFrames`. Share `framesFor` / `getRegionsOfInterest` logic with the pixel kernel by giving those helpers the `Program` to use.
- [ ] **Step 5: Run** `"[measure]"`, `"[threads]"`, `"[cancel]"`. Expected: PASS.
- [ ] **Step 6: Commit** `Output params: Evaluator::measure, measure keys and the value table`.

### Task 4: A script reads its own outputs

**Files:**
- Modify: `src/tc/nodes/script.{h,cpp}` (`uniformsAt`, `callUniforms`, `hashParams`, `fusable`, `prepareFused`)
- Test: `tests/test_measure.cpp`

**Interfaces:**
- Consumes: `RenderContext::measures`.
- Produces: `bool Script::readsOwnOutputs() const` (the pixel kernel has an `Op::Uniform` of an output).

- [ ] **Step 1: Failing tests.**
  - Normalise (`out.rgb = in.rgb / max(peak, 0.001);`) on a 600x500 ramp: the maximum of the result is 1.0, on both backends;
  - steps 1, 2 and 4 and a 40x40 region equal the full render's pixels, bit for bit;
  - an upstream edit changes the pixels; the `out`-only knob edit re-renders without measuring;
  - a script that declares outputs but doesn't read them in `out` renders without measuring;
  - a scatter script (`write`) can read an output;
  - a chain grade → normalise → grade with `EvaluatorOptions::interleave` on and off: the same pixels.
- [ ] **Step 2: Run.** Expected: FAIL (the output reads 0).
- [ ] **Step 3: Implement.** `uniformsAt` fills output uniforms from `ctx.measures->values(*this, ctx)`; `hashParams` adds `ctx.measures->key(*this, ctx)` when `readsOwnOutputs()`. Such a node returns false from `fusable` and null from `prepareFused`.
- [ ] **Step 4: Run** `"[measure],[sampled],[interleave],[fusion]~[!benchmark]"`. Expected: PASS.
- [ ] **Step 5: Commit** `Output params: pixel code reads the node's own outputs`.

### Task 5: The JIT and benchmarks

**Files:**
- Modify: `src/tc/expr/jit.cpp` (the `Op::Splat` sites at 630, 719, 1322, 1441, 3991), `src/tc/expr/compile.cpp`
- Create: `tests/bench_measure.cpp`
- Modify: `bench/README.md`

**Interfaces:**
- Consumes: `Op::Reduce`, `KernelArgs::measure`.
- Produces: `Program::measure->jit`; its cache key is the script's key plus `"|measure"`.

- [ ] **Step 1: Failing test.** Run every Task 2 case on `Backend::Jit` too and compare the finished values bit for bit; `REQUIRE(program->measure->jit)` when `TC_HAS_JIT`.
- [ ] **Step 2: Run.** Expected: FAIL (no machine code).
- [ ] **Step 3: Implement.** Emit `addReal` / `addInt` inline: loads and stores on `KernelArgs::measure[slot]`, `fcmp uno` to skip NaN, `count + 1`. Never eligible for the 8-wide body or the windows-only version.
- [ ] **Step 4: Run** `"[measure],[expr]~[!benchmark]"` in `dev`. Expected: PASS.
- [ ] **Step 5: Benchmarks** (`[!benchmark][measure]`): count, average, min/max at 1920x1080 and 3840x2160, 1 and 12 threads, input cached, against the pixel (0, 0) loop at 1080p.

```bash
cmake --preset release-native && cmake --build --preset release-native -j
./build/release-native/tests/tc_tests "[measure][!benchmark]"
./build/release-native/tests/tc_tests "Script 1080p re-render*"
./build/release-native/tests/tc_tests "Fusion 1080p sampled*"
```

  Run the last two on the commit before Task 1 as well (a worktree under `/tmp/claude-1000/`). Expected: within run-to-run noise. If a script without outputs got slower, fix that before going on.
- [ ] **Step 6: Write the numbers** in `bench/README.md` and **commit** `Output params: JIT for the measure block, benchmarks`.

### Task 6: Knobs evaluate and hash with a context; dependencies

**Files:**
- Create: `src/tc/graph/dependencies.{h,cpp}`
- Modify: `src/tc/graph/knob.{h,cpp}`, `src/tc/graph/graph.{h,cpp}` (`dependsOn`, `connect`), `src/tc/graph/node.h`
- Test: `tests/test_measure_refs.cpp`

**Interfaces:**
- Produces:

```cpp
// knob.h: without a context, or where an output isn't known, an output reference doesn't resolve.
double value(double frame, int i, const RenderContext* ctx = nullptr) const;
void values(double frame, std::span<double> out, const RenderContext* ctx = nullptr) const;
std::optional<double> knownValue(double frame, int i, const RenderContext& ctx) const;  // nullopt: an output it reaches isn't known
void hashValue(core::Hasher&, double frame, int i, const RenderContext& ctx) const;
bool reachesOutput(int i) const;  // directly or through other knobs

// node.h
virtual int knobCount() const { return 0; }
virtual const Knob* knobAt(int) const { return nullptr; }
virtual bool knobChoosesFrames(const Knob&) const { return false; }

// dependencies.h
struct Dependency { const Node* node; const Knob* knob = nullptr; int component = 0; };  // knob null: the node's image
bool reaches(const Dependency& from, const Dependency& target);
std::vector<const Node*> upstreamOf(const Node&);  // everything its image needs, itself included
bool outputResolves(const Node& owner, const Knob&, int component, const Node& source);  // memoised by core::editEpoch()
```

- Edges `reaches` follows: an image → its input nodes' images and each component of its own knobs; a knob component → the knob components its expression names, and the *image* of a node whose output it names. Text and path knobs' expressions included where they hold numbers. It keeps a visited set, so it ends on any graph.

- [ ] **Step 1: Failing tests** (graphs built by hand with `Knob::setExpression`, which doesn't check):
  - `reachesOutput` is true for `stats.whites`, and for `b.gain` when `b.gain` is `stats.whites`; false for `stats.threshold`;
  - `dependsOn(reader, stats)` and `dependsOn(reader, statsInput)` are true; `connect(statsInput, 0, &reader)` returns false;
  - **not a loop:** `b` reads `a`'s image and has `gain = stats.whites`; `a.gain = b.gain`; `stats` reads the plate. `outputResolves` is true for both (a node-level check would wrongly refuse this);
  - a loop forced through `Node::setInput`: `outputResolves` is false, `value` gives the knob's own value, `nodeHash` returns;
  - a knob naming its own node's output doesn't resolve;
  - `hashValue` changes with the source's measure key and not with `measuresRun()`; without outputs it adds exactly `value()`, so keys of existing scenes don't change.
- [ ] **Step 2: Run.** Expected: compile error.
- [ ] **Step 3: Implement.** Resolution order of `Node.name`: the node's knob, else its output (names can't clash within a script); an int, bool or choice knob rounds as today. `hashValue` for a component that reaches an output adds its own value, the expression's text, the frame, then per reference `hashValue` of the knob or the measure key and the component. A measured reference's `RenderContext` is a copy of `ctx` at the reference's frame. A failed measurement throws through `value`; it is never turned into the knob's own value.
- [ ] **Step 4: Run** `"[measure],[knobexpr],[graph]"` (use the tags those test files have). Expected: PASS.
- [ ] **Step 5: Commit** `Knobs evaluate and hash with a render context; dependencies follow measured references`.

### Task 7: Expressions read outputs

**Files:**
- Modify: `src/tc/nodes/script.{h,cpp}` (`setParamExpression`, every `value` / `values` call listed below, `hashParams`, `fusable`), `src/tc/render/evaluator.cpp` (`feedbackKeys`), `src/tc/scene/scene_file.cpp` if loading checks references
- Test: `tests/test_measure_refs.cpp`

**Interfaces:**
- Consumes: Task 6's knob and dependency functions.
- Produces: `std::vector<std::string> Script::referenceErrors() const`: for the panel and node item, one message per knob whose measured reference is in a loop or chooses frames.

- [ ] **Step 1: Failing tests.**
  - `grade.gain = "stats.whites / 1000"` renders the counted value; editing the plate updates it; rename `stats` and it still works; the scene saves, loads and renders the same, also with `grade` first in the file and through copy/paste of both;
  - remove `stats`, or edit its script so `whites` goes: the knob's own value; undo brings the measurement back;
  - messages from `setParamExpression`: `'stats' has no param or output 'white'`; `a param can't read its own node's output 'whites'; read it in the script`; `this makes a loop: 'stats' needs 'grade'`; on a knob used as a frame offset, `frames r` or feedback start, directly or through another knob, in either order of setting them: `'offset' chooses which frames are read, so it can't read a measured value`;
  - a script edit that makes a measured knob choose frames: own value used, `referenceErrors()` names it;
  - `nodeHash` over frames 1-1000 of a reader measures nothing;
  - A measures → B's knob reads A, B measures → C's knob reads B: right value on 1 and 12 threads;
  - a grade → grade → grade chain with the middle knob measured: the same pixels with interleave on and off;
  - a measured knob that sets a blur radius (so it sizes the region read) renders as the same constant does;
  - a feedback node whose knob reads a measurement over a Read: rewriting the file changes its key;
  - a missing file under `stats` fails the reader's render with that file's message.
- [ ] **Step 2: Run.** Expected: FAIL ("has no param 'whites'").
- [ ] **Step 3: Implement.** Pass `&ctx` in `uniformsAt`, `callUniforms` (param, camera, circle tables), `CallSetup` (paths) and use `hashValue` in both loops of `hashParams`. The frame-choosing reads (`feedbackStart`, `framesFor`, `frameRadius`) use `baseValue` when the knob `reachesOutput`. `knobChoosesFrames`: params named by `frameRefs`, `frameRadius`, `feedbackStart` and an output's `frames` (Task 8 adds formula params). `setParamExpression` replaces its cycle walk by `reaches`, keeping today's message for pure knob cycles; it also asks every node of the graph for frame-choosing knobs that reach the edited component. `feedbackKeys` walks `upstreamOf`. A node with a measured knob isn't `fusable`.
- [ ] **Step 4: Run** `ctest --preset dev`. Expected: PASS.
- [ ] **Step 5: Commit** `Knob expressions read other nodes' outputs`.

### Task 8: `level@(f)` in the script

**Files:**
- Create: `src/tc/expr/output_frames.{h,cpp}`
- Modify: `src/tc/expr/{compile.h,compile.cpp,sema.cpp}`, `src/tc/nodes/script.cpp`
- Test: `tests/test_measure_frames.cpp`

**Interfaces:**
- Produces:

```cpp
// A frame made from `frame`, int constants and int params with + - min max clamp and unary -.
class FrameFormula {
public:
    static std::optional<FrameFormula> from(const Expr&, const Ast&);
    int evaluate(int frame, const std::function<int(std::string_view param)>&) const;  // 64-bit, limited to int
    const std::vector<std::string>& params() const;
    bool operator==(const FrameFormula&) const;
};
struct OutputRead { int output; std::optional<FrameFormula> at; int uniform; int firstUniform = -1; };  // no `at`: the frames N table
std::vector<OutputRead> Program::outputReads;
```

- Each distinct (output, formula) is one hidden uniform `level@at<k>`; computed frames share the table `level@frames` (2N + 1 values) and `level@first` (int, frame - N), read with the clamped index params' tables use.

- [ ] **Step 1: Failing tests**, comparing with a direct `measure` at the frame:
  - `level@(frame - 1)`, `level@(1001)`, `level@(ref)`, `level@(max(frame - 1, first))`, `level@(clamp(frame + 2, 1, 10))`, `level@(-frame)`, and `level@(frame)` equal to `level`;
  - `level@(ref)` with ref 200 frames away: `measuresRun()` goes up by 2 (this frame and the reference);
  - the 5-frame average loop with `frames 2`, on both backends; playing 1 → 2 → 3 adds one measurement a frame; reads past N give the nearest end;
  - `frames r` with an int param; r above 256 acts as 256, below 0 as 0;
  - an edit keyed at frame 1001 changes the node hash of exactly the frames that read 1001;
  - errors: `level@(i)` or a local without `frames` → `add 'frames N' to the declaration of 'level'`; any `@` read of an output in the block → `measure can't read 'level'`; a float frame → the message `gain@(1.5)` gives;
  - a missing first file: `level@(frame - 1)` fails with that file's message, the `max(...)` form renders;
  - a formula's param refuses a measured expression (Task 7's message).
- [ ] **Step 2: Run.** Expected: FAIL.
- [ ] **Step 3: Implement.** `compile()` finds the `AtFrame` reads of outputs where it collects `atParams` (compile.cpp:253) and declares the uniforms; sema rewrites the reads. `hashParams` adds the measure key at every frame read; `callUniforms` measures those frames one after another.
- [ ] **Step 4: Run** `"[measure]~[!benchmark]"` and `ctest --preset dev`. Expected: PASS.
- [ ] **Step 5: Commit** `Output params: read an output at other frames`.

### Task 9: `@(f)` in knob expressions

**Files:**
- Modify: `src/tc/graph/knob_expr.{h,cpp}`, `src/tc/graph/knob.cpp`, `src/tc/nodes/script.cpp`
- Test: `tests/test_measure_frames.cpp`, `tests/test_knob_expr.cpp`

**Interfaces:**
- `KnobExpr::Ref` gains `bool choosesFrame = false` (the reference is inside an `@(...)`). `Lookup`'s `frame` argument is the reference's own frame.
- Syntax: `Node.name[.component]@(expr)` and `name[.component]@(expr)`; the frame rounds to a whole number; a NaN or infinite frame leaves the reference unresolved.

- [ ] **Step 1: Failing tests.** `a.k@(5)`, `a.k.y@(frame - 1)`, `k@(frame - 1)`, nested `a.k@(a.j)`; parse error `col N: expected '(' after '@'`; an animated knob read at another frame gives that frame's value; `stats.level@(1001)` measures frame 1001 only; `renameNode` renames inside and outside the `@(...)`; `x@(stats.level)` is refused by `setParamExpression` with Task 7's frame message; the loop check refuses `stats.level@(1001)` from a node `stats` depends on.
- [ ] **Step 2: Run.** Expected: FAIL at the `@`.
- [ ] **Step 3: Implement**, then **Step 4: run** `"[measure],[knobexpr]"`. Expected: PASS.
- [ ] **Step 5: Commit** `Knob expressions: @(f) reads any reference at another frame`.

### Task 10: The app

**Files:**
- Create: `src/tc/app/measure_runner.{h,cpp}`, `tests/app/test_measure.cpp`
- Modify: `src/tc/app/{knobs_widget,properties_panel,properties_bin,main_window,node_item,script_editor}.{h,cpp}`

**Interfaces:**
- Consumes: `Evaluator::measure`, `knownMeasures`, `Script::referenceErrors`.
- Produces:

```cpp
class MeasureRunner : public QObject {  // its own render::RenderThread; contexts with background = true
public:
    MeasureRunner(render::Evaluator&, QObject* parent);
    void request(std::vector<const graph::Node*> nodes, double frame);  // replaces the running request
    void stop();  // cancel and wait: part of the graph's edit guard (main_window.cpp:114)
Q_SIGNALS:
    void measured();
};
// KnobsWidget
void setMeasures(const render::Evaluator*);     // where rows look values up (known values only)
QString shownOutput(const QString& name) const;  // for tests: "5000", or "–" when unknown
```

- [ ] **Step 1: Failing tests** (offscreen, waiting as `settle.h` does):
  - a "Measured" heading with a row per output that isn't `hidden`, label and tooltip as declared; the field is read-only, its text selectable; vectors show a field per component; nothing without outputs;
  - `whites` shows 5000 once measured; right after an upstream edit it shows `–`, then the new value;
  - a knob with `stats.whites / 1000` shows its value, or `–` while unknown, and can't write that dash back into the knob;
  - setting playing on: no measuring is started, rows show known values only;
  - no open panel measures nothing; a macro node shows its rows;
  - with no node viewed, an open panel still gets its values;
  - a loop made by a script edit shows its message in the panel's list and an outline on the node item;
  - the script editor colours and completes `output`, `measure` (only where they start a declaration or block) and outputs' names, and Ctrl+click on an output goes to its row.
- [ ] **Step 2: Build `dev-app` and run.** Expected: FAIL.

```bash
cmake --preset dev-app && cmake --build --preset dev-app -j
QT_QPA_PLATFORM=offscreen ./build/dev-app/tests/app/tc_app_tests "[measure]"
```

- [ ] **Step 3: Implement.** Requests go out when the viewer emits `rendered()`, a panel opens, or the graph changes with no viewer render running (`isRendering()`), and never while playing. Rows never call `Evaluator::measure`. Knob displays use `Knob::knownValue`; so do the viewer's circle and path overlays (`circle_editor.cpp:61`, `path_editor.cpp:112`), which aren't drawn while a value is unknown, and the curve editor (`curve_editor.cpp:340,817`), which draws the knob's own curve then; keying a measured knob (`knobs_widget.cpp:820,884`) is refused while its value is unknown.
- [ ] **Step 4: Run** `ctest --preset dev-app`. Expected: PASS.
- [ ] **Step 5: Look at it.** `TC_SCREENSHOT=/tmp/claude-1000/measure.png QT_QPA_PLATFORM=offscreen ./build/dev-app/tests/app/tc_app_tests "[screenshot]"` on a scene with an open stats panel; check the greyed rows against the spec's sketch.
- [ ] **Step 6: Speed.** `release-app`: `tc_app_tests "[!benchmark]"` before and after for knob edits and playback without outputs. Expected: within noise.
- [ ] **Step 7: Commit** `App: Measured rows, values worked out in the background`.

### Task 11: Python, tc-sample, docs, example

**Files:**
- Modify: `src/tc/python/module.cpp` (Renderer at 1087), `src/tc/tools/tc_sample.cpp`, `docs/script-node.md`, `docs/app.md`, `docs/examples.md`, `docs/roadmap.md`, `CLAUDE.md`
- Create: `examples/scripts/deflicker.tcx`
- Test: `tests/python/test_tech_comper.py`, `tests/test_measure_frames.cpp`, the tc-sample smoke tests in `src/tc/tools/CMakeLists.txt`

- [ ] **Step 1: Failing tests.**

```python
def test_measure(self):
    self.assertEqual(renderer.measure(stats, 1), {"whites": 12, "peak": 2.0})  # ints as int, vectors as tuples
    with self.assertRaisesRegex(ValueError, "Renderer.measure"): stats.get("whites")
    with self.assertRaisesRegex(ValueError, "read-only"): stats.set("whites", 3)
```

  Deflicker: on a generator whose brightness changes per frame, frames 1001-1005 all have frame 1001's average within 1e-4 relative. tc-sample's smoke test expects a line `whites = 12`.
- [ ] **Step 2: Run** (Python: `ctest --test-dir build/release-native -R python`). Expected: FAIL.
- [ ] **Step 3: Implement.** `measure` goes through `cancellable` like `render`; a node without outputs gives `{}`. `deflicker.tcx` is the spec's reference-frame script with a `Reference frame` param. Docs: a section "Measuring the image" in `script-node.md` with the allowed writes, `@(f)`, `frames N`, the start-of-sequence limit and the zoomed-out cost; a dated paragraph in `CLAUDE.md` with Task 5's numbers; roadmap entries for medians/histograms and reading `stats.whites` by name.
- [ ] **Step 4: Run everything:** `ctest --preset dev`, `ctest --preset dev-app`, `ctest --test-dir build/release-native`. Expected: PASS.
- [ ] **Step 5: Commit** `Output params: Python, tc-sample, docs and the deflicker example`.
