// LLVM ORC JIT for expression kernels. All LLVM use is in this file.
//
// A kernel is `void kernel(const KernelArgs* a)`:
//
//   entry:    load the KernelArgs fields; prologue = the IR entry block's uniform instructions
//   for y in [y1, y2): for x in [x1, x2):
//             the IR blocks; each `ret` stores rgba and continues with the next pixel
//
// Every IR value becomes one LLVM scalar per component (vectors and matrices are unpacked), so
// LLVM sees plain scalar code. Each operation is emitted exactly as the interpreter computes it
// (src/tc/expr/interpreter.cpp): the same comparisons and selects, the same summation order,
// no fast-math flags and no FMA contraction, saturating float -> int. That is what makes the two
// backends bit-identical; keep it that way when adding operations.
#include "tc/expr/jit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/Orc/CompileUtils.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#if LLVM_VERSION_MAJOR >= 17
#include <llvm/TargetParser/Host.h>
#else
#include <llvm/Support/Host.h>
#endif

#include "tc/expr/host.h"
#include "tc/expr/color_math.h"
#include "tc/expr/matrix.h"
#include "tc/expr/noise.h"
#include "tc/expr/own_math.h"
#include "tc/expr/path.h"

namespace tc::expr {

namespace {

using ir::Op;

// ---- LLVM version shims (14 .. current) ----------------------------------------------------

llvm::PointerType* ptrTo(llvm::Type* elem) {
#if LLVM_VERSION_MAJOR >= 17
    return llvm::PointerType::get(elem->getContext(), 0);  // opaque pointers only
#else
    return llvm::PointerType::get(elem, 0);
#endif
}

llvm::Function* intrinsic(llvm::Module* m, llvm::Intrinsic::ID id, llvm::ArrayRef<llvm::Type*> types) {
#if LLVM_VERSION_MAJOR >= 20
    return llvm::Intrinsic::getOrInsertDeclaration(m, id, types);
#else
    return llvm::Intrinsic::getDeclaration(m, id, types);
#endif
}

template <class Fn>
#if LLVM_VERSION_MAJOR >= 15
Fn symbolToFunction(llvm::orc::ExecutorAddr addr) {
    return addr.toPtr<Fn>();
}
#else
Fn symbolToFunction(llvm::JITEvaluatedSymbol sym) {
    return reinterpret_cast<Fn>(static_cast<std::uintptr_t>(sym.getAddress()));
}
#endif

std::string errorText(llvm::Error e) {
    std::string s;
    llvm::raw_string_ostream os(s);
    os << e;
    return os.str();
}

template <class T>
T orThrow(llvm::Expected<T> v) {
    if (!v) throw std::runtime_error("JIT: " + errorText(v.takeError()));
    return std::move(*v);
}

// ---- engine: one LLJIT per process, the kernel cache ----------------------------------------

class Engine {
public:
    static Engine& get() {
        static Engine e;
        return e;
    }

    std::mutex mutex;  // serialises compiles, module adds and cache access
    std::map<std::string, std::shared_ptr<const JitKernel>> cache;
    std::set<std::string> ownDefined;  // own-math functions in the main JITDylib (ensureOwnMath)
    JitStats stats;
    int counter = 0;

    llvm::orc::LLJIT& jit() { return *jit_; }
    llvm::TargetMachine& targetMachine() { return *tm_; }

    template <class Fn>
    Fn add(std::unique_ptr<llvm::Module> m, std::unique_ptr<llvm::LLVMContext> ctx, const std::string& name) {
        if (auto err = jit_->addIRModule(llvm::orc::ThreadSafeModule(std::move(m), std::move(ctx))))
            throw std::runtime_error("JIT: " + errorText(std::move(err)));
        return symbolToFunction<Fn>(orThrow(jit_->lookup(name)));
    }

    // Machine code for an optimised module, as an object file in memory.
    std::unique_ptr<llvm::MemoryBuffer> compileObject(llvm::Module& m) {
        llvm::orc::SimpleCompiler compiler(*tm_);
        return orThrow(compiler(m));
    }

    // An object file loaded into a JITDylib of its own (so every kernel can use the same symbol
    // names: kernels cached on disk are named alike), linked against the main one (host
    // functions, libm); returns `name`'s address.
    template <class Fn>
    Fn addObject(std::unique_ptr<llvm::MemoryBuffer> obj, const std::string& name) {
        auto made = jit_->getExecutionSession().createJITDylib("tc_kernel_" + std::to_string(counter++));
        if (!made) throw std::runtime_error("JIT: " + errorText(made.takeError()));
        llvm::orc::JITDylib& jd = *made;
        jd.addToLinkOrder(jit_->getMainJITDylib());
        if (auto err = jit_->addObjectFile(jd, std::move(obj))) throw std::runtime_error("JIT: " + errorText(std::move(err)));
        return symbolToFunction<Fn>(orThrow(jit_->lookup(jd, name)));
    }

    // What machine code depends on besides the IR: LLVM, the target and its features. Part of
    // every disk cache entry.
    const std::string& codeIdentity() const { return identity_; }

private:
    Engine() {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::orc::JITTargetMachineBuilder jtmb = orThrow(llvm::orc::JITTargetMachineBuilder::detectHost());
        jtmb.setCPU(llvm::sys::getHostCPUName().str());  // kernels run where they are compiled
        jtmb.getOptions().AllowFPOpFusion = llvm::FPOpFusion::Strict;  // no FMA: match the interpreter
#if LLVM_VERSION_MAJOR >= 18
        jtmb.setCodeGenOptLevel(llvm::CodeGenOptLevel::Default);
#else
        jtmb.setCodeGenOptLevel(llvm::CodeGenOpt::Default);
#endif
        tm_ = orThrow(jtmb.createTargetMachine());
        jit_ = orThrow(llvm::orc::LLJITBuilder().setJITTargetMachineBuilder(std::move(jtmb)).create());
        // Kernels call libm (what LLVM lowers the sinc filters' sin / cos to).
        auto gen = orThrow(llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
            jit_->getDataLayout().getGlobalPrefix()));
        jit_->getMainJITDylib().addGenerator(std::move(gen));
        defineHostSymbols();
        identity_ = std::string("LLVM ") + LLVM_VERSION_STRING + "\n" + tm_->getTargetTriple().str() + "\n" +
                    tm_->getTargetCPU().str() + "\n" + tm_->getTargetFeatureString().str() + "\nO3 strict\n";
    }

    // The host functions kernels call by name (Codegen::hostFn).
    void defineHostSymbols() {
        llvm::orc::SymbolMap symbols;
        auto define = [&](const char* name, auto* fn) {
            const auto flags = llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Callable;
#if LLVM_VERSION_MAJOR >= 17
            symbols[jit_->mangleAndIntern(name)] = llvm::orc::ExecutorSymbolDef(llvm::orc::ExecutorAddr::fromPtr(fn), flags);
#else
            symbols[jit_->mangleAndIntern(name)] = llvm::JITEvaluatedSymbol(llvm::pointerToJITTargetAddress(fn), flags);
#endif
        };
        define("tc_host_inverseF", &inverseF);
        define("tc_host_inverseD", &inverseD);
        define("tc_host_pathDraw", &pathDraw);
        define("tc_host_pathFill", &pathFill);
        define("tc_host_pathDistance", &pathDistance);
        define("tc_host_pathShapes", &pathShapes);
        define("tc_host_pathLength", &pathLength);
        define("tc_host_pathAt", &pathAt);
        define("tc_host_pathTangent", &pathTangent);
        define("tc_host_colorCallF", &colorCallF);
        define("tc_host_colorCallD", &colorCallD);
        define("tc_host_colorRowsF", &colorRowsF);
        if (auto err = jit_->getMainJITDylib().define(llvm::orc::absoluteSymbols(std::move(symbols))))
            throw std::runtime_error("JIT: " + errorText(std::move(err)));
    }

    std::unique_ptr<llvm::TargetMachine> tm_;
    std::unique_ptr<llvm::orc::LLJIT> jit_;
    std::string identity_;
};

// ---- the disk cache (2026-12-09) -------------------------------------------------------------
// Compiled kernels as object files, so a script compiled once (by any process) loads in about a
// millisecond instead of 20-90 ms of optimisation and code generation: scene opens, tc-render
// runs, merged chain kernels. The key is the generated LLVM IR's text plus the code identity
// (LLVM version, target, CPU features), not the script: a change to code generation, lowering or
// the language changes the IR, so entries never outlive what made them. A file holds the identity
// and the IR it was compiled from, compared in full on load (the file name is only a hash of
// them), then the object. Unreadable, foreign or damaged files are ignored and rewritten.

std::filesystem::path defaultDiskCache() {
    namespace fs = std::filesystem;
    auto env = [](const char* n) -> std::string {
        const char* v = std::getenv(n);
        return v ? std::string(v) : std::string();
    };
    if (const char* v = std::getenv("TC_KERNEL_CACHE")) {
        const std::string s(v);
        return s == "off" ? fs::path() : fs::path(s);
    }
#if defined(_WIN32)
    const std::string base = env("LOCALAPPDATA");
    return base.empty() ? fs::path() : fs::path(base) / "tech-comper" / "kernels";
#elif defined(__APPLE__)
    const std::string home = env("HOME");
    return home.empty() ? fs::path() : fs::path(home) / "Library" / "Caches" / "tech-comper" / "kernels";
#else
    const std::string xdg = env("XDG_CACHE_HOME");
    if (!xdg.empty()) return fs::path(xdg) / "tech-comper" / "kernels";
    const std::string home = env("HOME");
    return home.empty() ? fs::path() : fs::path(home) / ".cache" / "tech-comper" / "kernels";
#endif
}

struct DiskCache {
    std::filesystem::path dir = defaultDiskCache();  // empty: off
    bool trimmed = false;                              // once per process, at the first write

    static DiskCache& get() {
        static DiskCache c;
        return c;
    }
};

constexpr char kDiskMagic[] = "tech-comper kernel 1\n";
constexpr std::uintmax_t kDiskBudget = 512ull << 20;  // trimmed to 3/4 of it, oldest first

std::uint64_t fnv1a(std::uint64_t h, const std::string& s) {
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return h;
}

std::filesystem::path diskPath(const std::string& identity, const std::string& ir, const char* prefix = "") {
    const std::uint64_t h = fnv1a(fnv1a(0xcbf29ce484222325ull, identity), ir);
    char name[40];
    std::snprintf(name, sizeof name, "%s%016llx.o", prefix, static_cast<unsigned long long>(h));
    return DiskCache::get().dir / name;
}

void putU64(std::string& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
bool getU64(const std::string& in, std::size_t& at, std::uint64_t& v) {
    if (in.size() - at < 8 || at > in.size()) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) v |= std::uint64_t(static_cast<unsigned char>(in[at + i])) << (8 * i);
    at += 8;
    return true;
}

// The object stored for (identity, ir), or null.
std::unique_ptr<llvm::MemoryBuffer> diskLoad(const std::filesystem::path& path, const std::string& identity, const std::string& ir) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return nullptr;
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const std::string magic(kDiskMagic);
    if (data.compare(0, magic.size(), magic) != 0) return nullptr;
    std::size_t at = magic.size();
    std::uint64_t n = 0;
    if (!getU64(data, at, n) || n != identity.size() || data.compare(at, n, identity) != 0) return nullptr;
    at += n;
    if (!getU64(data, at, n) || n != ir.size() || data.compare(at, n, ir) != 0) return nullptr;
    at += n;
    if (!getU64(data, at, n) || n != data.size() - at || n == 0) return nullptr;
    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);  // recently used
    return llvm::MemoryBuffer::getMemBufferCopy(llvm::StringRef(data.data() + at, n), path.filename().string());
}

// Removes the oldest entries while the directory holds more than the budget.
void diskTrim(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, std::pair<fs::path, std::uintmax_t>>> files;
    std::uintmax_t total = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".o") continue;
        std::error_code e2;
        const std::uintmax_t size = it->file_size(e2);
        const fs::file_time_type t = it->last_write_time(e2);
        if (e2) continue;
        files.push_back({t, {it->path(), size}});
        total += size;
    }
    if (total <= kDiskBudget) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& f : files) {
        if (total <= kDiskBudget / 4 * 3) break;
        if (fs::remove(f.second.first, ec)) total -= f.second.second;
    }
}

// Writes an entry next to its place, then renames it there (readers never see half a file).
bool diskStore(const std::filesystem::path& path, const std::string& identity, const std::string& ir, const llvm::MemoryBuffer& obj) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::string data(kDiskMagic);
    putU64(data, identity.size());
    data += identity;
    putU64(data, ir.size());
    data += ir;
    putU64(data, obj.getBufferSize());
    data.append(obj.getBufferStart(), obj.getBufferSize());
    static std::atomic<unsigned> serial{0};
    const fs::path tmp = path.parent_path() / ("." + path.filename().string() + "." + std::to_string(serial++) + ".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f) {
            f.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    DiskCache& dc = DiskCache::get();
    if (!dc.trimmed) {
        dc.trimmed = true;
        diskTrim(path.parent_path());
    }
    return true;
}

SpmdMode spmdFromEnv() {
    const char* v = std::getenv("TC_SPMD");
    if (!v) return SpmdMode::Auto;
    const std::string s(v);
    return s == "off" ? SpmdMode::Off : s == "always" ? SpmdMode::Always : SpmdMode::Auto;
}
std::atomic<SpmdMode> gSpmd{spmdFromEnv()};

void optimize(llvm::Module& m, llvm::TargetMachine& tm) {
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;
    llvm::PassBuilder pb(&tm);
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    // O3 (2026-11-24): its loop unrolling makes neighbourhood loops ~1.4x faster (9x9 box blur,
    // 1080p, 12 threads: 104 -> 74 ms) for ~10-30 ms more compile time, paid once per script
    // apply, while renders repeat on every knob edit. Compile, O1 / O3 (release-native): gain
    // 12 / 23 ms, blur 15 / 44 ms, reprojection 48 / 72 ms (render 60 -> 57 ms).
    llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O3);
    mpm.run(m, mam);
}

// ---- code generation ----------------------------------------------------------------------

// Byte offsets into the structs generated code reads (asserted in kernel_args.h / tile_view.h).
namespace off {
constexpr int64_t x1 = 0, y1 = 4, x2 = 8, y2 = 12, frame = 16, width = 20, height = 24, step = 28;
constexpr int64_t out = 32, rowTables = 48, outStride = 64, outX1 = 72, outY1 = 76, inputs = 80, numInputs = 88;
constexpr int64_t uniforms = 96, uniformLength = 104, channelBase = 112, channels = 120, zeroPlane = 128;
constexpr int64_t sampleFilteredF = 136, sampleFilteredD = 144;
constexpr int64_t accum = 152, weightAcc = 160, passPlanes = 168, numPass = 180, passStride = 184, passX1 = 304, passY1 = 308;
constexpr int64_t accStride = 192, accX1 = 200, accY1 = 204, accX2 = 208, accY2 = 212, splatF = 216, splatD = 224;
constexpr int64_t zNear = 232, depthTolerance = 240, splatPass = 248, windowPlanes = 256, windowStride = 264, windowBox = 272;
constexpr int64_t colorProcs = 280, colorApply = 288, formatWidth = 328, formatHeight = 332, splatSink = 336, measure = 344;
// SplatSink and SplatRecord (kernel_args.h).
constexpr int64_t sinkRecords = 0, sinkBins = 8, sinkBinCounts = 16, sinkSize = 24, sinkCapacity = 32, sinkTx1 = 40, sinkTy1 = 44,
                  sinkTx2 = 48, sinkTy2 = 52, sinkGx1 = 56, sinkGy1 = 60, sinkBinsX = 64, sinkBinShift = 68, sinkLayout = 72;
constexpr int64_t inFrameBase = 0, inFrameCount = 4, inFrameToView = 8, inViews = 16, inSize = 24;
constexpr int64_t descX1 = 0, descY1 = 4, descX2 = 8, descY2 = 12, descTx1 = 16, descTy1 = 20, descTilesX = 24;
constexpr int64_t descSlots = 32, descPlanes = 40, descSize = 48;
constexpr int64_t slotX1 = 0, slotY1 = 4, slotStride = 8, slotPlanes = 16, slotSize = 24;
}  // namespace off

class Codegen {
    using Comps = std::vector<llvm::Value*>;

public:
    // windowsOnly: the version for calls where every proven exact read has its window and the step
    // is 1 (the dispatcher checks): those reads are plain loads, with no branch to the view path.
    // hoist: compute the hoisted loops' values (ir::HoistedLoop) once per call into tables.
    Codegen(llvm::LLVMContext& ctx, llvm::Module& m, const ir::Function& f, const std::string& name, bool windowsOnly = false,
            bool internal = false, bool hoist = false)
        : hoist_(hoist), C(ctx), M(m), b(ctx), f_(f), windowsOnly_(windowsOnly) {
        i1 = b.getInt1Ty();
        i8 = b.getInt8Ty();
        i32 = b.getInt32Ty();
        i64 = b.getInt64Ty();
        f32 = b.getFloatTy();
        f64 = b.getDoubleTy();
        bytePtr = ptrTo(i8);
        auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), {bytePtr}, false);
        fn_ = llvm::Function::Create(fnTy, internal ? llvm::Function::InternalLinkage : llvm::Function::ExternalLinkage, name, &M);
        fn_->addParamAttr(0, llvm::Attribute::NoAlias);
        fn_->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn_->addFnAttr(llvm::Attribute::NoUnwind);
        args_ = fn_->getArg(0);
        if (windowsOnly_) accessGroup_ = llvm::MDNode::getDistinct(C, {});
        spmdMode_ = gSpmd;
        spmd_ = spmdMode_ != SpmdMode::Off && !windowsOnly && !hoist;
    }

    // The cost model's choice for calls at step 1 and at other steps (Auto; Always / Off: both
    // the same). A kernel that gains only at step 1 (neighbourhoods through windows) gets two
    // versions, chosen per call (generate).
    std::pair<bool, bool> spmdChoice() {
        if (!spmd_) return {false, false};
        if (spmdMode_ == SpmdMode::Always) return {true, true};
        return {spmdEligible(true), spmdEligible(false)};
    }
    void forceSpmd(bool on) { forceSpmd_ = on ? 1 : 0; }
    // The step-1 vector version: the dispatcher calls it only at step 1 with every proven exact
    // read's window present, so those reads need no stride, strided or view paths.
    void windowsAtStepOne() { windowsAtStepOne_ = true; }

    void run() {
        auto* entry = llvm::BasicBlock::Create(C, "entry", fn_);
        auto* yHead = llvm::BasicBlock::Create(C, "y.head", fn_);
        bb_.resize(f_.blocks.size());
        endBB_.resize(f_.blocks.size());
        for (std::size_t i = 0; i < f_.blocks.size(); ++i) bb_[i] = llvm::BasicBlock::Create(C, "b" + std::to_string(i), fn_);
        auto* yLatch = llvm::BasicBlock::Create(C, "y.latch", fn_);
        auto* exit = llvm::BasicBlock::Create(C, "exit", fn_);

        // entry: arguments, then the prologue (uniform entry-block code, once per call).
        b.SetInsertPoint(entry);
        loadArgs();
        vals_.resize(f_.insts.size());
        std::vector<bool> inPrologue(f_.insts.size(), false);
        for (ir::ValueId v : f_.blocks[0].insts) {
            const ir::Inst& I = f_[v];
            if (I.uniform && !ir::isTerminator(I.op) && I.op != Op::Phi) {
                inPrologue[v] = true;
                vals_[v] = emit(I);
            }
        }
        // Hoisted loops (ir::HoistedLoop): their per-iteration uniform values, once per call.
        if (hoist_ && !f_.hoisted.empty()) emitHoistTables();
        // The output column of x1 (sample units), once per call.
        llvm::Value* col0 = b.CreateSExt(b.CreateSDiv(b.CreateSub(x1_, outX1_), step_), i64);
        llvm::BasicBlock* before = b.GetInsertBlock();
        b.CreateBr(yHead);

        findSplits(inPrologue);
        if (!splits_.empty()) return runSplit(yHead, yLatch, exit, before, col0, inPrologue);
        // (spmdEligible also finds the loops the vector body uses.)
        const bool eligible = spmd_ && spmdEligible(true);
        if (spmd_ && (forceSpmd_ >= 0 ? forceSpmd_ == 1 : eligible)) return runSpmd(yHead, yLatch, exit, before, col0, inPrologue);

        auto* xHead = llvm::BasicBlock::Create(C, "x.head", fn_);
        xLatch_ = llvm::BasicBlock::Create(C, "x.latch", fn_);
        // for (y = y1; y < y2; y += step) for (x = x1; x < x2; x += step)
        b.SetInsertPoint(yHead);
        y_ = b.CreatePHI(i32, 2, "y");
        y_->addIncoming(y1_, before);
        // The output row's offset, once per row (no division per pixel).
        rowOff_ = b.CreateMul(b.CreateSExt(b.CreateSDiv(b.CreateSub(y_, outY1_), step_), i64), outStride_);
        b.CreateCondBr(b.CreateICmpSLT(y_, y2_), xHead, exit);
        // x.head's phis: from y.head (x1, col0) and from x.latch (x + step, col + 1)
        b.SetInsertPoint(xHead);
        x_ = b.CreatePHI(i32, 2, "x");
        x_->addIncoming(x1_, yHead);
        col_ = b.CreatePHI(i64, 2, "col");
        col_->addIncoming(col0, yHead);  // (yHead: its only path into xHead from outside x's loop)
        b.CreateCondBr(b.CreateICmpSLT(x_, x2_), bb_[0], yLatch);

        emitBody(inPrologue, false);

        b.SetInsertPoint(xLatch_);
        // No signed overflow: x < x2 (an int) before the step. nsw lets LLVM follow sext(x) as an
        // affine index (the windows-only version's loads and stores then look consecutive).
        x_->addIncoming(b.CreateNSWAdd(x_, step_), xLatch_);
        col_->addIncoming(b.CreateNSWAdd(col_, b.getInt64(1)), xLatch_);
        llvm::BranchInst* back = b.CreateBr(xHead);
        if (accessGroup_) {
            // Pixels are independent: the window loads read memory nothing writes during the call,
            // and each pixel's outputs go to its own addresses. Lets the loop vectorizer widen x
            // without runtime alias checks (it can't size them through the window pointers).
            llvm::Metadata* parallel[] = {llvm::MDString::get(C, "llvm.loop.parallel_accesses"), accessGroup_};
            llvm::MDNode* loop = llvm::MDNode::getDistinct(C, {nullptr, llvm::MDNode::get(C, parallel)});
            loop->replaceOperandWith(0, loop);
            back->setMetadata(llvm::LLVMContext::MD_loop, loop);
        }
        b.SetInsertPoint(yLatch);
        y_->addIncoming(b.CreateAdd(y_, step_), yLatch);
        b.CreateBr(yHead);
        b.SetInsertPoint(exit);
        b.CreateRetVoid();
    }

    // The IR blocks into bb_, then their phis' incoming values. vec: the SPMD body (runSpmd):
    // varying values are vectors of kLanes (uniform ones stay scalars, widened where they meet
    // vectors), instructions without a vector form run once per lane (scalarized).
    void emitBody(const std::vector<bool>& inPrologue, bool vec) {
        vecBody_ = vec;
        for (ir::BlockId bi = 0; bi < f_.blocks.size(); ++bi) {
            b.SetInsertPoint(bb_[bi]);
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                if (I.op != Op::Phi) continue;
                lanes_ = vec && !I.uniform ? kLanes : 0;
                std::vector<llvm::Value*> comps;
                for (int c = 0; c < I.type.components(); ++c)
                    comps.push_back(b.CreatePHI(scalarType(I.type.scalar), static_cast<unsigned>(I.operands.size())));
                lanes_ = 0;
                vals_[v] = std::move(comps);
            }
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                if (I.op == Op::Phi || inPrologue[v]) continue;
                if (const auto h = hoistedAt_.find(v); h != hoistedAt_.end()) {  // from the table (roots) or not at all
                    if (h->second.root) vals_[v] = loadHoisted(v, h->second);
                    continue;
                }
                if (ir::isTerminator(I.op)) {
                    endBB_[bi] = b.GetInsertBlock();
                    terminator(I);
                } else if (!vec || I.uniform) {
                    vals_[v] = emit(I);
                } else if (vectorizable(I)) {
                    lanes_ = kLanes;
                    vals_[v] = emit(I);
                    lanes_ = 0;
                } else {
                    vals_[v] = scalarized(I);
                }
            }
        }
        // Phi incoming values, now that every block's last LLVM block is known.
        for (ir::BlockId bi = 0; bi < f_.blocks.size(); ++bi)
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                if (I.op != Op::Phi) continue;
                for (std::size_t p = 0; p < I.operands.size(); ++p) {
                    llvm::BasicBlock* pred = endBB_[f_.blocks[bi].preds[p]];
                    for (std::size_t c = 0; c < vals_[v].size(); ++c) {
                        auto* phi = llvm::cast<llvm::PHINode>(vals_[v][c]);
                        llvm::Value* in = vals_[I.operands[p]][c];
                        if (phi->getType()->isVectorTy() && !in->getType()->isVectorTy()) {
                            llvm::IRBuilder<> pb(pred->getTerminator());
                            in = pb.CreateVectorSplat(kLanes, in);
                        }
                        phi->addIncoming(in, pred);
                    }
                }
            }
        vecBody_ = false;
    }

    // ---- SPMD (2026-12-08) --------------------------------------------------------------------
    // Gathers run kLanes pixels of a row at once: one vector body over the IR, in which every
    // varying value is a vector of the lanes' values. A varying branch that all lanes take the
    // same way branches; when the lanes disagree (or the row's last chunk is partial), the chunk
    // runs the scalar body pixel by pixel instead (nothing is written before Ret, so starting the
    // chunk again is safe). Lane operations are the scalar ones, so the bits are the same.
    static constexpr int kLanes = 8;
    // Worth it when the vectorised work outweighs the per-lane work (reads, calls) by a margin,
    // and branches in loops are uniform (a varying exit or branch in a loop makes lanes disagree
    // in nearly every chunk, which then runs twice). Weights are rough scalar costs per pixel;
    // work in loops counts 4 times per level.
    // windowLoads: exact reads with a window count as vector loads (calls at step 1); false: as
    // per-lane reads (other steps: their lanes are strided or gathered, and the per-read pattern
    // checks cost more than they save: 1080p 9x9 blur at step 2 on 1 thread, scalar 34 ms vs
    // gathers 80 vs strided loads 42).
    bool spmdEligible(bool windowLoads) {
        if (windowsOnly_ || !f_.hoisted.empty() || f_.outputs.empty()) return false;
        // Local arrays take kLanes times their stack: at most 32 KB per pixel (256 KB per chunk).
        std::size_t arrayBytes = 0;
        for (const ir::LocalArray& a : f_.arrays)
            arrayBytes += std::size_t(a.length) * std::size_t(a.type.components()) * (a.type.scalar == Scalar::Double ? 8 : 4);
        if (arrayBytes > 32 * 1024) return false;
        const std::size_t nb = f_.blocks.size();
        findLoops();
        std::vector<int> depth(nb, 0);
        for (const MLoop& l : mloops_)
            for (std::size_t bi = 0; bi < nb; ++bi) depth[bi] += l.body[bi] ? 1 : 0;
        // Window reads are vector loads, but in a masked body (varying branches) their loops run
        // while any lane goes on: a variable-radius blur ran 1.4x slower in it than scalar.
        bool diverges = false;
        for (const ir::Inst& I : f_.insts) diverges = diverges || (I.op == Op::CondBr && !I.uniform);
        // Neighbourhoods (several window reads, or one in a loop) gain from them: 1080p 9x9 blur
        // 130 -> 85 ms on 1 thread, three taps 16.5 -> 11.7. A lone pointwise read doesn't (zoomed
        // out, its lanes are gathered: a grade chain at step 2 ran 15 -> 18 ms).
        int windowReads = 0;
        for (std::size_t bi = 0; bi < nb; ++bi)
            for (ir::ValueId v : f_.blocks[bi].insts)
                if (f_[v].op == Op::Sample && !f_[v].uniform && windowedExact(f_[v])) windowReads += depth[bi] > 0 ? 2 : 1;
        const bool neighbourhood = windowLoads && !diverges && windowReads > 1;
        double gain = 0.0, cost = 0.0;
        for (std::size_t bi = 0; bi < nb; ++bi) {
            const double weight = std::pow(4.0, std::min(depth[bi], 3));
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                if (I.op == Op::Splat || I.op == Op::Reduce) return false;  // (a sum's order is part of the language)
                if (I.uniform) continue;
                const double n = I.type.components();
                switch (I.op) {
                case Op::Phi: case Op::Br: case Op::CondBr: case Op::Ret: case Op::Construct: case Op::Extract:
                case Op::Insert: case Op::Builtin: break;
                case Op::Sample: {
                    const ir::SampleRef& ref = f_.samples[std::size_t(I.imm)];
                    if (windowLoads && !diverges && windowedFiltered(I) && rowOfX(I.operands[0], true) && rowOfX(I.operands[1], false)) {
                        // Weights 8 wide, a vector load per tap and channel (calls at step 1).
                        const double t = filterTaps(ref.filter);
                        gain += weight * (8.0 + 0.5 * t * t * n);
                    } else if (windowedExact(I) && neighbourhood)
                        gain += weight * 1.0 * n;  // vector loads instead of loads and inserts per lane
                    else if (windowLoads && windowedExact(I) && !diverges)
                        break;  // one vector load: as cheap as the scalar body's
                    else
                        cost += weight * (ref.filter == Filter::None ? 12.0 + 3.0 * n : 48.0 + 10.0 * n);
                    break;
                }
                case Op::Uniform: cost += weight * 4.0 * n; break;
                case Op::Load: case Op::Store:  // a varying index gathers / scatters lane by lane
                    if (!f_[I.operands[0]].uniform) cost += weight * 2.0 * double(f_.arrays[std::size_t(I.imm)].type.components());
                    break;
                case Op::Div: gain += weight * 4.0 * n; break;
                case Op::MatVec: case Op::VecMat: case Op::MatMat: gain += weight * 2.0 * n * (n > 4 ? 3.0 : 1.0); break;
                case Op::Call:
                    if (!vectorizable(I)) {
                        cost += weight * (4.0 + 2.0 * n);
                        break;
                    }
                    switch (static_cast<BuiltinFn>(I.imm)) {
                    // Own math, 8 at a time (doubles: two registers per 8 lanes).
                    case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: case BuiltinFn::Exp: case BuiltinFn::Log:
                    case BuiltinFn::Pow: case BuiltinFn::Atan2:
                        gain += weight * (f_[I.operands[0]].type.scalar == Scalar::Float ? 20.0 : 14.0) * n;
                        break;
                    case BuiltinFn::Noise: gain += weight * 60.0; break;
                    case BuiltinFn::Fbm: gain += weight * 250.0; break;
                    case BuiltinFn::Random: gain += weight * 6.0 * double(I.operands.size()); break;
                    default: gain += weight * 3.0 * n; break;
                    }
                    break;
                default: gain += weight * n; break;
                }
            }
        }
        return spmdMode_ == SpmdMode::Always || (gain >= 12.0 && gain >= 2.0 * cost);
    }
    // An exact read with a proven range (its calls usually have a window), outside windows-only kernels.
    bool windowedExact(const ir::Inst& I) const {
        const ir::SampleRef& ref = f_.samples[std::size_t(I.imm)];
        return !windowsOnly_ && ref.filter == Filter::None && ref.bounded();
    }
    // A filtered read with a proven range and a frame the same for every lane: weights 8 wide,
    // taps loaded or gathered from the window (sampleFilteredLanes).
    bool windowedFiltered(const ir::Inst& I) const {
        const ir::SampleRef& ref = f_.samples[std::size_t(I.imm)];
        return !windowsOnly_ && ref.filter != Filter::None && ref.bounded() && (I.operands.size() < 3 || f_[I.operands[2]].uniform);
    }
    // stepX: v is X plus a value every lane shares (converted to a real, or not); else: v is
    // the same in every lane of a row (uniform values and y). A filtered read at (rowOfX(px,
    // true), rowOfX(py, false)) has its lanes' footprints one pixel apart on one row (step 1),
    // so its taps load as vectors; others gather and gain nothing over the scalar body (a sinc4
    // wobble with a fraction per pixel ran 216 -> 322 ms on 1 thread).
    bool rowOfX(ir::ValueId v, bool stepX, int depth = 0) const {
        const ir::Inst& I = f_[v];
        if (!stepX && I.uniform) return true;
        if (depth > 12) return false;
        if (I.op == Op::Builtin) {
            const auto v = static_cast<BuiltinVar>(I.imm);
            return stepX ? v == BuiltinVar::X : v != BuiltinVar::X;
        }
        if (I.op == Op::Convert) return I.operands.size() == 1 && rowOfX(I.operands[0], stepX, depth + 1);
        if (!stepX) {  // anything built from row-constant values
            if (I.op == Op::Phi || I.op == Op::Sample || I.op == Op::Load || I.op == Op::Call || I.operands.empty()) return false;
            for (ir::ValueId o : I.operands)
                if (!rowOfX(o, false, depth + 1)) return false;
            return true;
        }
        if (I.op == Op::Add)
            return (rowOfX(I.operands[0], true, depth + 1) && rowOfX(I.operands[1], false, depth + 1)) ||
                   (rowOfX(I.operands[1], true, depth + 1) && rowOfX(I.operands[0], false, depth + 1));
        if (I.op == Op::Sub) return rowOfX(I.operands[0], true, depth + 1) && rowOfX(I.operands[1], false, depth + 1);
        return false;
    }
    bool vectorizable(const ir::Inst& I) const {
        switch (I.op) {
        case Op::Sample: return windowedExact(I) || windowedFiltered(I);  // 8 wide (sampleWindowLanes, sampleFilteredLanes)
        case Op::Splat: case Op::Reduce: return false;
        case Op::Uniform: return I.operands.empty();
        case Op::Call:
            switch (static_cast<BuiltinFn>(I.imm)) {
            case BuiltinFn::Inverse: case BuiltinFn::ColorCall:
            case BuiltinFn::PathDraw: case BuiltinFn::PathFill: case BuiltinFn::PathDistance: case BuiltinFn::PathAt:
            case BuiltinFn::PathTangent: case BuiltinFn::PathLength: case BuiltinFn::PathShapes: return false;
            case BuiltinFn::Fbm: return f_[I.operands[1]].uniform;  // the octave loop stays a loop
            default: return true;
            }
        default: return true;
        }
    }
    // I once per lane, its operands' lanes extracted; the results gathered into vectors.
    Comps scalarized(const ir::Inst& I) { return scalarized(I, [&] { return emit(I); }); }
    // The same with another emitter for one lane (vals_ holds that lane's operands meanwhile).
    Comps scalarized(const ir::Inst& I, const std::function<Comps()>& one) {
        std::vector<std::pair<ir::ValueId, Comps>> saved;
        for (ir::ValueId o : I.operands) {
            bool seen = false;
            for (const auto& sv : saved) seen = seen || sv.first == o;
            if (!seen) saved.emplace_back(o, vals_[o]);
        }
        Comps out(static_cast<std::size_t>(I.type.components()), nullptr);
        for (int l = 0; l < kLanes; ++l) {
            for (const auto& [o, c] : saved) {
                Comps lane = c;
                for (llvm::Value*& v : lane)
                    if (v->getType()->isVectorTy()) v = b.CreateExtractElement(v, static_cast<std::uint64_t>(l));
                vals_[o] = std::move(lane);
            }
            const Comps r = one();
            for (std::size_t k = 0; k < out.size(); ++k) {
                if (!out[k]) out[k] = llvm::UndefValue::get(llvm::FixedVectorType::get(r[k]->getType(), kLanes));
                out[k] = b.CreateInsertElement(out[k], r[k], static_cast<std::uint64_t>(l));
            }
        }
        for (auto& [o, c] : saved) vals_[o] = std::move(c);
        return out;
    }
    // ---- the masked vector body (2026-12-08) ---------------------------------------------------
    // Kernels with varying branches run linearised: every block runs in a loop-contiguous
    // topological order under a mask of the lanes that reach it (blocks no lane reaches are
    // skipped), loops repeat while any lane goes round, phis are selects by the edges' masks, and
    // each output is selected into place at the lane's return. Values crossing blocks live in
    // stack slots (SROA makes them SSA again), so a skipped block leaves defined values. Lanes a
    // block doesn't run compute garbage from defined values (no trap: int division is guarded,
    // reads clamp), never stored. A loop whose lanes may leave at different iterations (a varying
    // branch inside) keeps each value used after it as it was at each lane's exit (captured at the
    // end of every iteration under the mask of lanes that left in it).
    struct MLoop {
        ir::BlockId header = 0;
        std::vector<bool> body;
        int parent = -1;
        bool capture = false;
        std::vector<ir::ValueId> liveOuts;  // defined in it, used after it (capture only)
    };
    struct MItem {
        bool loop = false;
        int id = 0;  // block or loop
        std::vector<MItem> items;
    };
    std::vector<MLoop> mloops_;
    std::vector<int> loopOf_;                       // innermost loop per block (-1: none)
    std::vector<bool> inV_, crossUsed_, prologue_;  // vector values; used in another block; in the prologue
    std::vector<Comps> defSlot_, phiSlot_;          // per value: its slots (crossUsed), phis' incoming
    std::vector<llvm::Value*> maskSlot_;            // per block: the lanes that reach it (accumulated)
    std::vector<llvm::Value*> exitIter_;            // per loop: the lanes leaving it this iteration
    std::vector<std::map<ir::ValueId, Comps>> lo_;  // per loop: captured live-outs
    Comps outSlot_;
    llvm::Type* maskTy_ = nullptr;
    std::vector<std::pair<llvm::Value*, llvm::Type*>> slotInit_;

    bool loopHas(int L, ir::BlockId bk) const { return mloops_[std::size_t(L)].body[bk]; }
    // The loop whose capture a use in block `use` of a value defined in block `def` reads: the
    // outermost capturing loop holding def but not use (-1: the value's own slot).
    int captureFor(ir::BlockId def, ir::BlockId use) const {
        int best = -1;
        for (int L = loopOf_[def]; L >= 0; L = mloops_[std::size_t(L)].parent)
            if (mloops_[std::size_t(L)].capture && !loopHas(L, use)) best = L;
        return best;
    }

    // Natural loops (merged by header), their nesting, each block's innermost loop.
    void findLoops() {
        const std::size_t nb = f_.blocks.size();
        mloops_.clear();
        for (ir::BlockId p = 0; p < nb; ++p) {
            const ir::Inst& t = f_[f_.blocks[p].insts.back()];
            for (ir::BlockId h : t.target) {
                if (h == ir::kNone || h > p) continue;  // back edges: to a block at or before (RPO)
                auto it = std::find_if(mloops_.begin(), mloops_.end(), [&](const MLoop& l) { return l.header == h; });
                if (it == mloops_.end()) {
                    mloops_.push_back({h, std::vector<bool>(nb, false), -1, false, {}});
                    it = mloops_.end() - 1;
                    it->body[h] = true;
                }
                std::vector<ir::BlockId> stack;
                if (!it->body[p]) {
                    it->body[p] = true;
                    stack.push_back(p);
                }
                while (!stack.empty()) {
                    const ir::BlockId x = stack.back();
                    stack.pop_back();
                    for (ir::BlockId q : f_.blocks[x].preds)
                        if (!it->body[q]) {
                            it->body[q] = true;
                            stack.push_back(q);
                        }
                }
            }
        }
        auto size = [&](const MLoop& l) { return std::count(l.body.begin(), l.body.end(), true); };
        for (std::size_t a = 0; a < mloops_.size(); ++a) {
            int best = -1;
            for (std::size_t c = 0; c < mloops_.size(); ++c)
                if (c != a && mloops_[c].body[mloops_[a].header] && (best < 0 || size(mloops_[c]) < size(mloops_[std::size_t(best)])))
                    best = int(c);
            mloops_[a].parent = best;
        }
        loopOf_.assign(nb, -1);
        for (ir::BlockId bk = 0; bk < nb; ++bk)
            for (std::size_t l = 0; l < mloops_.size(); ++l)
                if (mloops_[l].body[bk] && (loopOf_[bk] < 0 || size(mloops_[l]) < size(mloops_[std::size_t(loopOf_[bk])]))) loopOf_[bk] = int(l);
    }

    void analyseMasked() {
        const std::size_t nb = f_.blocks.size();
        findLoops();
        for (MLoop& l : mloops_)
            for (ir::BlockId bk = 0; bk < nb; ++bk) {
                const ir::Inst& t = f_[f_.blocks[bk].insts.back()];
                if (l.body[bk] && t.op == Op::CondBr && !t.uniform) l.capture = true;
            }

        // Uses: (value, the block it is used in; a phi's incoming is used at the end of its pred).
        auto forUses = [&](auto&& fn) {
            for (ir::BlockId bk = 0; bk < nb; ++bk)
                for (ir::ValueId u : f_.blocks[bk].insts) {
                    const ir::Inst& I = f_[u];
                    for (std::size_t i = 0; i < I.operands.size(); ++i)
                        fn(u, I.operands[i], I.op == Op::Phi ? f_.blocks[bk].preds[i] : bk);
                }
        };
        crossUsed_.assign(f_.insts.size(), false);
        forUses([&](ir::ValueId, ir::ValueId o, ir::BlockId use) {
            if (!prologue_[o] && f_[o].block != use) crossUsed_[o] = true;
        });
        for (std::size_t l = 0; l < mloops_.size(); ++l) {
            if (!mloops_[l].capture) continue;
            std::vector<bool> seen(f_.insts.size(), false);
            forUses([&](ir::ValueId, ir::ValueId o, ir::BlockId use) {
                if (!prologue_[o] && !seen[o] && mloops_[l].body[f_[o].block] && !mloops_[l].body[use]) {
                    seen[o] = true;
                    mloops_[l].liveOuts.push_back(o);
                }
            });
        }
        // Vector values: the varying ones; header phis whose back edges bring different values in
        // a loop with a varying branch (lanes may come round different ways); then everything
        // using a vector or a capture.
        inV_.assign(f_.insts.size(), false);
        for (ir::ValueId v = 0; v < f_.insts.size(); ++v) {
            const ir::Inst& I = f_[v];
            if (prologue_[v] || ir::isTerminator(I.op)) continue;
            inV_[v] = !I.uniform;
            if (I.op == Op::Phi)  // values from a loop whose lanes leave at different iterations
                for (ir::BlockId p : f_.blocks[I.block].preds)
                    for (int L = loopOf_[p]; L >= 0; L = mloops_[std::size_t(L)].parent)
                        if (mloops_[std::size_t(L)].capture && !loopHas(L, I.block)) inV_[v] = true;
            const int L = loopOf_[I.block];
            if (I.op == Op::Phi && L >= 0 && mloops_[std::size_t(L)].header == I.block && mloops_[std::size_t(L)].capture) {
                const auto& preds = f_.blocks[I.block].preds;
                ir::ValueId back = ir::kNone;
                for (std::size_t i = 0; i < preds.size(); ++i)
                    if (loopHas(L, preds[i])) {
                        if (back != ir::kNone && back != I.operands[i]) inV_[v] = true;
                        back = I.operands[i];
                    }
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            forUses([&](ir::ValueId u, ir::ValueId o, ir::BlockId use) {
                if (inV_[u] || prologue_[u] || ir::isTerminator(f_[u].op) || prologue_[o]) return;
                if (inV_[o] || captureFor(f_[o].block, use) >= 0) {
                    inV_[u] = true;
                    changed = true;
                }
            });
        }
    }

    // Blocks in RPO with each loop's blocks together at its header's place (a topological order
    // of the graph without back edges, every loop contiguous).
    void placeItems(int L, std::vector<MItem>& out, std::vector<bool>& placed) {
        for (ir::BlockId bk = 0; bk < f_.blocks.size(); ++bk) {
            if (placed[bk] || (L >= 0 && !loopHas(L, bk))) continue;
            int child = loopOf_[bk];  // the loop directly inside L that holds bk, if any
            if (child == L)
                child = -1;
            else
                while (child >= 0 && mloops_[std::size_t(child)].parent != L) child = mloops_[std::size_t(child)].parent;
            if (child >= 0) {
                MItem it{true, child, {}};
                placeItems(child, it.items, placed);
                out.push_back(std::move(it));
            } else {
                placed[bk] = true;
                out.push_back({false, int(bk), {}});
            }
        }
    }

    llvm::Value* slot(llvm::Type* ty, const char* name) {
        llvm::IRBuilder<> eb(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
        llvm::AllocaInst* a = eb.CreateAlloca(ty, nullptr, name);
        slotInit_.emplace_back(a, ty);
        return a;
    }
    Comps slots(ir::ValueId v, bool vec, const char* name) {
        Comps r;
        for (int c = 0; c < f_[v].type.components(); ++c) {
            lanes_ = vec ? kLanes : 0;
            llvm::Type* t = scalarType(f_[v].type.scalar);
            lanes_ = 0;
            r.push_back(slot(t, name));
        }
        return r;
    }
    llvm::Value* loadSlot(llvm::Value* s) { return b.CreateLoad(llvm::cast<llvm::AllocaInst>(s)->getAllocatedType(), s); }
    void storeSlot(llvm::Value* v, llvm::Value* s) {
        if (llvm::cast<llvm::AllocaInst>(s)->getAllocatedType()->isVectorTy() && !v->getType()->isVectorTy()) v = b.CreateVectorSplat(kLanes, v);
        b.CreateStore(v, s);
    }
    Comps loadSlots(const Comps& s) {
        Comps r;
        for (llvm::Value* x : s) r.push_back(loadSlot(x));
        return r;
    }
    // Operand o as seen from block `use`.
    Comps view(ir::ValueId o, ir::BlockId use) {
        if (prologue_[o]) return vals_[o];
        const int L = captureFor(f_[o].block, use);
        return loadSlots(L >= 0 ? lo_[std::size_t(L)].at(o) : defSlot_[o]);
    }
    llvm::Value* splatMask(llvm::Value* m) { return m->getType()->isVectorTy() ? m : b.CreateVectorSplat(kLanes, m); }

    void emitMasked(llvm::BasicBlock* vLatch) {
        const std::size_t nb = f_.blocks.size();
        maskTy_ = llvm::FixedVectorType::get(i1, kLanes);
        slotInit_.clear();
        defSlot_.assign(f_.insts.size(), {});
        phiSlot_.assign(f_.insts.size(), {});
        for (ir::ValueId v = 0; v < f_.insts.size(); ++v) {
            if (prologue_[v] || ir::isTerminator(f_[v].op)) continue;
            if (crossUsed_[v]) defSlot_[v] = slots(v, inV_[v], "val");
            if (f_[v].op == Op::Phi) phiSlot_[v] = slots(v, inV_[v], "phi");
        }
        maskSlot_.assign(nb, nullptr);
        for (std::size_t bk = 0; bk < nb; ++bk) maskSlot_[bk] = slot(maskTy_, "mask");
        exitIter_.assign(mloops_.size(), nullptr);
        lo_.assign(mloops_.size(), {});
        for (std::size_t l = 0; l < mloops_.size(); ++l) {
            if (!mloops_[l].capture) continue;
            exitIter_[l] = slot(maskTy_, "exits");
            for (ir::ValueId v : mloops_[l].liveOuts) lo_[l][v] = slots(v, true, "live");
        }
        outSlot_.clear();
        for (std::size_t k = 0; k < f_.outputs.size(); ++k) outSlot_.push_back(slot(llvm::FixedVectorType::get(f32, kLanes), "out"));
        // Every slot starts at zero in each chunk (no undefined lanes); the entry block's mask all lanes.
        for (const auto& [s, ty] : slotInit_) b.CreateStore(llvm::Constant::getNullValue(ty), s);
        b.CreateStore(llvm::Constant::getAllOnesValue(maskTy_), maskSlot_[0]);

        std::vector<MItem> items;
        std::vector<bool> placed(nb, false);
        placeItems(-1, items, placed);
        emitItems(items);

        // The chunk's outputs.
        llvm::Value* o = b.CreateAdd(rowOff_, col_);
        auto* vecTy = llvm::FixedVectorType::get(f32, kLanes);
        std::vector<std::pair<llvm::Value*, llvm::Value*>> stores;
        for (std::size_t k = 0; k < f_.outputs.size(); ++k)
            stores.emplace_back(loadSlot(outSlot_[k]), b.CreateBitCast(elementPtr(f32, out_[k], o), ptrTo(vecTy)));
        auto* whole = llvm::BasicBlock::Create(C, "m.store", fn_);
        auto* part = llvm::BasicBlock::Create(C, "m.storepart", fn_);
        b.CreateCondBr(full_, whole, part);
        b.SetInsertPoint(whole);
        for (const auto& [v, ptr] : stores) b.CreateAlignedStore(v, ptr, llvm::Align(4));
        b.CreateBr(vLatch);
        b.SetInsertPoint(part);
        for (const auto& [v, ptr] : stores) b.CreateMaskedStore(v, ptr, llvm::Align(4), mask_);
        b.CreateBr(vLatch);
    }

    void emitItems(const std::vector<MItem>& items) {
        for (const MItem& it : items) {
            if (!it.loop) {
                emitMaskedBlock(ir::BlockId(it.id), true);
                continue;
            }
            const MLoop& L = mloops_[std::size_t(it.id)];
            auto* check = llvm::BasicBlock::Create(C, "m.loop", fn_);
            auto* iter = llvm::BasicBlock::Create(C, "m.iter", fn_);
            auto* after = llvm::BasicBlock::Create(C, "m.after", fn_);
            b.CreateBr(check);
            b.SetInsertPoint(check);
            b.CreateCondBr(b.CreateOrReduce(loadSlot(maskSlot_[L.header])), iter, after);
            b.SetInsertPoint(iter);
            if (L.capture) b.CreateStore(llvm::Constant::getNullValue(maskTy_), exitIter_[std::size_t(it.id)]);
            if (it.items.empty() || it.items[0].loop || ir::BlockId(it.items[0].id) != L.header) throw std::logic_error("JIT: loop order");
            emitMaskedBlock(L.header, false);
            emitItems(std::vector<MItem>(it.items.begin() + 1, it.items.end()));
            if (L.capture) {  // the lanes that left in this iteration keep its values
                llvm::Value* left = loadSlot(exitIter_[std::size_t(it.id)]);
                for (ir::ValueId v : L.liveOuts) {
                    const Comps now = view(v, L.header);
                    const Comps& s = lo_[std::size_t(it.id)].at(v);
                    for (std::size_t c = 0; c < s.size(); ++c) {
                        llvm::Value* x = now[c];
                        if (!x->getType()->isVectorTy()) x = b.CreateVectorSplat(kLanes, x);
                        b.CreateStore(b.CreateSelect(left, x, loadSlot(s[c])), s[c]);
                    }
                }
            }
            b.CreateBr(check);
            b.SetInsertPoint(after);
        }
    }

    void emitMaskedBlock(ir::BlockId bk, bool guard) {
        llvm::Value* m = loadSlot(maskSlot_[bk]);
        b.CreateStore(llvm::Constant::getNullValue(maskTy_), maskSlot_[bk]);
        llvm::BasicBlock* next = nullptr;
        if (guard) {
            auto* body = llvm::BasicBlock::Create(C, "m.b" + std::to_string(bk), fn_);
            next = llvm::BasicBlock::Create(C, "m.n" + std::to_string(bk), fn_);
            b.CreateCondBr(b.CreateOrReduce(m), body, next);
            b.SetInsertPoint(body);
        }
        curMask_ = m;
        for (ir::ValueId v : f_.blocks[bk].insts) {
            const ir::Inst& I = f_[v];
            if (prologue_[v]) continue;
            if (I.op == Op::Phi) {
                vals_[v] = loadSlots(phiSlot_[v]);
            } else if (I.op == Op::Br) {
                edge(bk, I.target[0], m);
            } else if (I.op == Op::CondBr) {
                llvm::Value* c = (f_[I.operands[0]].block == bk || prologue_[I.operands[0]]) ? vals_[I.operands[0]][0] : view(I.operands[0], bk)[0];
                if (I.target[0] == I.target[1]) {
                    edge(bk, I.target[0], m);
                } else {
                    llvm::Value* none = llvm::Constant::getNullValue(maskTy_);
                    llvm::Value *e0, *e1;
                    if (c->getType()->isVectorTy()) {
                        e0 = b.CreateAnd(m, c);
                        e1 = b.CreateAnd(m, b.CreateNot(c));
                    } else {
                        e0 = b.CreateSelect(c, m, none);
                        e1 = b.CreateSelect(c, none, m);
                    }
                    edge(bk, I.target[0], e0);
                    edge(bk, I.target[1], e1);
                }
            } else if (I.op == Op::Ret) {
                for (std::size_t k = 0; k < I.operands.size(); ++k) {
                    const ir::ValueId o = I.operands[k];
                    llvm::Value* x = (f_[o].block == bk || prologue_[o]) ? vals_[o][0] : view(o, bk)[0];
                    if (!x->getType()->isVectorTy()) x = b.CreateVectorSplat(kLanes, x);
                    b.CreateStore(b.CreateSelect(m, x, loadSlot(outSlot_[k])), outSlot_[k]);
                }
            } else {
                for (ir::ValueId o : I.operands)
                    if (!prologue_[o] && f_[o].block != bk) vals_[o] = view(o, bk);
                if (!inV_[v]) {
                    vals_[v] = emit(I);
                } else if (vectorizable(I)) {
                    lanes_ = kLanes;
                    vals_[v] = emit(I);
                    lanes_ = 0;
                } else {
                    vals_[v] = scalarized(I);
                }
            }
            if (crossUsed_[v] && !ir::isTerminator(I.op))
                for (std::size_t c = 0; c < defSlot_[v].size(); ++c) storeSlot(vals_[v][c], defSlot_[v][c]);
        }
        curMask_ = nullptr;
        if (guard) {
            b.CreateBr(next);
            b.SetInsertPoint(next);
        }
    }

    // Lanes e go from block p to s: s's mask, its phis' incoming values, the exits of loops it leaves.
    void edge(ir::BlockId p, ir::BlockId s, llvm::Value* e) {
        b.CreateStore(b.CreateOr(loadSlot(maskSlot_[s]), e), maskSlot_[s]);
        const auto& preds = f_.blocks[s].preds;
        llvm::Value* any = nullptr;
        for (ir::ValueId v : f_.blocks[s].insts) {
            const ir::Inst& I = f_[v];
            if (I.op != Op::Phi) break;
            std::size_t i = 0;
            while (i < preds.size() && preds[i] != p) ++i;
            const ir::ValueId o = I.operands[i];
            const Comps in = (prologue_[o] || f_[o].block == p) ? vals_[o] : view(o, p);
            for (std::size_t c = 0; c < phiSlot_[v].size(); ++c) {
                llvm::Value* old = loadSlot(phiSlot_[v][c]);
                llvm::Value* x = in[c];
                if (inV_[v]) {
                    if (!x->getType()->isVectorTy()) x = b.CreateVectorSplat(kLanes, x);
                    b.CreateStore(b.CreateSelect(e, x, old), phiSlot_[v][c]);
                } else {
                    if (!any) any = b.CreateOrReduce(e);
                    b.CreateStore(b.CreateSelect(any, x, old), phiSlot_[v][c]);
                }
            }
        }
        for (int L = loopOf_[p]; L >= 0; L = mloops_[std::size_t(L)].parent)
            if (!loopHas(L, s) && mloops_[std::size_t(L)].capture)
                b.CreateStore(b.CreateOr(loadSlot(exitIter_[std::size_t(L)]), e), exitIter_[std::size_t(L)]);
    }

    void runSpmd(llvm::BasicBlock* yHead, llvm::BasicBlock* yLatch, llvm::BasicBlock* exit, llvm::BasicBlock* before, llvm::Value* col0,
                 const std::vector<bool>& inPrologue) {
        auto block = [&](const char* n) { return llvm::BasicBlock::Create(C, n, fn_); };
        auto *xHead = block("x.head"), *chunk = block("v.chunk"), *vLatch = block("v.latch");
        std::vector<llvm::BasicBlock*> scalarBB = bb_, vecBB(f_.blocks.size());
        spmdBody_ = true;
        bool diverges = false;  // a varying branch: the masked body
        for (const ir::Inst& I : f_.insts) diverges = diverges || (I.op == Op::CondBr && !I.uniform);
        if (!diverges)
            for (std::size_t i = 0; i < vecBB.size(); ++i) vecBB[i] = llvm::BasicBlock::Create(C, "v" + std::to_string(i), fn_);
        b.SetInsertPoint(yHead);
        y_ = b.CreatePHI(i32, 2, "y");
        y_->addIncoming(y1_, before);
        rowOff_ = b.CreateMul(b.CreateSExt(b.CreateSDiv(b.CreateSub(y_, outY1_), step_), i64), outStride_);
        b.CreateCondBr(b.CreateICmpSLT(y_, y2_), xHead, exit);
        b.SetInsertPoint(xHead);
        llvm::PHINode* xc = b.CreatePHI(i32, 2, "xc");
        llvm::PHINode* cc = b.CreatePHI(i64, 2, "colc");
        xc->addIncoming(x1_, yHead);
        cc->addIncoming(col0, yHead);
        b.CreateCondBr(b.CreateICmpSLT(xc, x2_), chunk, yLatch);
        // Every chunk runs the vector body. The row's last one may be partial: its extra lanes
        // repeat its last pixel (any read stays where the scalar code reads) and aren't stored.
        b.SetInsertPoint(chunk);
        std::vector<llvm::Constant*> laneIndex;
        for (int l = 0; l < kLanes; ++l) laneIndex.push_back(b.getInt32(static_cast<std::uint32_t>(l)));
        llvm::Value* lanes = llvm::ConstantVector::get(laneIndex);
        llvm::Value* count = b.CreateSDiv(b.CreateAdd(b.CreateSub(x2_, xc), b.CreateSub(step_, b.getInt32(1))), step_);  // pixels left
        full_ = b.CreateICmpSGE(count, b.getInt32(kLanes));
        mask_ = b.CreateICmpSLT(lanes, b.CreateVectorSplat(kLanes, count));
        llvm::Value* lastLane = b.CreateSelect(full_, b.getInt32(kLanes - 1), b.CreateSub(count, b.getInt32(1)));
        llvm::Value* laneUsed = b.CreateSelect(mask_, lanes, b.CreateVectorSplat(kLanes, lastLane));
        xv_ = b.CreateAdd(b.CreateVectorSplat(kLanes, xc), b.CreateMul(laneUsed, b.CreateVectorSplat(kLanes, step_)));
        x_ = xc;
        col_ = cc;
        xLatch_ = vLatch;
        if (diverges) {
            prologue_ = inPrologue;
            analyseMasked();
            emitMasked(vLatch);
        } else {
            b.CreateBr(vecBB[0]);
            bb_ = vecBB;
            emitBody(inPrologue, true);
        }
        b.SetInsertPoint(vLatch);
        xc->addIncoming(b.CreateNSWAdd(xc, b.CreateNSWMul(step_, b.getInt32(kLanes))), vLatch);
        cc->addIncoming(b.CreateNSWAdd(cc, b.getInt64(kLanes)), vLatch);
        b.CreateBr(xHead);
        for (llvm::BasicBlock* bb : scalarBB) bb->eraseFromParent();  // run()'s blocks, unused

        b.SetInsertPoint(yLatch);
        y_->addIncoming(b.CreateAdd(y_, step_), yLatch);
        b.CreateBr(yHead);
        b.SetInsertPoint(exit);
        b.CreateRetVoid();
    }

private:
    struct Input {
        llvm::Value *frameBase, *frameCount, *frameToView, *views;
    };

    llvm::Type* scalarType(Scalar s) const {
        switch (s) {
        case Scalar::Bool: return vt(i1);
        case Scalar::Int: return vt(i32);
        case Scalar::Float: return vt(f32);
        default: return vt(f64);
        }
    }
    // SPMD: while lanes_ > 0 (a varying instruction of the vector body), types and constants are
    // vectors of lanes_.
    llvm::Type* vt(llvm::Type* t) const { return lanes_ ? llvm::FixedVectorType::get(t, static_cast<unsigned>(lanes_)) : t; }
    // elem in like's shape (a vector of as many, or a scalar).
    static llvm::Type* shaped(llvm::Type* elem, llvm::Value* like) {
        if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(like->getType())) return llvm::FixedVectorType::get(elem, v->getNumElements());
        return elem;
    }
    llvm::Constant* ci(std::int32_t v) const { return llvm::ConstantInt::get(vt(i32), static_cast<std::uint64_t>(static_cast<std::uint32_t>(v))); }
    // Values of an operand list, widened to vectors in the vector body's varying instructions.
    Comps widen(const Comps& c) {
        if (!lanes_) return c;
        Comps r = c;
        for (llvm::Value*& v : r)
            if (!v->getType()->isVectorTy()) v = b.CreateVectorSplat(static_cast<unsigned>(lanes_), v);
        return r;
    }
    static bool isReal(Scalar s) { return s == Scalar::Float || s == Scalar::Double; }

    // ---- memory -------------------------------------------------------------------------------

    // Everything the kernel reads (arguments, tables, input pixels) is constant during the call,
    // and the outputs are separate memory: invariant loads let LLVM hoist and CSE them.
    llvm::Value* load(llvm::Type* ty, llvm::Value* ptr) {
        llvm::LoadInst* l = b.CreateLoad(ty, b.CreateBitCast(ptr, ptrTo(ty)));
        l->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(C, {}));
        return l;
    }
    llvm::Value* at(llvm::Value* base, int64_t byteOffset) { return b.CreateConstInBoundsGEP1_64(i8, base, static_cast<uint64_t>(byteOffset)); }
    llvm::Value* field(llvm::Type* ty, llvm::Value* base, int64_t byteOffset) { return load(ty, at(base, byteOffset)); }
    // base[index] for an array of `ty` (base: a byte pointer).
    llvm::Value* element(llvm::Type* ty, llvm::Value* base, llvm::Value* index) {
        return load(ty, b.CreateInBoundsGEP(ty, b.CreateBitCast(base, ptrTo(ty)), index));
    }
    llvm::Value* elementPtr(llvm::Type* ty, llvm::Value* base, llvm::Value* index) {
        return b.CreateInBoundsGEP(ty, b.CreateBitCast(base, ptrTo(ty)), index);
    }
    // A zero-filled constant array, read in place of absent uniforms and inputs.
    llvm::Value* zeros() {
        if (!zeros_) {
            auto* ty = llvm::ArrayType::get(i64, 16);  // the largest value: a dmat4
            zeros_ = new llvm::GlobalVariable(M, ty, true, llvm::GlobalValue::PrivateLinkage, llvm::ConstantAggregateZero::get(ty), "zeros");
        }
        return b.CreateBitCast(zeros_, bytePtr);
    }

    void loadArgs() {
        x1_ = field(i32, args_, off::x1);
        y1_ = field(i32, args_, off::y1);
        x2_ = field(i32, args_, off::x2);
        y2_ = field(i32, args_, off::y2);
        step_ = windowsOnly_ ? static_cast<llvm::Value*>(b.getInt32(1)) : field(i32, args_, off::step);
        frame_ = field(i32, args_, off::frame);
        width_ = field(i32, args_, off::width);
        height_ = field(i32, args_, off::height);
        formatWidth_ = field(i32, args_, off::formatWidth);
        formatHeight_ = field(i32, args_, off::formatHeight);
        // Output planes: one pointer per channel the kernel writes (KernelCall guarantees each).
        {
            llvm::Value* table = field(bytePtr, args_, off::out);
            out_.clear();
            for (std::size_t k = 0; k < f_.outputs.size(); ++k) out_.push_back(field(bytePtr, table, static_cast<int64_t>(8 * k)));
        }
        outStride_ = field(i64, args_, off::outStride);
        outX1_ = field(i32, args_, off::outX1);
        outY1_ = field(i32, args_, off::outY1);

        // Windows of the sites with proven offset ranges: stride and channel bases, once per call.
        winStride_.assign(f_.samples.size(), nullptr);
        winBase_.assign(f_.samples.size(), {});
        winBox_.assign(f_.samples.size(), {});
        {
            llvm::Value* planes = field(bytePtr, args_, off::windowPlanes);
            llvm::Value* strides = field(bytePtr, args_, off::windowStride);
            llvm::Value* boxes = field(bytePtr, args_, off::windowBox);
            for (std::size_t site = 0; site < f_.samples.size(); ++site) {
                const ir::SampleRef& ref = f_.samples[site];
                if (!ref.bounded()) continue;
                winStride_[site] = element(i64, strides, b.getInt64(static_cast<int64_t>(site)));
                for (std::size_t c = 0; c < ref.channels.size(); ++c)
                    winBase_[site].push_back(element(i64, planes, b.getInt64(static_cast<int64_t>(site * 4 + c))));
                winPtr_.resize(f_.samples.size());
                for (llvm::Value* w : winBase_[site]) winPtr_[site].push_back(b.CreateIntToPtr(w, ptrTo(f32)));
                // Filtered reads check their footprint against the window (x1, y1, x2, y2); SPMD
                // exact reads clamp their lanes into it.
                for (int k = 0; k < 4; ++k) winBox_[site].push_back(element(i32, boxes, b.getInt64(static_cast<int64_t>(site * 4 + k))));
            }
        }

        // Inputs the program reads; a missing one (index >= numInputs) reads as all zeros.
        llvm::Value* inputs = field(bytePtr, args_, off::inputs);
        llvm::Value* numInputs = field(i32, args_, off::numInputs);
        int maxInput = -1;
        for (const ir::SampleRef& s : f_.samples) maxInput = std::max(maxInput, s.input);
        for (int i = 0; i <= maxInput; ++i) {
            llvm::Value* present = b.CreateICmpSLT(b.getInt32(i), numInputs);
            llvm::Value* in = b.CreateSelect(present, at(inputs, i * off::inSize), zeros());
            Input r;
            r.frameBase = field(i32, in, off::inFrameBase);
            r.frameCount = field(i32, in, off::inFrameCount);
            r.frameToView = field(bytePtr, in, off::inFrameToView);
            r.views = field(bytePtr, in, off::inViews);
            inputs_.push_back(r);
        }
        // Splat accumulators and pass channels (only splat kernels have them).
        bool splats = false;
        for (const ir::Inst& I : f_.insts) splats = splats || I.op == Op::Splat;
        if (splats) {
            llvm::Value* accArr = field(bytePtr, args_, off::accum);
            for (std::size_t c = 0; c < f_.outputs.size(); ++c) accum_.push_back(element(bytePtr, accArr, b.getInt64(int64_t(c))));
            accArr_ = accArr;
            weightAcc_ = field(bytePtr, args_, off::weightAcc);
            passPlanes_ = field(bytePtr, args_, off::passPlanes);
            numPass_ = field(i32, args_, off::numPass);
            passStride_ = field(i64, args_, off::passStride);
            passX1_ = field(i32, args_, off::passX1);
            passY1_ = field(i32, args_, off::passY1);
        }
        measure_ = field(bytePtr, args_, off::measure);
        accStride_ = field(i64, args_, off::accStride);
        accX1_ = field(i32, args_, off::accX1);
        accY1_ = field(i32, args_, off::accY1);
        accX2_ = field(i32, args_, off::accX2);
        accY2_ = field(i32, args_, off::accY2);
        splatPass_ = field(i32, args_, off::splatPass);
        zNear_ = field(bytePtr, args_, off::zNear);
        depthTolerance_ = field(f64, args_, off::depthTolerance);
        llvm::Value* channelBase = field(bytePtr, args_, off::channelBase);
        channels_ = field(bytePtr, args_, off::channels);
        rowTables_ = field(bytePtr, args_, off::rowTables);
        for (std::size_t s = 0; s < f_.samples.size(); ++s)
            siteBase_.push_back(element(i64, channelBase, b.getInt64(static_cast<int64_t>(s))));

        // Uniforms: pointer and element count; none given -> the zeros array, one element.
        llvm::Value* uniforms = field(bytePtr, args_, off::uniforms);
        llvm::Value* lengths = field(bytePtr, args_, off::uniformLength);
        std::size_t numUniforms = 0;
        for (const ir::Inst& I : f_.insts)
            if (I.op == Op::Uniform) numUniforms = std::max(numUniforms, static_cast<std::size_t>(I.imm) + 1);
        for (std::size_t u = 0; u < numUniforms; ++u) {
            llvm::Value* len = element(i32, lengths, b.getInt64(static_cast<int64_t>(u)));
            llvm::Value* has = b.CreateICmpSGT(len, b.getInt32(0));
            uPtr_.push_back(b.CreateSelect(has, element(bytePtr, uniforms, b.getInt64(static_cast<int64_t>(u))), zeros()));
            uLen_.push_back(b.CreateSelect(has, len, b.getInt32(1)));
        }
    }

    // ---- instructions -------------------------------------------------------------------------

    Comps valueOf(ir::ValueId id) { return widen(vals_[id]); }
    Comps operand(const ir::Inst& I, std::size_t i) { return widen(vals_[I.operands[i]]); }
    Scalar kindOf(ir::ValueId id) const { return f_[id].type.scalar; }

    Comps emit(const ir::Inst& I) {
        const int n = I.type.components();
        const Scalar k = I.type.scalar;
        Comps r(static_cast<std::size_t>(n));
        switch (I.op) {
        case Op::Const:
            for (int i = 0; i < n; ++i) r[i] = constant(k, f_.constants[static_cast<std::size_t>(I.imm + i)]);
            return r;
        case Op::Builtin:
            switch (static_cast<BuiltinVar>(I.imm)) {
            case BuiltinVar::X: return {lanes_ ? xv_ : x_};
            case BuiltinVar::Y: return {y_};
            case BuiltinVar::Frame: return {frame_};
            case BuiltinVar::Width: return {width_};
            case BuiltinVar::Height: return {height_};
            case BuiltinVar::FormatWidth: return {formatWidth_};
            case BuiltinVar::FormatHeight: return {formatHeight_};
            }
            return {x_};
        case Op::Uniform: return uniform(I);
        case Op::Sample: return sample(I);
        case Op::Neg:
            for (int i = 0; i < n; ++i)
                r[i] = isReal(k) ? b.CreateFNeg(operand(I, 0)[i]) : b.CreateSub(ci(0), operand(I, 0)[i]);
            return r;
        case Op::Not: {
            llvm::Value* v = operand(I, 0)[0];
            return {b.CreateXor(v, llvm::ConstantInt::getTrue(v->getType()))};
        }
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
            for (int i = 0; i < n; ++i) r[i] = arith(I.op, k, operand(I, 0)[i], operand(I, 1)[i]);
            return r;
        case Op::Eq:
        case Op::Ne:
        case Op::Lt:
        case Op::Le:
        case Op::Gt:
        case Op::Ge: return {compare(I.op, kindOf(I.operands[0]), operand(I, 0)[0], operand(I, 1)[0])};
        case Op::Select:
            for (int i = 0; i < n; ++i) r[i] = b.CreateSelect(operand(I, 0)[0], operand(I, 1)[i], operand(I, 2)[i]);
            return r;
        case Op::Convert: {
            const Comps& s = operand(I, 0);
            const Scalar from = kindOf(I.operands[0]);
            if (s.size() == 1 && n > 1) {
                llvm::Value* c = convert(s[0], from, k);
                return Comps(static_cast<std::size_t>(n), c);
            }
            for (int i = 0; i < n; ++i) r[i] = convert(s[i], from, k);
            return r;
        }
        case Op::Construct:
            r.clear();
            for (ir::ValueId o : I.operands) {
                const Comps v = valueOf(o);
                r.insert(r.end(), v.begin(), v.end());
            }
            return r;
        case Op::Extract:
            for (int i = 0; i < ir::swizzleCount(I.imm); ++i) r[i] = operand(I, 0)[ir::swizzleIndex(I.imm, i)];
            return r;
        case Op::Insert:
            r = operand(I, 0);
            r[I.imm] = operand(I, 1)[0];
            return r;
        case Op::MatVec:
        case Op::VecMat:
        case Op::MatMat: return matrix(I);
        case Op::Call: return call(I);
        case Op::Splat:
            splat(I);
            return {};
        case Op::Reduce:
            reduce(I);
            return {};
        case Op::Load:
        case Op::Store: {
            // One stack array per component, in the entry block (SROA keeps constant indices in
            // registers); the index clamps as the interpreter's.
            const ir::LocalArray& a = f_.arrays[static_cast<std::size_t>(I.imm)];
            std::vector<llvm::AllocaInst*>& mem = arrayMem(I.imm);
            if (lanes_) return vectorArray(I, a, mem);
            llvm::Value* i = operand(I, 0)[0];
            i = b.CreateSelect(b.CreateICmpSLT(i, b.getInt32(0)), b.getInt32(0), i);
            i = b.CreateSelect(b.CreateICmpSGT(i, b.getInt32(a.length - 1)), b.getInt32(a.length - 1), i);
            llvm::Value* i64v = b.CreateZExt(i, i64);
            llvm::Type* t = scalarType(a.type.scalar);
            llvm::Type* arr = llvm::ArrayType::get(t, static_cast<std::uint64_t>(a.length));
            if (I.op == Op::Store) {
                const Comps& v = operand(I, 1);
                for (std::size_t c = 0; c < mem.size(); ++c) b.CreateStore(v[c], b.CreateInBoundsGEP(arr, mem[c], {b.getInt64(0), i64v}));
                return {};
            }
            for (std::size_t c = 0; c < mem.size(); ++c) r[c] = b.CreateLoad(t, b.CreateInBoundsGEP(arr, mem[c], {b.getInt64(0), i64v}));
            return r;
        }
        case Op::Phi:
        case Op::Br:
        case Op::CondBr:
        case Op::Ret: break;
        }
        throw std::logic_error("JIT: unexpected instruction");
    }

    // core::addReal / addInt (measure_slot.h), the same operations in the same order.
    void reduce(const ir::Inst& I) {
        const auto how = static_cast<core::Reduction>(I.imm & 3);
        llvm::Value* slot = at(measure_, std::int64_t(I.imm >> 2) * std::int64_t(sizeof(core::MeasureSlot)));
        const Scalar k = kindOf(I.operands[0]);
        llvm::Value* v = operand(I, 0)[0];
        auto place = [&](std::size_t offset, llvm::Type* t) { return b.CreateBitCast(at(slot, std::int64_t(offset)), ptrTo(t)); };
        llvm::Value* countAt = place(offsetof(core::MeasureSlot, count), i64);
        llvm::Value* count = b.CreateLoad(i64, countAt);
        llvm::Value* first = b.CreateICmpEQ(count, b.getInt64(0));
        llvm::Value* counts = b.getInt64(1);
        if (k == Scalar::Int) {
            v = b.CreateSExt(v, i64);
            llvm::Value* p = place(offsetof(core::MeasureSlot, integer), i64);
            llvm::Value* cur = b.CreateLoad(i64, p);
            if (how == core::Reduction::Sum) {
                b.CreateStore(b.CreateAdd(cur, v), p);
            } else {
                llvm::Value* better = how == core::Reduction::Min ? b.CreateICmpSLT(v, cur) : b.CreateICmpSGT(v, cur);
                b.CreateStore(b.CreateSelect(b.CreateOr(first, better), v, cur), p);
            }
        } else {
            if (k == Scalar::Float) v = b.CreateFPExt(v, f64);
            llvm::Value* p = place(offsetof(core::MeasureSlot, real), f64);
            llvm::Value* cur = b.CreateLoad(f64, p);
            if (how == core::Reduction::Sum) {
                b.CreateStore(b.CreateFAdd(cur, v), p);
            } else {  // NaN doesn't count
                llvm::Value* number = b.CreateFCmpORD(v, v);
                llvm::Value* better = how == core::Reduction::Min ? b.CreateFCmpOLT(v, cur) : b.CreateFCmpOGT(v, cur);
                b.CreateStore(b.CreateSelect(b.CreateAnd(number, b.CreateOr(first, better)), v, cur), p);
                counts = b.CreateZExt(number, i64);
            }
        }
        b.CreateStore(b.CreateAdd(count, counts), countAt);
    }

    llvm::Value* constant(Scalar k, double value) {
        switch (k) {
        case Scalar::Bool: return llvm::ConstantInt::get(vt(i1), value != 0 ? 1 : 0);
        case Scalar::Int: return ci(static_cast<int32_t>(value));
        case Scalar::Float: return llvm::ConstantFP::get(vt(f32), static_cast<double>(static_cast<float>(value)));
        default: return llvm::ConstantFP::get(vt(f64), value);
        }
    }

    // Integer arithmetic wraps; division and modulo by 0 give 0, INT_MIN / -1 wraps, x % -1 is 0
    // (interpreter: wrapAdd/safeDiv/safeMod).
    llvm::Value* arith(Op op, Scalar k, llvm::Value* a, llvm::Value* c) {
        if (isReal(k)) {
            switch (op) {
            case Op::Add: return b.CreateFAdd(a, c);
            case Op::Sub: return b.CreateFSub(a, c);
            case Op::Mul: return b.CreateFMul(a, c);
            default: return b.CreateFDiv(a, c);
            }
        }
        switch (op) {
        case Op::Add: return b.CreateAdd(a, c);
        case Op::Sub: return b.CreateSub(a, c);
        case Op::Mul: return b.CreateMul(a, c);
        default: break;
        }
        llvm::Value* zero = ci(0);
        llvm::Value* isZero = b.CreateICmpEQ(c, zero);
        llvm::Value* isMinusOne = b.CreateICmpEQ(c, ci(-1));
        llvm::Value* safe = b.CreateSelect(b.CreateOr(isZero, isMinusOne), ci(1), c);
        if (op == Op::Div) {
            llvm::Value* q = b.CreateSDiv(a, safe);
            return b.CreateSelect(isZero, zero, b.CreateSelect(isMinusOne, b.CreateSub(zero, a), q));
        }
        return b.CreateSelect(b.CreateOr(isZero, isMinusOne), zero, b.CreateSRem(a, safe));
    }

    // C++ comparison semantics: ordered, except != (true when either side is NaN).
    llvm::Value* compare(Op op, Scalar k, llvm::Value* a, llvm::Value* c) {
        if (isReal(k)) {
            switch (op) {
            case Op::Eq: return b.CreateFCmpOEQ(a, c);
            case Op::Ne: return b.CreateFCmpUNE(a, c);
            case Op::Lt: return b.CreateFCmpOLT(a, c);
            case Op::Le: return b.CreateFCmpOLE(a, c);
            case Op::Gt: return b.CreateFCmpOGT(a, c);
            default: return b.CreateFCmpOGE(a, c);
            }
        }
        switch (op) {
        case Op::Eq: return b.CreateICmpEQ(a, c);
        case Op::Ne: return b.CreateICmpNE(a, c);
        case Op::Lt: return b.CreateICmpSLT(a, c);
        case Op::Le: return b.CreateICmpSLE(a, c);
        case Op::Gt: return b.CreateICmpSGT(a, c);
        default: return b.CreateICmpSGE(a, c);
        }
    }
    llvm::Value* less(Scalar k, llvm::Value* a, llvm::Value* c) { return compare(Op::Lt, k, a, c); }
    // A constant of component kind k (int or real).
    llvm::Value* num(Scalar k, int v) {
        if (isReal(k)) return llvm::ConstantFP::get(scalarType(k), static_cast<double>(v));
        return ci(v);
    }

    // interpreter: convertComponent
    llvm::Value* convert(llvm::Value* s, Scalar from, Scalar to) {
        if (from == to) return s;
        switch (to) {
        case Scalar::Bool:
            return isReal(from) ? b.CreateFCmpUNE(s, llvm::ConstantFP::get(s->getType(), 0.0))
                                : b.CreateICmpNE(s, llvm::ConstantInt::get(s->getType(), 0));
        case Scalar::Int:
            if (from == Scalar::Bool) return b.CreateZExt(s, shaped(i32, s));
            // Saturating, NaN -> 0: llvm.fptosi.sat is defined exactly like the interpreter's toInt.
            return b.CreateCall(intrinsic(&M, llvm::Intrinsic::fptosi_sat, {shaped(i32, s), s->getType()}), {s});
        case Scalar::Float:
        case Scalar::Double: {
            llvm::Type* t = shaped(to == Scalar::Float ? f32 : f64, s);
            if (from == Scalar::Bool) return b.CreateUIToFP(s, t);
            if (from == Scalar::Int) return b.CreateSIToFP(s, t);
            return to == Scalar::Double ? b.CreateFPExt(s, t) : b.CreateFPTrunc(s, t);
        }
        default: return s;
        }
    }

    // Row-major N x N products (N = 3 or 4), each sum left to right, as the interpreter.
    Comps matrix(const ir::Inst& I) {
        const Comps& a = operand(I, 0);
        const Comps& c = operand(I, 1);
        const int n = I.op == Op::MatMat ? (I.type.components() == 16 ? 4 : 3) : I.type.components();
        auto sum = [&](auto term) {
            llvm::Value* s = term(0);
            for (int k = 1; k < n; ++k) s = b.CreateFAdd(s, term(k));
            return s;
        };
        Comps r;
        if (I.op == Op::MatVec) {
            for (int row = 0; row < n; ++row) r.push_back(sum([&](int k) { return b.CreateFMul(a[row * n + k], c[k]); }));
        } else if (I.op == Op::VecMat) {
            for (int col = 0; col < n; ++col) r.push_back(sum([&](int k) { return b.CreateFMul(a[k], c[k * n + col]); }));
        } else {
            for (int row = 0; row < n; ++row)
                for (int col = 0; col < n; ++col) r.push_back(sum([&](int k) { return b.CreateFMul(a[row * n + k], c[k * n + col]); }));
        }
        return r;
    }

    // A host function (hostSymbols(): matrix, path and colour helpers), called by name: the
    // engine defines the names as absolute symbols, so objects hold no addresses and can be
    // cached on disk (2026-12-09; they were inttoptr constants).
    llvm::Value* hostFn(const char* name, llvm::FunctionType* ty) {
        return M.getOrInsertFunction(name, ty).getCallee();
    }

    // inverse(): matrix.h's inverseF / inverseD, the matrix in a stack array.
    Comps inverse(const ir::Inst& I) {
        const bool dbl = I.type.scalar == Scalar::Double;
        llvm::Type* t = dbl ? f64 : f32;
        const Comps& m = operand(I, 0);
        auto* arr = llvm::ArrayType::get(t, 16);
        llvm::IRBuilder<> entry(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
        llvm::Value* buf = entry.CreateAlloca(arr);
        for (std::size_t k = 0; k < m.size(); ++k) b.CreateStore(m[k], b.CreateConstInBoundsGEP2_32(arr, buf, 0, unsigned(k)));
        auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), {ptrTo(t), i32}, false);
        llvm::Value* callee = hostFn(dbl ? "tc_host_inverseD" : "tc_host_inverseF", fnTy);
        b.CreateCall(fnTy, callee, {b.CreateConstInBoundsGEP2_32(arr, buf, 0, 0), b.getInt32(m.size() == 16 ? 4 : 3)});
        Comps r(m.size());
        for (std::size_t k = 0; k < m.size(); ++k) r[k] = b.CreateLoad(t, b.CreateConstInBoundsGEP2_32(arr, buf, 0, unsigned(k)));
        return r;
    }

    // ---- own math (2026-12-08): own_math.cpp's operations, in the same order ------------------
    // Values are double scalars or vectors (the lanes), floats on the way in and out.
    llvm::Value* K(double c, llvm::Value* like) { return llvm::ConstantFP::get(shaped(f64, like), c); }
    llvm::Value* flo(llvm::Value* v) { return b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, v); }
    llvm::Value* signBit(llvm::Value* d) { return b.CreateICmpSLT(b.CreateBitCast(d, shaped(i64, d)), llvm::ConstantInt::get(shaped(i64, d), 0)); }
    std::pair<llvm::Value*, llvm::Value*> reduceIR(llvm::Value* d) {
        using namespace own;
        llvm::Value* n = flo(b.CreateFAdd(b.CreateFMul(d, K(kInvPio2, d)), K(0.5, d)));
        llvm::Value* r = b.CreateFSub(b.CreateFSub(b.CreateFSub(d, b.CreateFMul(n, K(kPio2_1, d))), b.CreateFMul(n, K(kPio2_2, d))),
                                      b.CreateFMul(n, K(kPio2_3, d)));
        llvm::Value* q = b.CreateFSub(n, b.CreateFMul(K(4.0, d), flo(b.CreateFMul(n, K(0.25, d)))));
        return {r, q};
    }
    // c[i] + z * (c[i + 1] + z * (...)): Horner over coefficients first..last (step).
    llvm::Value* horner(llvm::Value* z, const double* c, int first, int last, int step) {
        llvm::Value* acc = K(c[last], z);
        for (int i = last - step; i >= first; i -= step) acc = b.CreateFAdd(K(c[i], z), b.CreateFMul(z, acc));
        return acc;
    }
    llvm::Value* sinPolyIR(llvm::Value* r) {
        using namespace own;
        llvm::Value* z = b.CreateFMul(r, r);
        llvm::Value* v = b.CreateFMul(z, r);
        llvm::Value* p = horner(z, kS, 1, 5, 1);
        return b.CreateFAdd(r, b.CreateFMul(v, b.CreateFAdd(K(kS[0], r), b.CreateFMul(z, p))));
    }
    llvm::Value* cosPolyIR(llvm::Value* r) {
        using namespace own;
        llvm::Value* z = b.CreateFMul(r, r);
        llvm::Value* p = b.CreateFMul(z, horner(z, kC, 0, 5, 1));
        return b.CreateFAdd(b.CreateFSub(K(1.0, r), b.CreateFMul(K(0.5, r), z)), b.CreateFMul(z, p));
    }
    // own math's tables as constant globals; element idx (an i64 scalar or vector: a gather).
    std::map<const double*, llvm::GlobalVariable*> ownTables_;
    llvm::Value* tableAt(const double* table, std::size_t n, llvm::Value* idx) {
        llvm::GlobalVariable*& g = ownTables_[table];
        if (!g) {
            llvm::Constant* init = llvm::ConstantDataArray::get(C, llvm::ArrayRef<double>(table, n));
            g = new llvm::GlobalVariable(M, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, "own.table");
        }
        llvm::Value* base = b.CreateBitCast(g, ptrTo(f64));
        llvm::Value* ptr = b.CreateInBoundsGEP(f64, base, idx);
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(idx->getType())) {
            llvm::Value* all = llvm::Constant::getAllOnesValue(llvm::FixedVectorType::get(i1, vt->getNumElements()));
            return b.CreateMaskedGather(llvm::FixedVectorType::get(f64, vt->getNumElements()), ptr, llvm::Align(8), all);
        }
        return load(f64, ptr);
    }
    llvm::Value* exp2CoreIR(llvm::Value* t) {
        using namespace own;
        llvm::Type* it = shaped(i64, t);
        auto I64 = [&](std::int64_t v) { return llvm::ConstantInt::get(it, static_cast<std::uint64_t>(v)); };
        t = b.CreateSelect(b.CreateFCmpOEQ(t, t), t, K(0.0, t));
        t = b.CreateSelect(b.CreateFCmpOLT(t, K(kExp2Lo, t)), K(kExp2Lo, t), t);
        t = b.CreateSelect(b.CreateFCmpOLT(K(kExp2Hi, t), t), K(kExp2Hi, t), t);
        llvm::Value* kd = flo(b.CreateFAdd(b.CreateFMul(t, K(32.0, t)), K(0.5, t)));
        llvm::Value* r = b.CreateFSub(t, b.CreateFMul(kd, K(0.03125, t)));
        llvm::Value* ki = b.CreateFPToSI(kd, it);
        llvm::Value* j = b.CreateAnd(ki, I64(31));
        llvm::Value* e = b.CreateAShr(ki, I64(5));
        llvm::Value* tj = b.CreateBitCast(tableAt(kExp2T, 32, j), it);
        llvm::Value* sv = b.CreateBitCast(b.CreateAdd(tj, b.CreateShl(e, I64(52))), t->getType());
        llvm::Value* p = b.CreateFMul(r, horner(r, kExp2C, 0, 3, 1));
        return b.CreateFAdd(sv, b.CreateFMul(sv, p));
    }
    llvm::Value* logCoreIR(llvm::Value* d) {
        using namespace own;
        llvm::Type* it = shaped(i64, d);
        auto I64 = [&](std::uint64_t v) { return llvm::ConstantInt::get(it, v); };
        llvm::Value* bits = b.CreateBitCast(d, it);
        llvm::Value* k = b.CreateSIToFP(b.CreateSub(b.CreateLShr(bits, I64(52)), I64(1023)), d->getType());
        llvm::Value* m = b.CreateBitCast(b.CreateOr(b.CreateAnd(bits, I64(0x000FFFFFFFFFFFFFull)), I64(0x3FF0000000000000ull)), d->getType());
        llvm::Value* big = b.CreateFCmpOGE(m, K(1.5, d));
        m = b.CreateSelect(big, b.CreateFMul(m, K(0.5, d)), m);
        k = b.CreateSelect(big, b.CreateFAdd(k, K(1.0, d)), k);
        llvm::Value* i = b.CreateFPToSI(flo(b.CreateFAdd(b.CreateFMul(b.CreateFSub(m, K(0.75, d)), K(128.0, d)), K(0.5, d))), it);
        llvm::Value* r = b.CreateFSub(b.CreateFMul(m, tableAt(kLogInvC, 97, i)), K(1.0, d));
        llvm::Value* poly = b.CreateFAdd(K(-0.5, d), b.CreateFMul(r, b.CreateFAdd(K(kThird, d), b.CreateFMul(r, b.CreateFAdd(K(-0.25, d), b.CreateFMul(r, K(0.2, d)))))));
        llvm::Value* p = b.CreateFAdd(r, b.CreateFMul(b.CreateFMul(r, r), poly));
        llvm::Value* res = b.CreateFAdd(b.CreateFAdd(b.CreateFMul(k, K(kLn2, d)), tableAt(kLogC, 97, i)), p);
        const double inf = std::numeric_limits<double>::infinity();
        res = b.CreateSelect(b.CreateFCmpOEQ(d, K(inf, d)), K(inf, d), res);
        return b.CreateSelect(b.CreateFCmpOEQ(d, K(0.0, d)), K(-inf, d), res);
    }
    llvm::Value* atanDIR(llvm::Value* t) {
        using namespace own;
        llvm::Value* c0 = b.CreateFCmpOLT(t, K(0.4375, t));
        llvm::Value* c1 = b.CreateFCmpOLT(t, K(0.6875, t));
        llvm::Value* c2 = b.CreateFCmpOLT(t, K(1.1875, t));
        llvm::Value* c3 = b.CreateFCmpOLT(t, K(2.4375, t));
        auto pick = [&](llvm::Value* v0, llvm::Value* v1, llvm::Value* v2, llvm::Value* v3, llvm::Value* v4) {
            return b.CreateSelect(c0, v0, b.CreateSelect(c1, v1, b.CreateSelect(c2, v2, b.CreateSelect(c3, v3, v4))));
        };
        llvm::Value* num = pick(t, b.CreateFSub(b.CreateFMul(K(2.0, t), t), K(1.0, t)), b.CreateFSub(t, K(1.0, t)), b.CreateFSub(t, K(1.5, t)), K(-1.0, t));
        llvm::Value* den = pick(K(1.0, t), b.CreateFAdd(K(2.0, t), t), b.CreateFAdd(t, K(1.0, t)), b.CreateFAdd(K(1.0, t), b.CreateFMul(K(1.5, t), t)), t);
        llvm::Value* hi = pick(K(0.0, t), K(kAtanHi[0], t), K(kAtanHi[1], t), K(kAtanHi[2], t), K(kAtanHi[3], t));
        llvm::Value* lo = pick(K(0.0, t), K(kAtanLo[0], t), K(kAtanLo[1], t), K(kAtanLo[2], t), K(kAtanLo[3], t));
        llvm::Value* u = b.CreateFDiv(num, den);
        llvm::Value* z = b.CreateFMul(u, u);
        llvm::Value* w = b.CreateFMul(z, z);
        llvm::Value* s1 = b.CreateFMul(z, horner(w, kAT, 0, 10, 2));
        llvm::Value* s2 = b.CreateFMul(w, horner(w, kAT, 1, 9, 2));
        llvm::Value* us = b.CreateFMul(u, b.CreateFAdd(s1, s2));
        return b.CreateSelect(c0, b.CreateFSub(u, us), b.CreateFSub(hi, b.CreateFSub(b.CreateFSub(us, lo), u)));
    }
    // ---- own double math (own_math.cpp's doubles, operation for operation) ----
    using Pair = std::pair<llvm::Value*, llvm::Value*>;
    Pair twoSumIR(llvm::Value* a, llvm::Value* c) {
        llvm::Value* s = b.CreateFAdd(a, c);
        llvm::Value* bb = b.CreateFSub(s, a);
        return {s, b.CreateFAdd(b.CreateFSub(a, b.CreateFSub(s, bb)), b.CreateFSub(c, bb))};
    }
    Pair fastTwoSumIR(llvm::Value* a, llvm::Value* c) {
        llvm::Value* s = b.CreateFAdd(a, c);
        return {s, b.CreateFSub(c, b.CreateFSub(s, a))};
    }
    llvm::Value* fmaIR(llvm::Value* a, llvm::Value* c, llvm::Value* d) {
        return b.CreateCall(intrinsic(&M, llvm::Intrinsic::fma, {a->getType()}), {a, c, d});
    }
    llvm::Value* pow2iIR(llvm::Value* n) {  // n: i64 (or lanes) in [-1022, 1023]
        llvm::Type* it = n->getType();
        return b.CreateBitCast(b.CreateShl(b.CreateAdd(n, llvm::ConstantInt::get(it, 1023)), llvm::ConstantInt::get(it, 52)), shaped(f64, n));
    }
    struct ReducedDIR {
        llvm::Value *y0, *y1, *q;
    };
    ReducedDIR reduceDIR(llvm::Value* d) {
        using namespace own;
        llvm::Value* n = flo(b.CreateFAdd(b.CreateFMul(d, K(kInvPio2, d)), K(0.5, d)));
        llvm::Value* a = b.CreateFSub(d, b.CreateFMul(n, K(kDPio2_1, d)));
        Pair s1 = twoSumIR(a, b.CreateFNeg(b.CreateFMul(n, K(kDPio2_2, d))));
        Pair s2 = twoSumIR(s1.first, b.CreateFNeg(b.CreateFMul(n, K(kDPio2_3, d))));
        llvm::Value* lo = b.CreateFSub(b.CreateFAdd(s1.second, s2.second), b.CreateFMul(n, K(kDPio2_3t, d)));
        Pair y = twoSumIR(s2.first, lo);
        llvm::Value* q = b.CreateFSub(n, b.CreateFMul(K(4.0, d), flo(b.CreateFMul(n, K(0.25, d)))));
        llvm::Value* kept = b.CreateFCmpOLE(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, y.first), K(1.0, d));
        return {b.CreateSelect(kept, y.first, K(0.0, d)), b.CreateSelect(kept, y.second, K(0.0, d)), q};
    }
    Pair sinKDIR(llvm::Value* x, llvm::Value* y) {
        using namespace own;
        llvm::Value* z = b.CreateFMul(x, x);
        llvm::Value* v = b.CreateFMul(z, x);
        llvm::Value* r = horner(z, kS, 1, 5, 1);
        llvm::Value* inner = b.CreateFSub(b.CreateFMul(z, b.CreateFSub(b.CreateFMul(K(0.5, x), y), b.CreateFMul(v, r))), y);
        return fastTwoSumIR(x, b.CreateFNeg(b.CreateFSub(inner, b.CreateFMul(v, K(kS[0], x)))));
    }
    Pair cosKDIR(llvm::Value* x, llvm::Value* y) {
        using namespace own;
        llvm::Value* z = b.CreateFMul(x, x);
        llvm::Value* r = b.CreateFMul(z, horner(z, kC, 0, 5, 1));
        llvm::Value* hz = b.CreateFMul(K(0.5, x), z);
        llvm::Value* w = b.CreateFSub(K(1.0, x), hz);
        llvm::Value* rest = b.CreateFAdd(b.CreateFSub(b.CreateFSub(K(1.0, x), w), hz), b.CreateFSub(b.CreateFMul(z, r), b.CreateFMul(x, y)));
        return fastTwoSumIR(w, rest);
    }
    Pair atanDDIR(llvm::Value* t, llvm::Value* tl) {
        using namespace own;
        const double inf = std::numeric_limits<double>::infinity();
        llvm::Value* c0 = b.CreateFCmpOLT(t, K(0.4375, t));
        llvm::Value* c1 = b.CreateFCmpOLT(t, K(0.6875, t));
        llvm::Value* c2 = b.CreateFCmpOLT(t, K(1.1875, t));
        llvm::Value* c3 = b.CreateFCmpOLT(t, K(2.4375, t));
        auto pick = [&](llvm::Value* v0, llvm::Value* v1, llvm::Value* v2, llvm::Value* v3, llvm::Value* v4) {
            return b.CreateSelect(c0, v0, b.CreateSelect(c1, v1, b.CreateSelect(c2, v2, b.CreateSelect(c3, v3, v4))));
        };
        llvm::Value* num = pick(t, b.CreateFSub(b.CreateFMul(K(2.0, t), t), K(1.0, t)), b.CreateFSub(t, K(1.0, t)), b.CreateFSub(t, K(1.5, t)), K(-1.0, t));
        llvm::Value* den = pick(K(1.0, t), b.CreateFAdd(K(2.0, t), t), b.CreateFAdd(t, K(1.0, t)), b.CreateFAdd(K(1.0, t), b.CreateFMul(K(1.5, t), t)), t);
        llvm::Value* hi = pick(K(0.0, t), K(kAtanHi[0], t), K(kAtanHi[1], t), K(kAtanHi[2], t), K(kAtanHi[3], t));
        llvm::Value* lo = pick(K(0.0, t), K(kAtanLo[0], t), K(kAtanLo[1], t), K(kAtanLo[2], t), K(kAtanLo[3], t));
        llvm::Value* u = b.CreateFDiv(num, den);
        llvm::Value* z = b.CreateFMul(u, u);
        llvm::Value* w = b.CreateFMul(z, z);
        llvm::Value* s1 = b.CreateFMul(z, horner(w, kAT, 0, 10, 2));
        llvm::Value* s2 = b.CreateFMul(w, horner(w, kAT, 1, 9, 2));
        llvm::Value* us = b.CreateFMul(u, b.CreateFAdd(s1, s2));
        llvm::Value* finite = b.CreateFCmpOLT(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, tl), K(inf, t));
        llvm::Value* c = b.CreateFDiv(b.CreateSelect(finite, tl, K(0.0, t)), b.CreateFAdd(K(1.0, t), b.CreateFMul(t, t)));
        Pair a = twoSumIR(hi, u);
        return fastTwoSumIR(a.first, b.CreateFAdd(b.CreateFSub(b.CreateFAdd(a.second, lo), us), c));
    }
    Pair logDDIR(llvm::Value* d) {
        using namespace own;
        llvm::Type* it = shaped(i64, d);
        auto I64 = [&](std::uint64_t v) { return llvm::ConstantInt::get(it, v); };
        llvm::Value* sub = b.CreateFCmpOLT(d, K(0x1p-1022, d));
        llvm::Value* d2 = b.CreateSelect(sub, b.CreateFMul(d, K(0x1p54, d)), d);
        llvm::Value* bits = b.CreateBitCast(d2, it);
        llvm::Value* k = b.CreateFAdd(b.CreateSIToFP(b.CreateSub(b.CreateLShr(bits, I64(52)), I64(1023)), d->getType()), b.CreateSelect(sub, K(-54.0, d), K(0.0, d)));
        llvm::Value* m = b.CreateBitCast(b.CreateOr(b.CreateAnd(bits, I64(0x000FFFFFFFFFFFFFull)), I64(0x3FF0000000000000ull)), d->getType());
        llvm::Value* big = b.CreateFCmpOGE(m, K(1.5, d));
        m = b.CreateSelect(big, b.CreateFMul(m, K(0.5, d)), m);
        k = b.CreateSelect(big, b.CreateFAdd(k, K(1.0, d)), k);
        llvm::Value* i = b.CreateFPToSI(flo(b.CreateFAdd(b.CreateFMul(b.CreateFSub(m, K(0.75, d)), K(128.0, d)), K(0.5, d))), it);
        llvm::Value* ic = tableAt(kDLogInvC, 97, i);
        llvm::Value* p = b.CreateFMul(m, ic);
        llvm::Value* e = fmaIR(m, ic, b.CreateFNeg(p));
        Pair r = twoSumIR(b.CreateFSub(p, K(1.0, d)), e);
        llvm::Value *rh = r.first, *rl = r.second;
        llvm::Value* r2h = b.CreateFMul(rh, rh);
        llvm::Value* r2l = b.CreateFAdd(fmaIR(rh, rh, b.CreateFNeg(r2h)), b.CreateFMul(b.CreateFMul(K(2.0, d), rh), rl));
        // kThird - rh * (0.25 - rh * (0.2 - rh * (1/6 - rh * (1/7 - rh * (0.125 - rh * (1/9 - rh * 0.1))))))
        const double co[8] = {kThird, 0.25, 0.2, 1.0 / 6.0, 1.0 / 7.0, 0.125, 1.0 / 9.0, 0.1};
        llvm::Value* poly = b.CreateFSub(K(co[6], d), b.CreateFMul(rh, K(co[7], d)));
        for (int c = 5; c >= 0; --c) poly = b.CreateFSub(K(co[c], d), b.CreateFMul(rh, poly));
        llvm::Value* q = b.CreateFMul(b.CreateFMul(rh, r2h), poly);
        Pair s1 = twoSumIR(b.CreateFMul(k, K(kDLn2Hi, d)), tableAt(kDLogCH, 97, i));
        Pair s2 = twoSumIR(s1.first, rh);
        Pair s3 = twoSumIR(s2.first, b.CreateFMul(K(-0.5, d), r2h));
        llvm::Value* lo = b.CreateFAdd(b.CreateFMul(k, K(kDLn2Lo, d)), tableAt(kDLogCL, 97, i));
        lo = b.CreateFAdd(lo, rl);
        lo = b.CreateFSub(lo, b.CreateFMul(K(0.5, d), r2l));
        lo = b.CreateFAdd(lo, q);
        lo = b.CreateFAdd(lo, b.CreateFAdd(b.CreateFAdd(s1.second, s2.second), s3.second));
        return fastTwoSumIR(s3.first, lo);
    }
    llvm::Value* expDDIR(llvm::Value* hi, llvm::Value* lo) {
        using namespace own;
        llvm::Type* it = shaped(i64, hi);
        hi = b.CreateSelect(b.CreateFCmpOEQ(hi, hi), hi, K(0.0, hi));  // NaN: anything defined (the callers' selects decide)
        llvm::Value* t = b.CreateSelect(b.CreateFCmpOLT(hi, K(kDExpLo, hi)), K(kDExpLo, hi), hi);
        t = b.CreateSelect(b.CreateFCmpOLT(K(kDExpHi, hi), t), K(kDExpHi, hi), t);
        llvm::Value* l = b.CreateSelect(b.CreateFCmpOEQ(t, hi), lo, K(0.0, hi));
        llvm::Value* kd = flo(b.CreateFAdd(b.CreateFMul(t, K(kDInvLn2_32, hi)), K(0.5, hi)));
        llvm::Value* rh = b.CreateFSub(t, b.CreateFMul(kd, K(kDLn2_32Hi, hi)));
        llvm::Value* rl = b.CreateFSub(l, b.CreateFMul(kd, K(kDLn2_32Lo, hi)));
        llvm::Value* k = b.CreateFPToSI(kd, it);
        llvm::Value* j = b.CreateAnd(k, llvm::ConstantInt::get(it, 31));
        llvm::Value* e = b.CreateAShr(k, llvm::ConstantInt::get(it, 5));
        Pair r = twoSumIR(rh, rl);
        const double co[6] = {0.5, 1.0 / 6.0, 1.0 / 24.0, 1.0 / 120.0, 1.0 / 720.0, 1.0 / 5040.0};
        llvm::Value* poly = horner(r.first, co, 0, 5, 1);
        llvm::Value* p = b.CreateFAdd(r.first, b.CreateFAdd(r.second, b.CreateFMul(b.CreateFMul(r.first, r.first), poly)));
        llvm::Value* th = tableAt(kDExpTH, 32, j);
        llvm::Value* v = b.CreateFAdd(th, b.CreateFAdd(tableAt(kDExpTL, 32, j), b.CreateFMul(th, p)));
        llvm::Value* e1 = b.CreateAShr(e, llvm::ConstantInt::get(it, 1));
        return b.CreateFMul(b.CreateFMul(v, pow2iIR(e1)), pow2iIR(b.CreateSub(e, e1)));
    }
    llvm::Value* ownMathBodyD(BuiltinFn fn, llvm::Value* x, llvm::Value* y) {
        using namespace own;
        const double inf = std::numeric_limits<double>::infinity();
        llvm::Value* nan = llvm::ConstantFP::getNaN(x->getType());
        auto isNaN = [&](llvm::Value* v) { return b.CreateFCmpUNO(v, v); };
        llvm::Value* isInf = b.CreateOr(b.CreateFCmpOEQ(x, K(inf, x)), b.CreateFCmpOEQ(x, K(-inf, x)));
        switch (fn) {
        case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: {
            ReducedDIR r = reduceDIR(x);
            llvm::Value* odd = b.CreateOr(b.CreateFCmpOEQ(r.q, K(1.0, x)), b.CreateFCmpOEQ(r.q, K(3.0, x)));
            llvm::Value* v;
            if (fn == BuiltinFn::Tan) {
                Pair s = sinKDIR(r.y0, r.y1), c = cosKDIR(r.y0, r.y1);
                llvm::Value* nh = b.CreateSelect(odd, c.first, s.first);
                llvm::Value* nl = b.CreateSelect(odd, c.second, s.second);
                llvm::Value* dh = b.CreateSelect(odd, b.CreateFNeg(s.first), c.first);
                llvm::Value* dl = b.CreateSelect(odd, b.CreateFNeg(s.second), c.second);
                llvm::Value* t = b.CreateFDiv(nh, dh);
                llvm::Value* rem = b.CreateFSub(b.CreateFAdd(fmaIR(b.CreateFNeg(t), dh, nh), nl), b.CreateFMul(t, dl));
                v = b.CreateFAdd(t, b.CreateFDiv(rem, dh));
            } else {
                const bool cosFirst = fn == BuiltinFn::Cos;  // cos: the cos kernel on even quadrants
                llvm::Value* useCos = cosFirst ? b.CreateNot(odd) : odd;
                llvm::Value* p;
                if (!x->getType()->isVectorTy()) {  // one kernel, by a branch
                    llvm::Function* F = b.GetInsertBlock()->getParent();
                    llvm::BasicBlock* bc = llvm::BasicBlock::Create(C, "cos", F);
                    llvm::BasicBlock* bs = llvm::BasicBlock::Create(C, "sin", F);
                    llvm::BasicBlock* join = llvm::BasicBlock::Create(C, "join", F);
                    b.CreateCondBr(useCos, bc, bs);
                    b.SetInsertPoint(bc);
                    llvm::Value* cv = cosKDIR(r.y0, r.y1).first;
                    llvm::BasicBlock* ec = b.GetInsertBlock();
                    b.CreateBr(join);
                    b.SetInsertPoint(bs);
                    llvm::Value* sv = sinKDIR(r.y0, r.y1).first;
                    llvm::BasicBlock* es = b.GetInsertBlock();
                    b.CreateBr(join);
                    b.SetInsertPoint(join);
                    llvm::PHINode* phi = b.CreatePHI(x->getType(), 2);
                    phi->addIncoming(cv, ec);
                    phi->addIncoming(sv, es);
                    p = phi;
                } else {
                    p = b.CreateSelect(useCos, cosKDIR(r.y0, r.y1).first, sinKDIR(r.y0, r.y1).first);
                }
                llvm::Value* neg = fn == BuiltinFn::Sin ? b.CreateFCmpOGE(r.q, K(2.0, x))
                                                        : b.CreateOr(b.CreateFCmpOEQ(r.q, K(1.0, x)), b.CreateFCmpOEQ(r.q, K(2.0, x)));
                v = clampUnitIR(b.CreateSelect(neg, b.CreateFNeg(p), p));
            }
            if (fn != BuiltinFn::Cos) v = b.CreateSelect(b.CreateFCmpOEQ(x, K(0.0, x)), x, v);  // keeps -0
            v = b.CreateSelect(isInf, nan, v);
            return b.CreateSelect(isNaN(x), x, v);
        }
        case BuiltinFn::Exp: return b.CreateSelect(isNaN(x), x, expDDIR(x, K(0.0, x)));
        case BuiltinFn::Log: {
            llvm::Value* v = logDDIR(x).first;
            v = b.CreateSelect(b.CreateFCmpOEQ(x, K(inf, x)), K(inf, x), v);
            v = b.CreateSelect(b.CreateFCmpOEQ(x, K(0.0, x)), K(-inf, x), v);
            v = b.CreateSelect(b.CreateFCmpOLT(x, K(0.0, x)), nan, v);
            return b.CreateSelect(isNaN(x), x, v);
        }
        case BuiltinFn::Pow: {
            llvm::Value* ax = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, x);
            llvm::Value* yInt = b.CreateFCmpOEQ(flo(y), y);
            llvm::Value* h = b.CreateFMul(y, K(0.5, x));
            llvm::Value* yOdd = b.CreateAnd(yInt, b.CreateFCmpUNE(flo(h), h));
            Pair l = logDDIR(ax);
            llvm::Value* zero = b.CreateFCmpOEQ(ax, K(0.0, x));
            llvm::Value* big = b.CreateFCmpOEQ(ax, K(inf, x));
            llvm::Value* lh = b.CreateSelect(zero, K(-inf, x), b.CreateSelect(big, K(inf, x), l.first));
            llvm::Value* ll = b.CreateSelect(b.CreateOr(zero, big), K(0.0, x), l.second);
            llvm::Value* th = b.CreateFMul(y, lh);
            llvm::Value* tl = b.CreateFAdd(fmaIR(y, lh, b.CreateFNeg(th)), b.CreateFMul(y, ll));
            llvm::Value* r = expDDIR(th, tl);
            llvm::Value* v = b.CreateSelect(b.CreateAnd(signBit(x), yOdd), b.CreateFNeg(r), r);
            llvm::Value* one = K(1.0, x);
            v = b.CreateSelect(b.CreateAnd(b.CreateAnd(b.CreateFCmpOLT(x, K(0.0, x)), b.CreateFCmpUNE(x, K(-inf, x))), b.CreateNot(yInt)), nan, v);
            v = b.CreateSelect(b.CreateAnd(b.CreateFCmpOEQ(ax, one), b.CreateOr(b.CreateFCmpOEQ(y, K(inf, x)), b.CreateFCmpOEQ(y, K(-inf, x)))), one, v);
            v = b.CreateSelect(isNaN(y), y, v);
            v = b.CreateSelect(isNaN(x), x, v);
            v = b.CreateSelect(b.CreateFCmpOEQ(x, one), one, v);
            return b.CreateSelect(b.CreateFCmpOEQ(y, K(0.0, x)), one, v);
        }
        case BuiltinFn::Atan2: {  // atan2(first, second): x is the first (the y coordinate), y the second
            llvm::Value* yc = x;
            llvm::Value* xc = y;
            llvm::Value* ay = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, yc);
            llvm::Value* ax = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, xc);
            llvm::Value* t = b.CreateFDiv(ay, ax);
            llvm::Value* tl = b.CreateFDiv(fmaIR(b.CreateFNeg(t), ax, ay), ax);
            Pair a = atanDDIR(t, tl);
            llvm::Value* ah = a.first;
            llvm::Value* al = a.second;
            llvm::Value* z = b.CreateFCmpOEQ(ay, K(0.0, x));
            ah = b.CreateSelect(z, K(0.0, x), ah);
            al = b.CreateSelect(z, K(0.0, x), al);
            llvm::Value* both = b.CreateAnd(b.CreateFCmpOEQ(ay, K(inf, x)), b.CreateFCmpOEQ(ax, K(inf, x)));
            ah = b.CreateSelect(both, K(kPio4, x), ah);
            al = b.CreateSelect(both, K(0.0, x), al);
            Pair d = twoSumIR(K(own::kPi, x), b.CreateFNeg(ah));
            llvm::Value* neg = signBit(xc);
            llvm::Value* dl = b.CreateFAdd(d.second, b.CreateFSub(K(kDPiLo, x), al));
            ah = b.CreateSelect(neg, d.first, ah);
            al = b.CreateSelect(neg, dl, al);
            llvm::Value* v = b.CreateFAdd(ah, al);
            v = b.CreateSelect(signBit(yc), b.CreateFNeg(v), v);
            v = b.CreateSelect(isNaN(yc), yc, v);
            return b.CreateSelect(isNaN(xc), xc, v);  // ownAtan2D returns a NaN x coordinate first
        }
        default: throw std::logic_error("JIT: not an own-math function");
        }
    }
    // A float or double built-in (y the second argument of pow / atan2).
    // Own math lives in a module of its own, compiled once per process (Engine::ensureOwnMath, disk
    // cached like kernels): kernels declare the function by name (ownMathSymbol) and call it. Each
    // kernel had compiled its own copies (internal, not inlined: inlined at every use a pow cost
    // ~25 ms of compile time each), 40-80 ms per kernel for double math.
    llvm::Value* ownMath(BuiltinFn fn, llvm::Value* x, llvm::Value* y) {
        llvm::Type* t = x->getType();
        const std::string name = ownMathSymbol(fn, t);
        llvm::Function* F = M.getFunction(name);
        if (!F) {
            std::vector<llvm::Type*> params(y ? 2 : 1, t);
            F = llvm::Function::Create(llvm::FunctionType::get(t, params, false), llvm::GlobalValue::ExternalLinkage, name, &M);
            ownMathAttributes(F);
        }
        return b.CreateCall(F, y ? std::vector<llvm::Value*>{x, y} : std::vector<llvm::Value*>{x});
    }
    static void ownMathAttributes(llvm::Function* F) {
        F->addFnAttr(llvm::Attribute::NoInline);
        F->addFnAttr(llvm::Attribute::NoUnwind);
        F->addFnAttr(llvm::Attribute::WillReturn);
        F->setOnlyReadsMemory();
    }

public:
    // "tc_own_<fn>_<f|d>[x8]": the function's symbol for a value type (scalar or lanes).
    static std::string ownMathSymbol(BuiltinFn fn, llvm::Type* t) {
        std::string s = "tc_own_" + std::to_string(static_cast<int>(fn)) + (t->getScalarType()->isDoubleTy() ? "_d" : "_f");
        if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(t)) s += "x" + std::to_string(v->getNumElements());
        return s;
    }
    // Shared function `name` (ownMathSymbol, or noiseShared's) of type `ty`, defined in this
    // module (as `as` when given: an internal copy of the kernel's). The Codegen was made for an
    // empty function: its kernel function is dropped.
    llvm::Function* defineShared(const std::string& name, llvm::FunctionType* ty, const std::string& as = "") {
        fn_->eraseFromParent();
        fn_ = nullptr;
        llvm::Function* F = llvm::Function::Create(ty, as.empty() ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage,
                                                   as.empty() ? name : as, &M);
        b.SetInsertPoint(llvm::BasicBlock::Create(C, "entry", F));
        if (name.rfind("tc_own_", 0) == 0) {
            ownMathAttributes(F);
            const int id = std::stoi(name.substr(7, name.find('_', 7) - 7));
            b.CreateRet(ownMathBody(static_cast<BuiltinFn>(id), F->getArg(0), F->arg_size() > 1 ? F->getArg(1) : nullptr));
            return F;
        }
        noiseAttributes(F);
        std::vector<llvm::Value*> q, seeds;
        for (llvm::Argument& a : F->args()) (a.getType()->isFPOrFPVectorTy() ? q : seeds).push_back(&a);
        llvm::Type* t = q[0]->getType();
        auto* v = llvm::dyn_cast<llvm::FixedVectorType>(t);
        lanes_ = v ? static_cast<int>(v->getNumElements()) : 0;  // ci() constants in t's shape
        std::vector<llvm::Value*> vs = noiseIR(t, q, seeds);
        if (vs.size() == 1) {
            b.CreateRet(vs[0]);
            return F;
        }
        llvm::Value* r = llvm::UndefValue::get(ty->getReturnType());
        for (unsigned k = 0; k < vs.size(); ++k) r = b.CreateInsertValue(r, vs[k], k);
        b.CreateRet(r);
        return F;
    }

private:
    llvm::Value* clampUnitIR(llvm::Value* v) {
        v = b.CreateSelect(b.CreateFCmpOLT(v, K(-1.0, v)), K(-1.0, v), v);
        return b.CreateSelect(b.CreateFCmpOLT(K(1.0, v), v), K(1.0, v), v);
    }
    llvm::Value* ownMathBody(BuiltinFn fn, llvm::Value* x, llvm::Value* y) {
        if (x->getType()->getScalarType()->isDoubleTy()) return ownMathBodyD(fn, x, y);
        using namespace own;
        const double inf = std::numeric_limits<double>::infinity();
        llvm::Value* nanF = llvm::ConstantFP::getNaN(x->getType());
        auto isNaN = [&](llvm::Value* v) { return b.CreateFCmpUNO(v, v); };
        llvm::Value* d = b.CreateFPExt(x, shaped(f64, x));
        auto toF = [&](llvm::Value* v) { return b.CreateFPTrunc(v, x->getType()); };
        switch (fn) {
        case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: {
            auto [r, q] = reduceIR(d);
            // sin(n pi/2 + r): quadrants 0..3 give s, c, -s, -c; cos: c, -s, -c, s.
            llvm::Value* odd = b.CreateOr(b.CreateFCmpOEQ(q, K(1.0, d)), b.CreateFCmpOEQ(q, K(3.0, d)));
            llvm::Value* hi = b.CreateFCmpOGE(q, K(2.0, d));
            auto pick = [&](bool cosFirst) -> llvm::Value* {  // cosFirst: c on even quadrants
                llvm::Value* useCos = cosFirst ? b.CreateNot(odd) : odd;
                if (!x->getType()->isVectorTy()) {  // one polynomial, by a branch
                    llvm::Function* F = b.GetInsertBlock()->getParent();
                    llvm::BasicBlock* bc = llvm::BasicBlock::Create(C, "cos", F);
                    llvm::BasicBlock* bs = llvm::BasicBlock::Create(C, "sin", F);
                    llvm::BasicBlock* join = llvm::BasicBlock::Create(C, "join", F);
                    b.CreateCondBr(useCos, bc, bs);
                    b.SetInsertPoint(bc);
                    llvm::Value* c = cosPolyIR(r);
                    llvm::BasicBlock* ec = b.GetInsertBlock();
                    b.CreateBr(join);
                    b.SetInsertPoint(bs);
                    llvm::Value* sv = sinPolyIR(r);
                    llvm::BasicBlock* es = b.GetInsertBlock();
                    b.CreateBr(join);
                    b.SetInsertPoint(join);
                    llvm::PHINode* phi = b.CreatePHI(d->getType(), 2);
                    phi->addIncoming(c, ec);
                    phi->addIncoming(sv, es);
                    return phi;
                }
                return b.CreateSelect(useCos, cosPolyIR(r), sinPolyIR(r));
            };
            llvm::Value* v;
            if (fn == BuiltinFn::Sin) {
                llvm::Value* p = pick(false);
                v = toF(clampUnitIR(b.CreateSelect(hi, b.CreateFNeg(p), p)));
            } else if (fn == BuiltinFn::Cos) {
                llvm::Value* p = pick(true);
                llvm::Value* neg = b.CreateOr(b.CreateFCmpOEQ(q, K(1.0, d)), b.CreateFCmpOEQ(q, K(2.0, d)));
                v = toF(clampUnitIR(b.CreateSelect(neg, b.CreateFNeg(p), p)));
            } else {
                llvm::Value* s = sinPolyIR(r);
                llvm::Value* c = cosPolyIR(r);
                llvm::Value* sv = b.CreateSelect(odd, c, s);
                llvm::Value* cv = b.CreateSelect(odd, b.CreateFNeg(s), c);
                v = toF(b.CreateFDiv(b.CreateSelect(hi, b.CreateFNeg(sv), sv), b.CreateSelect(hi, b.CreateFNeg(cv), cv)));
            }
            if (fn != BuiltinFn::Cos) v = b.CreateSelect(b.CreateFCmpOEQ(d, K(0.0, d)), x, v);  // keeps -0
            v = b.CreateSelect(b.CreateOr(b.CreateFCmpOEQ(d, K(inf, d)), b.CreateFCmpOEQ(d, K(-inf, d))), nanF, v);
            return b.CreateSelect(isNaN(x), x, v);
        }
        case BuiltinFn::Exp: return b.CreateSelect(isNaN(x), x, toF(exp2CoreIR(b.CreateFMul(d, K(kInvLn2d, d)))));
        case BuiltinFn::Log: {
            llvm::Value* v = toF(logCoreIR(d));
            v = b.CreateSelect(b.CreateFCmpOLT(x, llvm::ConstantFP::get(x->getType(), 0.0)), nanF, v);
            return b.CreateSelect(isNaN(x), x, v);
        }
        case BuiltinFn::Pow: {
            llvm::Value* yd = b.CreateFPExt(y, d->getType());
            llvm::Value* ax = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, d);
            llvm::Value* yInt = b.CreateFCmpOEQ(flo(yd), yd);
            llvm::Value* h = b.CreateFMul(yd, K(0.5, d));
            llvm::Value* yOdd = b.CreateAnd(yInt, b.CreateFCmpUNE(flo(h), h));
            llvm::Value* r = exp2CoreIR(b.CreateFMul(b.CreateFMul(yd, logCoreIR(ax)), K(kInvLn2d, d)));
            r = b.CreateSelect(b.CreateAnd(signBit(d), yOdd), b.CreateFNeg(r), r);
            llvm::Value* v = toF(r);
            llvm::Value* one = llvm::ConstantFP::get(x->getType(), 1.0);
            v = b.CreateSelect(b.CreateAnd(b.CreateAnd(b.CreateFCmpOLT(d, K(0.0, d)), b.CreateFCmpUNE(d, K(-inf, d))), b.CreateNot(yInt)), nanF, v);
            v = b.CreateSelect(b.CreateAnd(b.CreateFCmpOEQ(ax, K(1.0, d)), b.CreateOr(b.CreateFCmpOEQ(yd, K(inf, d)), b.CreateFCmpOEQ(yd, K(-inf, d)))), one, v);
            v = b.CreateSelect(isNaN(y), y, v);
            v = b.CreateSelect(isNaN(x), x, v);
            v = b.CreateSelect(b.CreateFCmpOEQ(d, K(1.0, d)), one, v);
            return b.CreateSelect(b.CreateFCmpOEQ(yd, K(0.0, d)), one, v);
        }
        case BuiltinFn::Atan2: {  // atan2(first, second): here x is the first (the y coordinate), y the second
            llvm::Value* yd = d;
            llvm::Value* xd = b.CreateFPExt(y, d->getType());
            llvm::Value* ay = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, yd);
            llvm::Value* ax = b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, xd);
            llvm::Value* a = atanDIR(b.CreateFDiv(ay, ax));
            a = b.CreateSelect(b.CreateFCmpOEQ(ay, K(0.0, d)), K(0.0, d), a);
            a = b.CreateSelect(b.CreateAnd(b.CreateFCmpOEQ(ay, K(inf, d)), b.CreateFCmpOEQ(ax, K(inf, d))), K(kPio4, d), a);
            a = b.CreateSelect(signBit(xd), b.CreateFSub(K(own::kPi, d), a), a);
            a = b.CreateSelect(signBit(yd), b.CreateFNeg(a), a);
            llvm::Value* v = b.CreateSelect(isNaN(x), x, toF(a));
            return b.CreateSelect(isNaN(y), y, v);  // ownAtan2F returns a NaN x coordinate first
        }
        default: throw std::logic_error("JIT: not an own-math function");
        }
    }

    // random(...): noise.h's hash, inline, in the same integer operations.
    llvm::Value* hashMixIR(llvm::Value* h, llvm::Value* word) {
        llvm::Value* x = b.CreateAdd(h, word);
        x = b.CreateXor(x, b.CreateLShr(x, 16));
        x = b.CreateMul(x, ci(static_cast<std::int32_t>(0x7FEB352Du)));
        x = b.CreateXor(x, b.CreateLShr(x, 15));
        x = b.CreateMul(x, ci(static_cast<std::int32_t>(0x846CA68Bu)));
        return b.CreateXor(x, b.CreateLShr(x, 16));
    }
    llvm::Value* random(const ir::Inst& I) {
        llvm::Value* h = ci(static_cast<std::int32_t>(kHashSeed));
        for (std::size_t k = 0; k < I.operands.size(); ++k) {
            llvm::Value* v = operand(I, k)[0];
            switch (kindOf(I.operands[k])) {
            case Scalar::Float: h = hashMixIR(h, b.CreateBitCast(v, shaped(i32, v))); break;
            case Scalar::Double: {
                llvm::Value* bits = b.CreateBitCast(v, shaped(i64, v));
                h = hashMixIR(h, b.CreateTrunc(bits, shaped(i32, v)));
                h = hashMixIR(h, b.CreateTrunc(b.CreateLShr(bits, 32), shaped(i32, v)));
                break;
            }
            default: h = hashMixIR(h, v); break;  // int (bools never reach here)
            }
        }
        // hashToUnit: float(h >> 8) * 2^-24 (exact)
        return b.CreateFMul(b.CreateUIToFP(b.CreateLShr(h, 8), vt(f32)), llvm::ConstantFP::get(vt(f32), 1.0 / 16777216.0));
    }
    // noise / fbm (2026-11-29): noise.cpp inline, operation for operation in C++'s order and forms
    // ((-s) * x, not -(s * x): a NaN's sign), so the bits are noiseF / noiseD's; the interpreter
    // still calls those. Before, a call by address per noise (registers saved around it).
    llvm::Value* noiseHash(llvm::Value* h, llvm::Value* x) { return hashMixIR(h, x); }
    llvm::Value* fadeIR(llvm::Type* t, llvm::Value* x) {  // t * t * t * (t * (t * 6 - 15) + 10)
        auto c = [&](double v) { return realConst(t, v); };
        llvm::Value* inner = b.CreateFAdd(b.CreateFMul(x, b.CreateFSub(b.CreateFMul(x, c(6.0)), c(15.0))), c(10.0));
        return b.CreateFMul(b.CreateFMul(b.CreateFMul(x, x), x), inner);
    }
    llvm::Value* lerpIR(llvm::Value* a, llvm::Value* c, llvm::Value* t) { return b.CreateFAdd(a, b.CreateFMul(b.CreateFSub(c, a), t)); }
    // cell(): floor as an int, saturated (NaN -> 0): exactly fptosi.sat; frac = v - floor(v).
    llvm::Value* cellIR(llvm::Value* v, llvm::Value*& frac) {
        llvm::Value* f = b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, v);
        frac = b.CreateFSub(v, f);
        return b.CreateCall(intrinsic(&M, llvm::Intrinsic::fptosi_sat, {shaped(i32, v), v->getType()}), {f});
    }
    // v negated when bit `index` of `mask` is set (fneg and a select: float-domain operations).
    llvm::Value* flipIf(llvm::Value* v, llvm::Value* index, std::uint32_t mask) { return b.CreateSelect(bitOf(index, mask), b.CreateFNeg(v), v); }
    llvm::Value* bitOf(llvm::Value* index, std::uint32_t mask) {
        return b.CreateICmpNE(b.CreateAnd(b.CreateLShr(ci(static_cast<std::int32_t>(mask)), index), ci(1)), ci(0));
    }
    llvm::Value* grad1IR(llvm::Type* t, llvm::Value* h, llvm::Value* x) {  // (T(hashToUnit(h)) * 2 - 1) * x
        llvm::Value* unit = b.CreateFMul(b.CreateUIToFP(b.CreateLShr(h, 8), shaped(f32, h)), llvm::ConstantFP::get(shaped(f32, h), 1.0 / 16777216.0));
        if (t->getScalarType() == f64) unit = b.CreateFPExt(unit, t);
        return b.CreateFMul(b.CreateFSub(b.CreateFMul(unit, realConst(t, 2.0)), realConst(t, 1.0)), x);
    }
    // grad3 of noise.cpp as operand selects and sign flips: for values that aren't NaN,
    // -a == a with its sign bit flipped, (-s) * x == -(s * x) and a - b == a + (-b), exactly (a NaN
    // result is canonical anyway). Cases with one term stay one term (no + 0: the sign of zero).
    // grad2: the eight values and a select tree on h >> 29 (measured faster than selects and
    // sign flips for 2D: 1080p noise(vec2) on 1 thread 32 vs 41 ms).
    llvm::Value* grad2IR(llvm::Type* t, llvm::Value* h, llvm::Value* x, llvm::Value* y) {
        llvm::Value* s = realConst(t, 0.70710678118654752);
        llvm::Value* ns = realConst(t, -0.70710678118654752);
        llvm::Value *sx = b.CreateFMul(s, x), *sy = b.CreateFMul(s, y), *nsx = b.CreateFMul(ns, x);
        std::vector<llvm::Value*> v{x, b.CreateFNeg(x), y, b.CreateFNeg(y), b.CreateFAdd(sx, sy), b.CreateFAdd(nsx, sy), b.CreateFSub(sx, sy), b.CreateFSub(nsx, sy)};
        llvm::Value* index = b.CreateLShr(h, 29);
        for (std::uint32_t bit = 0; v.size() > 1; ++bit) {  // low bit first
            llvm::Value* set = b.CreateICmpNE(b.CreateAnd(index, ci(static_cast<std::int32_t>(1u << bit))), ci(0));
            std::vector<llvm::Value*> next;
            for (std::size_t k = 0; k < v.size(); k += 2) next.push_back(b.CreateSelect(set, v[k + 1], v[k]));
            v = std::move(next);
        }
        return v[0];
    }
    llvm::Value* grad3IR(llvm::Value* h, llvm::Value* x, llvm::Value* y, llvm::Value* z) {
        // h >> 28: u = x or y, v = y or z, each maybe negated, u + v (noise.cpp's sixteen cases:
        // u is y in 8-11, 14, 15; v is z in 4-11, 14, 15; u negated in 1, 3, 5, 7, 9, 11, 13-15;
        // v negated in 2, 3, 6, 7, 10, 11, 15).
        llvm::Value* c = b.CreateLShr(h, 28);
        llvm::Value* u = flipIf(b.CreateSelect(bitOf(c, 0xCF00), y, x), c, 0xEAAA);
        llvm::Value* v = flipIf(b.CreateSelect(bitOf(c, 0xCFF0), z, y), c, 0x8CCC);
        return b.CreateFAdd(u, v);
    }
    // noise(p, seed) of noise.cpp; q: 1-3 components. Several seeds at one position share the
    // cell, fractions and fades (the same operations as one noise each).
    llvm::Value* noiseIR(llvm::Type* t, const std::vector<llvm::Value*>& q, llvm::Value* seed) { return noiseIR(t, q, std::vector<llvm::Value*>{seed})[0]; }
    std::vector<llvm::Value*> noiseIR(llvm::Type* t, const std::vector<llvm::Value*>& q, const std::vector<llvm::Value*>& seeds) {
        auto c = [&](double v) { return realConst(t, v); };
        auto inc = [&](llvm::Value* v) { return b.CreateAdd(v, ci(1)); };
        std::vector<llvm::Value*> out;
        if (q.size() == 1) {
            llvm::Value* fx;
            llvm::Value* ix = cellIR(q[0], fx);
            llvm::Value* ix1 = inc(ix);
            llvm::Value* fx1 = b.CreateFSub(fx, c(1.0));
            llvm::Value* u = fadeIR(t, fx);
            for (llvm::Value* seed : seeds) {
                llvm::Value* h0 = noiseHash(ci(static_cast<std::int32_t>(kHashSeed)), seed);
                llvm::Value* n = lerpIR(grad1IR(t, noiseHash(h0, ix), fx), grad1IR(t, noiseHash(h0, ix1), fx1), u);
                out.push_back(b.CreateFMul(n, c(2.0)));
            }
            return out;
        }
        if (q.size() == 2) {
            llvm::Value *fx, *fy;
            llvm::Value* ix = cellIR(q[0], fx);
            llvm::Value* iy = cellIR(q[1], fy);
            llvm::Value *u = fadeIR(t, fx), *v = fadeIR(t, fy);
            llvm::Value *fx1 = b.CreateFSub(fx, c(1.0)), *fy1 = b.CreateFSub(fy, c(1.0));
            llvm::Value *ix1 = inc(ix), *iy1 = inc(iy);
            for (llvm::Value* seed : seeds) {
                llvm::Value* h0 = noiseHash(ci(static_cast<std::int32_t>(kHashSeed)), seed);
                llvm::Value *hx0 = noiseHash(h0, ix), *hx1 = noiseHash(h0, ix1);
                llvm::Value* a = lerpIR(grad2IR(t, noiseHash(hx0, iy), fx, fy), grad2IR(t, noiseHash(hx1, iy), fx1, fy), u);
                llvm::Value* bb = lerpIR(grad2IR(t, noiseHash(hx0, iy1), fx, fy1), grad2IR(t, noiseHash(hx1, iy1), fx1, fy1), u);
                out.push_back(b.CreateFMul(lerpIR(a, bb, v), c(1.41421356237309505)));
            }
            return out;
        }
        llvm::Value *fx, *fy, *fz;
        llvm::Value* ix = cellIR(q[0], fx);
        llvm::Value* iy = cellIR(q[1], fy);
        llvm::Value* iz = cellIR(q[2], fz);
        llvm::Value *u = fadeIR(t, fx), *v = fadeIR(t, fy), *w = fadeIR(t, fz);
        llvm::Value *fx1 = b.CreateFSub(fx, c(1.0)), *fy1 = b.CreateFSub(fy, c(1.0));
        llvm::Value *ix1 = inc(ix), *iy1 = inc(iy);
        llvm::Value* zk[2] = {b.CreateFSub(fz, c(0.0)), b.CreateFSub(fz, c(1.0))};
        llvm::Value* izk[2] = {b.CreateAdd(iz, ci(0)), b.CreateAdd(iz, ci(1))};
        for (llvm::Value* seed : seeds) {
            llvm::Value* h0 = noiseHash(ci(static_cast<std::int32_t>(kHashSeed)), seed);
            llvm::Value *hx0 = noiseHash(h0, ix), *hx1 = noiseHash(h0, ix1);
            llvm::Value *h00 = noiseHash(hx0, iy), *h10 = noiseHash(hx1, iy), *h01 = noiseHash(hx0, iy1), *h11 = noiseHash(hx1, iy1);
            llvm::Value* layer[2];
            for (int k = 0; k < 2; ++k) {
                llvm::Value* a = lerpIR(grad3IR(noiseHash(h00, izk[k]), fx, fy, zk[k]), grad3IR(noiseHash(h10, izk[k]), fx1, fy, zk[k]), u);
                llvm::Value* bb = lerpIR(grad3IR(noiseHash(h01, izk[k]), fx, fy1, zk[k]), grad3IR(noiseHash(h11, izk[k]), fx1, fy1, zk[k]), u);
                layer[k] = lerpIR(a, bb, v);
            }
            out.push_back(lerpIR(layer[0], layer[1], w));
        }
        return out;
    }
    // noiseIR as a shared function (2026-12-10, as own math: compiled once per process by
    // ensureShared, disk cached, called by name), one per dimension, seed count and types (scalar
    // or 8 lanes): "tc_noise_<dims>_<seeds>_<f|d>[x8]_i[x8]". Before, an internal function of each
    // kernel (inlined at every use, 3D curl's twelve noises made a ~3000-instruction kernel that
    // took ~260 ms to optimise and register-allocate).
    static std::string lanesTag(llvm::Type* t) {
        auto* v = llvm::dyn_cast<llvm::FixedVectorType>(t);
        return v ? "x" + std::to_string(v->getNumElements()) : std::string();
    }
    std::vector<llvm::Value*> noiseShared(llvm::Type* t, const std::vector<llvm::Value*>& q, const std::vector<llvm::Value*>& seeds) {
        llvm::Type* st = seeds[0]->getType();
        const std::string name = "tc_noise_" + std::to_string(q.size()) + "_" + std::to_string(seeds.size()) + "_" +
                                 (t->getScalarType() == f64 ? "d" : "f") + lanesTag(t) + "_i" + lanesTag(st);
        llvm::Function* F = M.getFunction(name);
        if (!F) {
            std::vector<llvm::Type*> params(q.size(), t);
            params.insert(params.end(), seeds.size(), st);
            llvm::Type* rt = seeds.size() == 1 ? t : static_cast<llvm::Type*>(llvm::StructType::get(C, std::vector<llvm::Type*>(seeds.size(), t)));
            F = llvm::Function::Create(llvm::FunctionType::get(rt, params, false), llvm::GlobalValue::ExternalLinkage, name, &M);
            noiseAttributes(F);
        }
        std::vector<llvm::Value*> args(q.begin(), q.end());
        args.insert(args.end(), seeds.begin(), seeds.end());
        llvm::Value* r = b.CreateCall(F, args);
        if (seeds.size() == 1) return {r};
        std::vector<llvm::Value*> out;
        for (unsigned k = 0; k < seeds.size(); ++k) out.push_back(b.CreateExtractValue(r, k));
        return out;
    }
    static void noiseAttributes(llvm::Function* F) {
        F->addFnAttr(llvm::Attribute::NoUnwind);
        F->addFnAttr(llvm::Attribute::WillReturn);
        F->setDoesNotAccessMemory();
    }
    llvm::Value* noiseCall(llvm::Type* t, const std::vector<llvm::Value*>& q, llvm::Value* seed) { return noiseShared(t, q, {seed})[0]; }
    // Noises at one position with other seeds, next to each other in a block (curl's, as lowering
    // orders them), run as one call sharing the cell, fractions and fades (3D curl, 1080p, SPMD on
    // 1 thread: separate calls 247 ms, shared 170 inlined).
    std::map<ir::ValueId, llvm::Value*> pairedNoise_;
    std::vector<const ir::Inst*> noiseRun(const ir::Inst& I) {
        std::vector<const ir::Inst*> run{&I};
        if (I.block == ir::kNone) return run;
        const ir::ValueId id = static_cast<ir::ValueId>(&I - f_.insts.data());
        const auto& insts = f_.blocks[I.block].insts;
        auto it = std::find(insts.begin(), insts.end(), id);
        if (it == insts.end()) return run;
        const ir::Inst& seedOf = f_[I.operands.back()];
        for (auto n = it + 1; n != insts.end() && run.size() < 4; ++n) {
            const ir::Inst& N = f_[*n];
            if (N.op != Op::Call || N.imm != static_cast<int>(BuiltinFn::Noise) || N.uniform != I.uniform || N.operands.size() != 2) break;
            if (N.operands[0] != I.operands[0] || f_[N.operands[1]].type != seedOf.type) break;
            const ir::ValueId sd = N.operands[1];
            const bool before = sd == I.operands[1] || f_[sd].block != I.block || std::find(insts.begin(), it, sd) != it;
            if (!before) break;  // a seed computed between the calls (or from them)
            run.push_back(&N);
        }
        return run;
    }
    std::vector<llvm::Value*> noiseRunCall(llvm::Type* t, const std::vector<llvm::Value*>& q, const std::vector<llvm::Value*>& seeds) {
        return noiseShared(t, q, seeds);
    }
    llvm::Value* canonicalNaN(llvm::Value* v) { return b.CreateSelect(b.CreateFCmpUNO(v, v), llvm::ConstantFP::getNaN(v->getType()), v); }
    llvm::Value* noise(const ir::Inst& I, bool fbm) {
        const ir::ValueId id = static_cast<ir::ValueId>(&I - f_.insts.data());
        if (auto it = pairedNoise_.find(id); it != pairedNoise_.end()) {
            llvm::Value* v = it->second;
            pairedNoise_.erase(it);
            return v;
        }
        if (!fbm) {
            const std::vector<const ir::Inst*> run = noiseRun(I);
            if (run.size() > 1) {
                const bool dbl = kindOf(I.operands[0]) == Scalar::Double;
                llvm::Type* t = vt(dbl ? f64 : f32);
                const Comps p0 = operand(I, 0);
                const std::vector<llvm::Value*> q(p0.begin(), p0.begin() + std::min<std::ptrdiff_t>(3, std::ptrdiff_t(p0.size())));
                std::vector<llvm::Value*> seeds;
                for (const ir::Inst* J : run) seeds.push_back(operand(*J, 1)[0]);
                const std::vector<llvm::Value*> vs = noiseRunCall(t, q, seeds);
                for (std::size_t k = 1; k < run.size(); ++k)
                    pairedNoise_[static_cast<ir::ValueId>(run[k] - f_.insts.data())] = canonicalNaN(vs[k]);
                return canonicalNaN(vs[0]);
            }
        }
        // A NaN result is the canonical quiet NaN, as noiseF / noiseD return (noise.cpp).
        llvm::Value* v = noiseValue(I, fbm);
        llvm::Value* nan = llvm::ConstantFP::getNaN(v->getType());
        return b.CreateSelect(b.CreateFCmpUNO(v, v), nan, v);
    }
    llvm::Value* noiseValue(const ir::Inst& I, bool fbm) {
        const bool dbl = kindOf(I.operands[0]) == Scalar::Double;
        llvm::Type* t = vt(dbl ? f64 : f32);
        auto c = [&](double v) { return realConst(t, v); };
        const Comps p0 = operand(I, 0);
        const Comps p(p0.begin(), p0.begin() + std::min<std::ptrdiff_t>(3, std::ptrdiff_t(p0.size())));
        llvm::Value* seed = operand(I, I.operands.size() - 1)[0];
        if (!fbm) return noiseCall(t, p, seed);
        // fbm: octaves (clamped to 16; <= 0: plain noise) of noise at doubling frequency and halving
        // amplitude, octave i hashed with seed + i, divided by the summed amplitude.
        llvm::Value* octaves = vals_[I.operands[1]][0];  // uniform (a scalar) in the vector body too
        // A loop over the octaves, not unrolled: one copy of the noise code (unrolled, five octaves
        // of 3D noise took 110 ms to compile instead of 33). It runs at least once; octaves <= 0
        // return the first octave's noise as it is (0 + n would turn -0 into +0).
        if (auto* k = llvm::dyn_cast<llvm::ConstantInt>(octaves); k && k->getSExtValue() <= 0) return noiseCall(t, p, seed);
        llvm::BasicBlock* pre = b.GetInsertBlock();
        auto* body = llvm::BasicBlock::Create(C, "fbm.body", fn_);
        auto* exitL = llvm::BasicBlock::Create(C, "fbm.exit", fn_);
        llvm::Value* n = b.CreateSelect(b.CreateICmpSGT(octaves, b.getInt32(16)), b.getInt32(16), octaves);
        b.CreateBr(body);
        b.SetInsertPoint(body);
        llvm::PHINode* i = b.CreatePHI(i32, 2);
        llvm::PHINode* sumP = b.CreatePHI(t, 2);
        llvm::PHINode* ampP = b.CreatePHI(t, 2);
        llvm::PHINode* normP = b.CreatePHI(t, 2);
        llvm::PHINode* firstP = b.CreatePHI(t, 2);
        std::vector<llvm::PHINode*> qP;
        for (std::size_t d = 0; d < p.size(); ++d) qP.push_back(b.CreatePHI(t, 2));
        i->addIncoming(b.getInt32(0), pre);
        sumP->addIncoming(c(0.0), pre);
        ampP->addIncoming(c(1.0), pre);
        normP->addIncoming(c(0.0), pre);
        firstP->addIncoming(c(0.0), pre);
        for (std::size_t d = 0; d < p.size(); ++d) qP[d]->addIncoming(p[d], pre);
        std::vector<llvm::Value*> q(qP.begin(), qP.end());
        llvm::Value* value = noiseCall(t, q, b.CreateAdd(seed, lanes_ ? b.CreateVectorSplat(static_cast<unsigned>(lanes_), i) : static_cast<llvm::Value*>(i)));
        llvm::Value* sum = b.CreateFAdd(sumP, b.CreateFMul(ampP, value));
        llvm::Value* norm = b.CreateFAdd(normP, ampP);
        llvm::Value* amp = b.CreateFMul(ampP, c(0.5));
        for (llvm::Value*& v : q) v = b.CreateFMul(v, c(2.0));
        llvm::Value* first = b.CreateSelect(b.CreateICmpEQ(i, b.getInt32(0)), value, firstP);
        llvm::Value* next = b.CreateAdd(i, b.getInt32(1));
        llvm::BasicBlock* bodyEnd = b.GetInsertBlock();
        i->addIncoming(next, bodyEnd);
        sumP->addIncoming(sum, bodyEnd);
        ampP->addIncoming(amp, bodyEnd);
        normP->addIncoming(norm, bodyEnd);
        firstP->addIncoming(first, bodyEnd);
        for (std::size_t d = 0; d < p.size(); ++d) qP[d]->addIncoming(q[d], bodyEnd);
        llvm::BranchInst* back = b.CreateCondBr(b.CreateICmpSLT(next, n), body, exitL);
        {
            llvm::Metadata* noUnroll[] = {llvm::MDString::get(C, "llvm.loop.unroll.disable")};
            llvm::MDNode* loop = llvm::MDNode::getDistinct(C, {nullptr, llvm::MDNode::get(C, noUnroll)});
            loop->replaceOperandWith(0, loop);
            back->setMetadata(llvm::LLVMContext::MD_loop, loop);
        }
        b.SetInsertPoint(exitL);
        return b.CreateSelect(b.CreateICmpSLE(octaves, b.getInt32(0)), first, b.CreateFDiv(sum, norm));
    }

    // Paths (path.h): pathDraw & co by address, with float arguments; path_at / path_tangent
    // write two floats into a stack array.
    Comps pathCall(const ir::Inst& I, BuiltinFn fn) {
        llvm::Value* argsPtr = b.CreateBitCast(args_, ptrTo(b.getInt8Ty()));
        llvm::Value* site = operand(I, 0)[0];
        auto callee = [&](const char* f, llvm::FunctionType* ty) { return hostFn(f, ty); };
        std::vector<llvm::Type*> params{bytePtr, i32};
        std::vector<llvm::Value*> args{argsPtr, site};
        auto addPos = [&] {
            params.push_back(f32), params.push_back(f32);
            args.push_back(operand(I, 1)[0]), args.push_back(operand(I, 1)[1]);
        };
        auto addFloats = [&](std::size_t from) {  // floats, and ints as they are (draw's style)
            for (std::size_t k = from; k < I.operands.size(); ++k) {
                const bool isInt = kindOf(I.operands[k]) == Scalar::Int;
                params.push_back(isInt ? i32 : f32);
                args.push_back(operand(I, k)[0]);
            }
        };
        if (fn == BuiltinFn::PathAt || fn == BuiltinFn::PathTangent) {
            auto* arr = llvm::ArrayType::get(f32, 2);
            llvm::IRBuilder<> entry(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
            llvm::Value* buf = entry.CreateAlloca(arr);
            auto* ty = llvm::FunctionType::get(b.getVoidTy(), {bytePtr, i32, f32, i32, ptrTo(f32)}, false);
            llvm::Value* f = fn == BuiltinFn::PathAt ? callee("tc_host_pathAt", ty) : callee("tc_host_pathTangent", ty);
            b.CreateCall(ty, f, {argsPtr, site, operand(I, 1)[0], operand(I, 2)[0], b.CreateConstInBoundsGEP2_32(arr, buf, 0, 0)});
            return {b.CreateLoad(f32, b.CreateConstInBoundsGEP2_32(arr, buf, 0, 0)), b.CreateLoad(f32, b.CreateConstInBoundsGEP2_32(arr, buf, 0, 1))};
        }
        const char* target = nullptr;
        switch (fn) {
        case BuiltinFn::PathDraw: addPos(), addFloats(2), target = "tc_host_pathDraw"; break;
        case BuiltinFn::PathFill: addPos(), addFloats(2), target = "tc_host_pathFill"; break;
        case BuiltinFn::PathDistance: addPos(), target = "tc_host_pathDistance"; break;
        case BuiltinFn::PathShapes: target = "tc_host_pathShapes"; break;
        default: addFloats(1), target = "tc_host_pathLength"; break;
        }
        auto* ty = llvm::FunctionType::get(fn == BuiltinFn::PathShapes ? i32 : f32, params, false);
        return {b.CreateCall(ty, callee(target, ty), args)};
    }

    // ColorCall: color_math.h's colorCallF/D by address, the colour in a stack array.
    Comps colorCall(const ir::Inst& I) {
        const bool dbl = kindOf(I.operands[0]) == Scalar::Double;
        llvm::Type* t = dbl ? f64 : f32;
        const Comps& c = operand(I, 0);
        auto* arr = llvm::ArrayType::get(t, 4);
        llvm::IRBuilder<> entry(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
        llvm::Value* buf = entry.CreateAlloca(arr);
        for (std::size_t k = 0; k < c.size(); ++k) b.CreateStore(c[k], b.CreateConstInBoundsGEP2_32(arr, buf, 0, unsigned(k)));
        auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), {ptrTo(b.getInt8Ty()), i32, i32, ptrTo(t)}, false);
        llvm::Value* callee = hostFn(dbl ? "tc_host_colorCallD" : "tc_host_colorCallF", fnTy);
        llvm::Value* argsPtr = b.CreateBitCast(args_, ptrTo(b.getInt8Ty()));
        b.CreateCall(fnTy, callee, {argsPtr, operand(I, 1)[0], operand(I, 2)[0], b.CreateConstInBoundsGEP2_32(arr, buf, 0, 0)});
        Comps r(c.size());
        for (std::size_t k = 0; k < c.size(); ++k) r[k] = b.CreateLoad(t, b.CreateConstInBoundsGEP2_32(arr, buf, 0, unsigned(k)));
        return r;
    }

    llvm::Value* dot(const Comps& a, const Comps& c) {
        llvm::Value* s = b.CreateFMul(a[0], c[0]);
        for (std::size_t i = 1; i < a.size(); ++i) s = b.CreateFAdd(s, b.CreateFMul(a[i], c[i]));
        return s;
    }

    Comps call(const ir::Inst& I) {
        const auto fn = static_cast<BuiltinFn>(I.imm);
        const Scalar k = kindOf(I.operands[0]);
        const Comps& a = operand(I, 0);
        const int n = I.type.components();
        Comps r(static_cast<std::size_t>(n));
        auto unary = [&](llvm::Intrinsic::ID id) {
            for (int i = 0; i < n; ++i) r[i] = b.CreateUnaryIntrinsic(id, a[i]);
            return r;
        };
        if (k == Scalar::Float || k == Scalar::Double) {  // own math (own_math.h), not libm
            switch (fn) {
            case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: case BuiltinFn::Exp: case BuiltinFn::Log:
                for (int i = 0; i < n; ++i) r[i] = ownMath(fn, a[i], nullptr);
                return r;
            case BuiltinFn::Pow: case BuiltinFn::Atan2:
                for (int i = 0; i < n; ++i) r[i] = ownMath(fn, a[i], operand(I, 1)[i]);
                return r;
            default: break;
            }
        }
        switch (fn) {
        case BuiltinFn::Sqrt: return unary(llvm::Intrinsic::sqrt);
        case BuiltinFn::Floor: return unary(llvm::Intrinsic::floor);
        case BuiltinFn::Ceil: return unary(llvm::Intrinsic::ceil);
        case BuiltinFn::Abs:
            if (isReal(k)) return unary(llvm::Intrinsic::fabs);
            for (int i = 0; i < n; ++i)
                r[i] = b.CreateSelect(b.CreateICmpSLT(a[i], ci(0)), b.CreateSub(ci(0), a[i]), a[i]);
            return r;
        // As the interpreter (GLSL / std::min order): min = y < x ? y : x, max = x < y ? y : x.
        case BuiltinFn::Min:
            for (int i = 0; i < n; ++i) {
                llvm::Value* y = operand(I, 1)[i];
                r[i] = b.CreateSelect(less(k, y, a[i]), y, a[i]);
            }
            return r;
        case BuiltinFn::Max:
            for (int i = 0; i < n; ++i) {
                llvm::Value* y = operand(I, 1)[i];
                r[i] = b.CreateSelect(less(k, a[i], y), y, a[i]);
            }
            return r;
        case BuiltinFn::Clamp:
            for (int i = 0; i < n; ++i) {
                llvm::Value* lo = operand(I, 1)[i];
                llvm::Value* hi = operand(I, 2)[i];
                llvm::Value* m = b.CreateSelect(less(k, a[i], lo), lo, a[i]);
                r[i] = b.CreateSelect(less(k, hi, m), hi, m);
            }
            return r;
        // The GLSL definitions, operation for operation as in the interpreter.
        case BuiltinFn::Fract:
            for (int i = 0; i < n; ++i) r[i] = b.CreateFSub(a[i], b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, a[i]));
            return r;
        case BuiltinFn::Sign:
            for (int i = 0; i < n; ++i)
                r[i] = b.CreateSelect(compare(Op::Gt, k, a[i], num(k, 0)), num(k, 1),
                                      b.CreateSelect(less(k, a[i], num(k, 0)), num(k, -1), num(k, 0)));
            return r;
        case BuiltinFn::Step:  // step(edge, v) = v < edge ? 0 : 1
            for (int i = 0; i < n; ++i) r[i] = b.CreateSelect(less(k, operand(I, 1)[i], a[i]), num(k, 0), num(k, 1));
            return r;
        case BuiltinFn::Mod:
            for (int i = 0; i < n; ++i) {
                llvm::Value* y = operand(I, 1)[i];
                if (isReal(k)) {
                    llvm::Value* q = b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, b.CreateFDiv(a[i], y));
                    r[i] = b.CreateFSub(a[i], b.CreateFMul(y, q));
                } else {  // floored: r = x % y (guarded), plus y when the signs differ
                    llvm::Value* m = arith(Op::Mod, k, a[i], y);
                    llvm::Value* fix = b.CreateAnd(b.CreateICmpNE(m, num(k, 0)),
                                                   b.CreateICmpNE(less(k, m, num(k, 0)), less(k, y, num(k, 0))));
                    r[i] = b.CreateSelect(fix, b.CreateAdd(m, y), m);
                }
            }
            return r;
        case BuiltinFn::Lerp:
        case BuiltinFn::Mix:
            for (int i = 0; i < n; ++i)
                r[i] = b.CreateFAdd(a[i], b.CreateFMul(b.CreateFSub(operand(I, 1)[i], a[i]), operand(I, 2)[i]));
            return r;
        case BuiltinFn::Smoothstep:  // smoothstep(e0, e1, v); e0 == e1 is step(e1, v)
            for (int i = 0; i < n; ++i) {
                llvm::Value* e0 = a[i];
                llvm::Value* e1 = operand(I, 1)[i];
                llvm::Value* v = operand(I, 2)[i];
                llvm::Value* t = b.CreateFDiv(b.CreateFSub(v, e0), b.CreateFSub(e1, e0));
                t = b.CreateSelect(less(k, t, num(k, 0)), num(k, 0), t);
                t = b.CreateSelect(less(k, num(k, 1), t), num(k, 1), t);
                llvm::Value* s = b.CreateFMul(b.CreateFMul(t, t), b.CreateFSub(num(k, 3), b.CreateFMul(num(k, 2), t)));
                llvm::Value* st = b.CreateSelect(less(k, v, e1), num(k, 0), num(k, 1));
                r[i] = b.CreateSelect(compare(Op::Eq, k, e0, e1), st, s);
            }
            return r;
        case BuiltinFn::Lerp5:  // b + (t - a) * (d - b) / (c - a); a == c gives b
            for (int i = 0; i < n; ++i) {
                llvm::Value *a0 = a[i], *b0 = operand(I, 1)[i], *c0 = operand(I, 2)[i], *d0 = operand(I, 3)[i], *t = operand(I, 4)[i];
                llvm::Value* line = b.CreateFAdd(b0, b.CreateFDiv(b.CreateFMul(b.CreateFSub(t, a0), b.CreateFSub(d0, b0)), b.CreateFSub(c0, a0)));
                r[i] = b.CreateSelect(compare(Op::Eq, k, a0, c0), b0, line);
            }
            return r;
        case BuiltinFn::Fit:  // v clamped into [lo, hi] (either order), then mapped to [nlo, nhi]
            for (int i = 0; i < n; ++i) {
                llvm::Value *v = a[i], *lo = operand(I, 1)[i], *hi = operand(I, 2)[i], *nlo = operand(I, 3)[i], *nhi = operand(I, 4)[i];
                llvm::Value* mn = b.CreateSelect(less(k, hi, lo), hi, lo);
                llvm::Value* mx = b.CreateSelect(less(k, lo, hi), hi, lo);
                llvm::Value* c0 = b.CreateSelect(less(k, v, mn), mn, v);
                c0 = b.CreateSelect(less(k, mx, c0), mx, c0);
                llvm::Value* mapped =
                    b.CreateFAdd(nlo, b.CreateFDiv(b.CreateFMul(b.CreateFSub(c0, lo), b.CreateFSub(nhi, nlo)), b.CreateFSub(hi, lo)));
                r[i] = b.CreateSelect(compare(Op::Eq, k, lo, hi), nlo, mapped);
            }
            return r;
        case BuiltinFn::Dot: return {dot(a, operand(I, 1))};
        case BuiltinFn::Length: return {b.CreateUnaryIntrinsic(llvm::Intrinsic::sqrt, dot(a, a))};
        case BuiltinFn::Normalize: {
            llvm::Value* len = b.CreateUnaryIntrinsic(llvm::Intrinsic::sqrt, dot(a, a));
            for (int i = 0; i < n; ++i) r[i] = b.CreateFDiv(a[i], len);
            return r;
        }
        case BuiltinFn::Cross: {
            const Comps& c = operand(I, 1);
            r[0] = b.CreateFSub(b.CreateFMul(a[1], c[2]), b.CreateFMul(a[2], c[1]));
            r[1] = b.CreateFSub(b.CreateFMul(a[2], c[0]), b.CreateFMul(a[0], c[2]));
            r[2] = b.CreateFSub(b.CreateFMul(a[0], c[1]), b.CreateFMul(a[1], c[0]));
            return r;
        }
        case BuiltinFn::Transpose: {
            const int m = n == 16 ? 4 : 3;
            for (int row = 0; row < m; ++row)
                for (int col = 0; col < m; ++col) r[row * m + col] = a[col * m + row];
            return r;
        }
        case BuiltinFn::Inverse: return inverse(I);
        case BuiltinFn::Project: case BuiltinFn::Unproject: case BuiltinFn::Rotation:
        case BuiltinFn::Connected: case BuiltinFn::Cdl: break;  // expanded by lowering / rewritten by sema
        case BuiltinFn::Random: return {random(I)};
        case BuiltinFn::Noise: case BuiltinFn::Fbm: return {noise(I, fn == BuiltinFn::Fbm)};
        case BuiltinFn::PathDraw: case BuiltinFn::PathFill: case BuiltinFn::PathDistance:
        case BuiltinFn::PathAt: case BuiltinFn::PathTangent: case BuiltinFn::PathLength: case BuiltinFn::PathShapes:
            return pathCall(I, fn);
        case BuiltinFn::ColorCall: return colorCall(I);
        }
        throw std::logic_error("JIT: unknown built-in");
    }

    // Uniform value or array element; the index clamps to [0, length - 1].
    Comps uniform(const ir::Inst& I) {
        const std::size_t u = static_cast<std::size_t>(I.imm);
        const int n = I.type.components();
        llvm::Value* index = b.getInt32(0);
        if (!I.operands.empty()) {
            llvm::Value* i = operand(I, 0)[0];
            llvm::Value* last = b.CreateSub(uLen_[u], b.getInt32(1));
            index = b.CreateSelect(b.CreateICmpSLT(i, b.getInt32(0)), b.getInt32(0),
                                   b.CreateSelect(b.CreateICmpSGE(i, uLen_[u]), last, i));
        }
        llvm::Value* first = b.CreateMul(b.CreateSExt(index, i64), b.getInt64(n));
        const bool isBool = I.type.scalar == Scalar::Bool;
        llvm::Type* storeTy = isBool ? i32 : scalarType(I.type.scalar);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::Value* value = element(storeTy, uPtr_[u], b.CreateAdd(first, b.getInt64(c)));
            r.push_back(isBool ? b.CreateICmpNE(value, b.getInt32(0)) : value);
        }
        return r;
    }

    // Input read, as sampleInput() in kernel_args.h: frame -> view -> clamp -> tile slot -> pixel.
    //
    // The frame -> view -> descriptor part is branch-free (absent things select a zero block, which
    // reads as an empty view), so reads at the same frame share it: LLVM's GVN merges the identical
    // invariant loads (5 reads per frame in the reprojection kernel). Only the pixel fetch branches.
    // Filtered read through the reference implementation (filters.cpp), called via KernelArgs.
    Comps sampleFilteredCall(const ir::Inst& I) {
        const ir::SampleRef& ref = f_.samples[static_cast<std::size_t>(I.imm)];
        const int n = I.type.components();
        const bool dbl = I.type.scalar == Scalar::Double;
        llvm::Type* t = dbl ? f64 : f32;
        auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), {bytePtr, i32, i32, i32, t, t, i32, i32, ptrTo(t)}, false);
        llvm::Value* fn = field(ptrTo(fnTy), args_, dbl ? off::sampleFilteredD : off::sampleFilteredF);
        llvm::Value* dst = b.CreateBitCast(scratch(), ptrTo(t));
        llvm::Value* frame = I.operands.size() > 2 ? operand(I, 2)[0] : frame_;
        b.CreateCall(fnTy, fn,
                     {args_, b.getInt32(I.imm), b.getInt32(ref.input), b.getInt32(n), operand(I, 0)[0], operand(I, 1)[0], frame,
                      b.getInt32(static_cast<int>(ref.filter)), dst});
        Comps r;
        for (int c = 0; c < n; ++c) r.push_back(b.CreateLoad(t, b.CreateInBoundsGEP(t, dst, b.getInt64(c))));  // written by the call: not invariant
        return r;
    }

    // A local array's stack memory, one array per component, allocated once in the entry block.
    // SPMD: each element holds the kLanes lanes' values (a vector).
    std::vector<llvm::AllocaInst*>& arrayMem(std::int32_t id) {
        if (arrays_.size() < f_.arrays.size()) arrays_.resize(f_.arrays.size());
        std::vector<llvm::AllocaInst*>& mem = arrays_[static_cast<std::size_t>(id)];
        if (mem.empty()) {
            const ir::LocalArray& a = f_.arrays[static_cast<std::size_t>(id)];
            llvm::IRBuilder<> eb(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
            const int saved = lanes_;
            lanes_ = spmdBody_ ? kLanes : 0;
            llvm::Type* arr = llvm::ArrayType::get(scalarType(a.type.scalar), static_cast<std::uint64_t>(a.length));
            lanes_ = saved;
            for (int c = 0; c < a.type.components(); ++c) mem.push_back(eb.CreateAlloca(arr));
        }
        return mem;
    }
    // Load / Store in the SPMD bodies. A uniform index moves whole elements (a masked body's store
    // keeps the lanes the block doesn't run); a varying one gathers / scatters lane by lane, each
    // lane in its own column of the element.
    Comps vectorArray(const ir::Inst& I, const ir::LocalArray& a, const std::vector<llvm::AllocaInst*>& mem) {
        llvm::Value* raw = vals_[I.operands[0]][0];
        llvm::Type* t = scalarType(a.type.scalar);  // a vector (lanes_)
        llvm::Type* elem = t->getScalarType();
        llvm::Type* arr = llvm::ArrayType::get(t, static_cast<std::uint64_t>(a.length));
        Comps r(mem.size());
        if (!raw->getType()->isVectorTy()) {
            llvm::Value* i = raw;
            i = b.CreateSelect(b.CreateICmpSLT(i, b.getInt32(0)), b.getInt32(0), i);
            i = b.CreateSelect(b.CreateICmpSGT(i, b.getInt32(a.length - 1)), b.getInt32(a.length - 1), i);
            llvm::Value* i64v = b.CreateZExt(i, i64);
            for (std::size_t c = 0; c < mem.size(); ++c) {
                llvm::Value* ptr = b.CreateInBoundsGEP(arr, mem[c], {b.getInt64(0), i64v});
                if (I.op == Op::Load) {
                    r[c] = b.CreateLoad(t, ptr);
                } else {
                    llvm::Value* v = operand(I, 1)[c];
                    if (curMask_) v = b.CreateSelect(curMask_, v, b.CreateLoad(t, ptr));
                    b.CreateStore(v, ptr);
                }
            }
            return I.op == Op::Load ? r : Comps{};
        }
        llvm::Value* i = raw;
        i = b.CreateSelect(b.CreateICmpSLT(i, ci(0)), ci(0), i);
        i = b.CreateSelect(b.CreateICmpSGT(i, ci(a.length - 1)), ci(a.length - 1), i);
        std::vector<llvm::Constant*> laneIndex;
        for (int l = 0; l < kLanes; ++l) laneIndex.push_back(b.getInt64(static_cast<std::uint64_t>(l)));
        llvm::Value* offs = b.CreateAdd(b.CreateMul(b.CreateZExt(i, llvm::FixedVectorType::get(i64, kLanes)),
                                                    b.CreateVectorSplat(kLanes, b.getInt64(kLanes))),
                                        llvm::ConstantVector::get(laneIndex));
        const llvm::Align align(elem->getPrimitiveSizeInBits() / 8 ? elem->getPrimitiveSizeInBits() / 8 : 1);
        llvm::Value* all = llvm::Constant::getAllOnesValue(llvm::FixedVectorType::get(i1, kLanes));
        for (std::size_t c = 0; c < mem.size(); ++c) {
            llvm::Value* ptrs = b.CreateInBoundsGEP(elem, b.CreateBitCast(mem[c], ptrTo(elem)), offs);
            if (I.op == Op::Load)
                r[c] = b.CreateMaskedGather(t, ptrs, align, all);
            else
                b.CreateMaskedScatter(operand(I, 1)[c], ptrs, align, curMask_ ? curMask_ : all);
        }
        return I.op == Op::Load ? r : Comps{};
    }

    // Four doubles of stack, allocated once in the entry block.
    llvm::Value* scratch() {
        if (!scratch_) {
            llvm::IRBuilder<> eb(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
            scratch_ = eb.CreateAlloca(llvm::ArrayType::get(f64, 4));
        }
        return b.CreateBitCast(scratch_, bytePtr);
    }

    // The view an input read uses, looked up branch-free (absent things select the zero block, which
    // reads as an empty view), so reads at the same frame share it: LLVM's GVN merges the identical
    // invariant loads (5 reads per frame in the reprojection kernel).
    struct View {
        llvm::Value *bx1, *by1, *bx2, *by2, *tx1, *ty1, *tilesX, *slots, *planes, *nonEmpty;
        std::vector<llvm::Value*> channel;   // per channel of the read: plane index in the view, or -1
        std::vector<llvm::Value*> rowTable;  // per channel of the read: TileView::rowTable (see KernelArgs)
    };
    View viewLookup(int site, const Input& in, int n, llvm::Value* frame) {
        View v;
        llvm::Value* rel = b.CreateSub(b.CreateSExt(frame, i64), b.CreateSExt(in.frameBase, i64));
        llvm::Value* inRange = b.CreateICmpULT(rel, b.CreateZExt(in.frameCount, i64));
        llvm::Value* kPtr = b.CreateSelect(inRange, b.CreateBitCast(elementPtr(i32, in.frameToView, rel), bytePtr), zeros());
        llvm::Value* k = b.CreateSelect(inRange, load(i32, kPtr), b.getInt32(-1));
        llvm::Value* haveView = b.CreateICmpSGE(k, b.getInt32(0));
        llvm::Value* kSafe = b.CreateSelect(haveView, k, b.getInt32(0));
        llvm::Value* d = b.CreateSelect(haveView, b.CreateInBoundsGEP(i8, in.views, b.CreateMul(b.CreateSExt(kSafe, i64), b.getInt64(off::descSize))),
                                        zeros());
        v.bx1 = field(i32, d, off::descX1);
        v.by1 = field(i32, d, off::descY1);
        v.bx2 = field(i32, d, off::descX2);
        v.by2 = field(i32, d, off::descY2);
        v.tx1 = field(i32, d, off::descTx1);
        v.ty1 = field(i32, d, off::descTy1);
        v.tilesX = field(i32, d, off::descTilesX);
        v.slots = field(bytePtr, d, off::descSlots);
        v.planes = field(bytePtr, d, off::descPlanes);
        v.nonEmpty = b.CreateAnd(b.CreateICmpSGT(v.bx2, v.bx1), b.CreateICmpSGT(v.by2, v.by1));  // false for the zero block
        // Channel indices for view k. Sites reading the same input and channels share one table, so
        // their loads merge too.
        llvm::Value* chBase = b.CreateAdd(siteBase_[canonicalSite(site)], b.CreateMul(b.CreateSExt(kSafe, i64), b.getInt64(n)));
        for (int c = 0; c < n; ++c) {
            llvm::Value* p = b.CreateBitCast(elementPtr(i32, channels_, b.CreateAdd(chBase, b.getInt64(c))), bytePtr);
            v.channel.push_back(load(i32, b.CreateSelect(haveView, p, zeros())));
            llvm::Value* t = b.CreateBitCast(elementPtr(bytePtr, rowTables_, b.CreateAdd(chBase, b.getInt64(c))), bytePtr);
            v.rowTable.push_back(load(bytePtr, b.CreateSelect(haveView, t, zeros())));
        }
        return v;
    }

    // Pixel (x, y) of a channel through its row table: x, y inside the view, and rowIndex the
    // index of (x, y)'s row in its tile column (rowIndexAt). One table load, one pixel load.
    llvm::Value* rowIndexAt(const View& v, llvm::Value* x, llvm::Value* y) {
        llvm::Value* col = b.CreateSub(b.CreateAShr(x, b.getInt32(image::kTileShift)), v.tx1);
        return b.CreateAdd(b.CreateMul(b.CreateSExt(b.CreateSub(y, v.by1), i64), b.CreateSExt(v.tilesX, i64)), b.CreateSExt(col, i64));
    }
    llvm::Value* rowAddress(llvm::Value* table, llvm::Value* rowIndex) { return load(i64, b.CreateBitCast(elementPtr(i64, table, rowIndex), bytePtr)); }
    llvm::Value* pixelAt(llvm::Value* rowAddr, llvm::Value* x) {
        llvm::Value* addr = b.CreateAdd(rowAddr, b.CreateMul(b.CreateSExt(x, i64), b.getInt64(4)));
        return load(f32, b.CreateIntToPtr(addr, bytePtr));
    }

    llvm::Value* realConst(llvm::Type* t, double v) {
        return llvm::ConstantFP::get(t, t->getScalarType() == f32 ? static_cast<double>(static_cast<float>(v)) : v);
    }

    // tapIndex() of filters.h: saturating, NaN -> 0, limited to +-2^30.
    // (Lane by lane when floored is a vector.)
    llvm::Value* tapIndex(llvm::Value* floored) {
        llvm::Type* it = intLike(floored);
        llvm::Value* s = b.CreateCall(intrinsic(&M, llvm::Intrinsic::fptosi_sat, {it, floored->getType()}), {floored});
        llvm::Value* hi = llvm::ConstantInt::get(it, std::uint64_t(1 << 30));
        llvm::Value* lo = llvm::ConstantInt::getSigned(it, -(1 << 30));
        return b.CreateSelect(b.CreateICmpSGT(s, hi), hi, b.CreateSelect(b.CreateICmpSLT(s, lo), lo, s));
    }

    // filterWeights() of filters.h, operation for operation. Returns the first tap index.
    // Mirrors filterWeights(). memo: the weights (cubics and sincs) are kept per call site in stack
    // slots with the fraction they were computed for, and computed again only when the fraction's
    // bits change (they depend on nothing else): a translate computes them once per row and call.
    // i32, or a vector of i32 as wide as v.
    llvm::Type* intLike(llvm::Value* v) const {
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(v->getType())) return llvm::FixedVectorType::get(i32, vt->getNumElements());
        return i32;
    }
    // t and u may be vectors (SPMD lanes): every operation then runs lane by lane, the same bits.
    llvm::Value* filterWeightsIR(Filter f, llvm::Type* t, llvm::Value* u, std::vector<llvm::Value*>& w, bool memo = false) {
        w.clear();
        auto c = [&](double v) { return realConst(t, v); };
        if (f == Filter::Impulse) {  // weight 1, NaN at NaN or infinite positions
            llvm::Value* finite = b.CreateFCmpOEQ(b.CreateFSub(u, u), c(0.0));
            w.push_back(b.CreateSelect(finite, c(1.0), llvm::ConstantFP::getNaN(t)));
            return tapIndex(b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, u));
        }
        llvm::Value* tt = b.CreateFSub(u, c(0.5));
        llvm::Value* base = b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, tt);
        llvm::Value* frac = b.CreateFSub(tt, base);
        const int r = filterRadius(f);
        llvm::Value* first = b.CreateAdd(b.CreateSub(tapIndex(base), llvm::ConstantInt::get(intLike(base), std::uint64_t(r))),
                                         llvm::ConstantInt::get(intLike(base), 1));
        if (f == Filter::Bilinear) {
            w.push_back(b.CreateFSub(c(1.0), frac));
            w.push_back(frac);
            return first;
        }
        auto weightsOf = [&](llvm::Value* fr) {
            std::vector<llvm::Value*> out;
            if (isCubic(f)) {
                const CubicCoefficients k = cubicCoefficients(f);
                auto poly = [&](const double* a, llvm::Value* x) {
                    llvm::Value* p = b.CreateFAdd(b.CreateFMul(c(a[0]), x), c(a[1]));
                    p = b.CreateFAdd(b.CreateFMul(p, x), c(a[2]));
                    return b.CreateFAdd(b.CreateFMul(p, x), c(a[3]));
                };
                out.push_back(poly(k.outer, b.CreateFAdd(c(1.0), fr)));
                out.push_back(poly(k.inner, fr));
                out.push_back(poly(k.inner, b.CreateFSub(c(1.0), fr)));
                out.push_back(poly(k.outer, b.CreateFSub(c(2.0), fr)));
                return out;
            }
            const int lobes = sincLobes(f);
            llvm::Value* pfa = b.CreateFMul(c(kPi / double(lobes)), fr);
            llvm::Value* ws = b.CreateUnaryIntrinsic(llvm::Intrinsic::sin, pfa);
            llvm::Value* wc = b.CreateUnaryIntrinsic(llvm::Intrinsic::cos, pfa);
            llvm::Value* sum = nullptr;
            for (int kk = 0; kk < 2 * r; ++kk) {
                const bool below = kk < r;
                const int n = below ? r - 1 - kk : kk - r + 1;
                llvm::Value* x = below ? b.CreateFAdd(c(double(n)), fr) : b.CreateFSub(c(double(n)), fr);
                const bool plus = below ? n % 2 == 0 : n % 2 == 1;
                llvm::Value* sp = c(sincPhase(lobes, n, false));
                llvm::Value* cp = c(sincPhase(lobes, n, true));
                llvm::Value* win = below ? b.CreateFAdd(b.CreateFMul(sp, wc), b.CreateFMul(cp, ws))
                                         : b.CreateFSub(b.CreateFMul(sp, wc), b.CreateFMul(cp, ws));
                llvm::Value* q = b.CreateFDiv(fr, x);
                llvm::Value* m = b.CreateFMul(win, b.CreateFMul(q, q));
                llvm::Value* v = plus ? m : b.CreateFNeg(m);
                out.push_back(v);
                sum = kk == 0 ? v : b.CreateFAdd(sum, v);
            }
            llvm::Value* inv = b.CreateFDiv(c(1.0), sum);
            llvm::Value* at0 = b.CreateFCmpOEQ(fr, c(0.0));
            llvm::Value* at1 = b.CreateFCmpOEQ(fr, c(1.0));
            for (int kk = 0; kk < 2 * r; ++kk) {
                llvm::Value* v = b.CreateFMul(out[std::size_t(kk)], inv);
                v = b.CreateSelect(at1, c(kk == r ? 1.0 : 0.0), v);
                out[std::size_t(kk)] = b.CreateSelect(at0, c(kk == r - 1 ? 1.0 : 0.0), v);
            }
            return out;
        };
        if (!memo) {
            w = weightsOf(frac);
            return first;
        }
        const int taps = 2 * r;
        llvm::Type* bitsTy = t->getScalarType() == f64 ? static_cast<llvm::Type*>(i64) : static_cast<llvm::Type*>(i32);
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(t)) bitsTy = llvm::FixedVectorType::get(bitsTy, vt->getNumElements());
        llvm::Type* arr = llvm::ArrayType::get(t, static_cast<std::uint64_t>(taps));
        llvm::Value *lastBits, *lastW;
        {
            // Once per call: no fraction yet (an all-ones NaN pattern, with NaN weights: what that
            // fraction would give).
            llvm::IRBuilder<> eb(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
            lastBits = eb.CreateAlloca(bitsTy);
            lastW = eb.CreateAlloca(arr);
            eb.CreateStore(llvm::ConstantInt::get(bitsTy, ~std::uint64_t{0}), lastBits);
            for (int k = 0; k < taps; ++k)
                eb.CreateStore(llvm::ConstantFP::getNaN(t), eb.CreateConstInBoundsGEP2_32(arr, lastW, 0, static_cast<unsigned>(k)));
        }
        llvm::Value* bits = b.CreateBitCast(frac, bitsTy);
        auto* miss = llvm::BasicBlock::Create(C, "w.miss", fn_);
        auto* join = llvm::BasicBlock::Create(C, "w.join", fn_);
        llvm::Value* same = b.CreateICmpEQ(bits, b.CreateLoad(bitsTy, lastBits));
        if (same->getType()->isVectorTy()) same = b.CreateAndReduce(same);  // every lane's fraction as last time
        b.CreateCondBr(same, join, miss);
        b.SetInsertPoint(miss);
        const std::vector<llvm::Value*> fresh = weightsOf(frac);
        for (int k = 0; k < taps; ++k) b.CreateStore(fresh[static_cast<std::size_t>(k)], b.CreateConstInBoundsGEP2_32(arr, lastW, 0, static_cast<unsigned>(k)));
        b.CreateStore(bits, lastBits);
        b.CreateBr(join);
        b.SetInsertPoint(join);
        for (int k = 0; k < taps; ++k) w.push_back(b.CreateLoad(t, b.CreateConstInBoundsGEP2_32(arr, lastW, 0, static_cast<unsigned>(k))));
        return first;
    }

    // Filtered read: weights inline; when the footprint lies inside the view, the taps are loads
    // through the row tables (across a tile column seam each tap picks its column's row; at the
    // view's edges the taps clamp). Without a view the reference implementation is called. Both compute exactly what sampleFiltered() computes.
    Comps sampleFiltered(const ir::Inst& I) {
        const int site = I.imm;
        const ir::SampleRef& ref = f_.samples[static_cast<std::size_t>(site)];
        const int n = I.type.components();
        llvm::Type* t = I.type.scalar == Scalar::Double ? f64 : f32;
        const Input& in = inputs_[static_cast<std::size_t>(ref.input)];
        llvm::Value* frame = I.operands.size() > 2 ? operand(I, 2)[0] : frame_;
        const View v = viewLookup(site, in, n, frame);
        std::vector<llvm::Value*> wx, wy;
        llvm::Value* ix0 = filterWeightsIR(ref.filter, t, operand(I, 0)[0], wx, true);
        llvm::Value* iy0 = filterWeightsIR(ref.filter, t, operand(I, 1)[0], wy, true);
        const int taps = filterTaps(ref.filter);
        llvm::Value* ix1 = b.CreateAdd(ix0, b.getInt32(taps - 1));
        llvm::Value* iy1 = b.CreateAdd(iy0, b.getInt32(taps - 1));
        llvm::Value* shift = b.getInt32(image::kTileShift);
        llvm::Value* inside = b.CreateAnd(b.CreateAnd(b.CreateICmpSGE(ix0, v.bx1), b.CreateICmpSLT(ix1, v.bx2)),
                                          b.CreateAnd(b.CreateICmpSGE(iy0, v.by1), b.CreateICmpSLT(iy1, v.by2)));
        // Rows are looked up one by one, so only the columns must share a tile.
        llvm::Value* oneTile = b.CreateICmpEQ(b.CreateAShr(ix0, shift), b.CreateAShr(ix1, shift));
        auto* fast = llvm::BasicBlock::Create(C, "f.fast", fn_);
        auto* slow = llvm::BasicBlock::Create(C, "f.slow", fn_);
        auto* done = llvm::BasicBlock::Create(C, "f.done", fn_);
        // A proven range and this call has the window: when the footprint lies in it (always, unless
        // the position is NaN or the analysis is wrong), the taps are plain loads from the padded
        // copy (edges already clamped), with no row tables and no tile seams.
        llvm::BasicBlock* winEnd = nullptr;
        Comps winValues;
        if (winStride_[static_cast<std::size_t>(site)]) {
            const std::vector<llvm::Value*>& box = winBox_[static_cast<std::size_t>(site)];
            llvm::Value* stride = winStride_[static_cast<std::size_t>(site)];
            llvm::Value* useWin = b.CreateAnd(b.CreateAnd(b.CreateICmpNE(stride, b.getInt64(0)),
                                                          b.CreateAnd(b.CreateICmpSGE(ix0, box[0]), b.CreateICmpSLT(ix1, box[2]))),
                                              b.CreateAnd(b.CreateICmpSGE(iy0, box[1]), b.CreateICmpSLT(iy1, box[3])));
            auto* win = llvm::BasicBlock::Create(C, "f.win", fn_);
            auto* check = llvm::BasicBlock::Create(C, "f.check", fn_);
            b.CreateCondBr(useWin, win, check);
            b.SetInsertPoint(win);
            llvm::Value* rowBytes = b.CreateMul(stride, b.getInt64(4));
            llvm::Value* firstRow = b.CreateMul(b.CreateSExt(iy0, i64), rowBytes);
            for (int c = 0; c < n; ++c) {
                llvm::Value* base = winBase_[static_cast<std::size_t>(site)][static_cast<std::size_t>(c)];
                llvm::Value* acc = nullptr;
                for (int j = 0; j < taps; ++j) {
                    llvm::Value* rowAddr = b.CreateAdd(base, b.CreateAdd(firstRow, b.CreateMul(rowBytes, b.getInt64(j))));
                    llvm::Value* row = nullptr;
                    for (int i = 0; i < taps; ++i) {
                        llvm::Value* p = pixelAt(rowAddr, b.CreateAdd(ix0, b.getInt32(i)));
                        if (t == f64) p = b.CreateFPExt(p, f64);
                        llvm::Value* term = b.CreateFMul(wx[static_cast<std::size_t>(i)], p);
                        row = i == 0 ? term : b.CreateFAdd(row, term);
                    }
                    llvm::Value* term = b.CreateFMul(wy[static_cast<std::size_t>(j)], row);
                    acc = j == 0 ? term : b.CreateFAdd(acc, term);
                }
                // No view, an empty one or a missing channel: +0, as in sampleFiltered.
                llvm::Value* valid = b.CreateAnd(v.nonEmpty, b.CreateICmpSGE(v.channel[static_cast<std::size_t>(c)], b.getInt32(0)));
                winValues.push_back(b.CreateSelect(valid, acc, realConst(t, 0.0)));
            }
            winEnd = b.GetInsertBlock();
            b.CreateBr(done);
            b.SetInsertPoint(check);
        }
        // Inside the view in one tile column: the fast path. Otherwise, with a view (tile seams,
        // edges): taps clamped to the view as in sampleFiltered; the clamped footprint is at most
        // 8 < 256 pixels wide, so it spans at most two tile columns, and each tap picks its
        // column's row. No view, or a NaN position: the reference.
        // Sites with a window leave it only in calls without one (rare) or for NaN positions: no
        // clamped path for them (a 5x5 blur of bilinear taps ran 11% slower with it).
        const bool withClamped = !winStride_[static_cast<std::size_t>(site)];
        auto* clamped = withClamped ? llvm::BasicBlock::Create(C, "f.clamped", fn_) : nullptr;
        if (withClamped) {
            auto* inView = llvm::BasicBlock::Create(C, "f.inview", fn_);
            b.CreateCondBr(b.CreateAnd(inside, oneTile), fast, inView);
            b.SetInsertPoint(inView);
            // NaN positions (NaN weights) take the reference too, so the NaN's bits are its own.
            llvm::Value* ordered = b.CreateFCmpORD(operand(I, 0)[0], operand(I, 1)[0]);
            b.CreateCondBr(b.CreateAnd(v.nonEmpty, ordered), clamped, slow);
        } else {
            b.CreateCondBr(b.CreateAnd(inside, oneTile), fast, slow);
        }

        // Taps through the row tables at columns xs[i] and rows ys[j]; next: per tap, whether it
        // reads the next tile column's row (table entry + 1), or empty for one column.
        auto viewTaps = [&](const std::vector<llvm::Value*>& xs, const std::vector<llvm::Value*>& ys,
                            const std::vector<llvm::Value*>& next) {
            llvm::Value* col = b.CreateSExt(b.CreateSub(b.CreateAShr(xs[0], shift), v.tx1), i64);
            llvm::Value* tilesX = b.CreateSExt(v.tilesX, i64);
            Comps values;
            for (int c = 0; c < n; ++c) {
                llvm::Value* table = v.rowTable[static_cast<std::size_t>(c)];
                llvm::Value* acc = nullptr;
                for (int j = 0; j < taps; ++j) {
                    llvm::Value* index =
                        b.CreateAdd(b.CreateMul(b.CreateSExt(b.CreateSub(ys[static_cast<std::size_t>(j)], v.by1), i64), tilesX), col);
                    llvm::Value* rowAddr = rowAddress(table, index);
                    // The next column's entry only where there is a next column: at the view's
                    // last one, index + 1 is past the end of the table (no tap reads it then, but
                    // the load ran, and faulted when the table ended a page).
                    llvm::Value* nextAddr =
                        next.empty() ? nullptr
                                     : rowAddress(table, b.CreateSelect(b.CreateICmpSLT(b.CreateAdd(col, b.getInt64(1)), tilesX),
                                                                        b.CreateAdd(index, b.getInt64(1)), index));
                    llvm::Value* row = nullptr;
                    for (int i = 0; i < taps; ++i) {
                        llvm::Value* addr = next.empty() ? rowAddr : b.CreateSelect(next[static_cast<std::size_t>(i)], nextAddr, rowAddr);
                        llvm::Value* p = pixelAt(addr, xs[static_cast<std::size_t>(i)]);
                        if (t == f64) p = b.CreateFPExt(p, f64);
                        llvm::Value* term = b.CreateFMul(wx[static_cast<std::size_t>(i)], p);
                        row = i == 0 ? term : b.CreateFAdd(row, term);
                    }
                    llvm::Value* term = b.CreateFMul(wy[static_cast<std::size_t>(j)], row);
                    acc = j == 0 ? term : b.CreateFAdd(acc, term);
                }
                // A missing channel is +0, as in sampleFiltered (not the sign of a weighted zero).
                values.push_back(b.CreateSelect(b.CreateICmpSGE(v.channel[static_cast<std::size_t>(c)], b.getInt32(0)), acc,
                                                realConst(t, 0.0)));
            }
            return values;
        };
        auto tapsFrom = [&](llvm::Value* first, llvm::Value* lo, llvm::Value* hi) {
            std::vector<llvm::Value*> out;
            for (int i = 0; i < taps; ++i) {
                llvm::Value* p = b.CreateAdd(first, b.getInt32(i));
                if (lo) p = b.CreateSelect(b.CreateICmpSLT(p, lo), lo, b.CreateSelect(b.CreateICmpSGT(p, hi), hi, p));
                out.push_back(p);
            }
            return out;
        };

        b.SetInsertPoint(fast);
        const Comps fastValues = viewTaps(tapsFrom(ix0, nullptr, nullptr), tapsFrom(iy0, nullptr, nullptr), {});
        llvm::BasicBlock* fastEnd = b.GetInsertBlock();
        b.CreateBr(done);

        Comps clampedValues;
        llvm::BasicBlock* clampedEnd = nullptr;
        if (withClamped) {
            b.SetInsertPoint(clamped);
            const std::vector<llvm::Value*> xs = tapsFrom(ix0, v.bx1, b.CreateSub(v.bx2, b.getInt32(1)));
            const std::vector<llvm::Value*> ys = tapsFrom(iy0, v.by1, b.CreateSub(v.by2, b.getInt32(1)));
            llvm::Value* seamX = b.CreateShl(b.CreateAdd(b.CreateAShr(xs[0], shift), b.getInt32(1)), shift);
            std::vector<llvm::Value*> next;
            for (llvm::Value* x : xs) next.push_back(b.CreateICmpSGE(x, seamX));
            clampedValues = viewTaps(xs, ys, next);
            clampedEnd = b.GetInsertBlock();
            b.CreateBr(done);
        }

        b.SetInsertPoint(slow);
        const Comps slowValues = sampleFilteredCall(I);
        llvm::BasicBlock* slowEnd = b.GetInsertBlock();
        b.CreateBr(done);

        b.SetInsertPoint(done);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::PHINode* phi = b.CreatePHI(t, 2 + (winEnd ? 1 : 0) + (clampedEnd ? 1 : 0));
            phi->addIncoming(fastValues[static_cast<std::size_t>(c)], fastEnd);
            if (clampedEnd) phi->addIncoming(clampedValues[static_cast<std::size_t>(c)], clampedEnd);
            phi->addIncoming(slowValues[static_cast<std::size_t>(c)], slowEnd);
            if (winEnd) phi->addIncoming(winValues[static_cast<std::size_t>(c)], winEnd);
            r.push_back(phi);
        }
        return r;
    }

    Comps sample(const ir::Inst& I) {
        const int site = I.imm;
        const ir::SampleRef& ref = f_.samples[static_cast<std::size_t>(site)];
        if (ref.filter != Filter::None) return lanes_ ? sampleFilteredLanes(I) : sampleFiltered(I);
        if (!winStride_[static_cast<std::size_t>(site)]) return sampleView(I);
        // A proven range: when this call has the site's window, one load per channel, no clamp.
        const int n = I.type.components();
        llvm::Value* stride = winStride_[static_cast<std::size_t>(site)];
        if (windowsOnly_) {  // the dispatcher checked that the window is there
            // GEPs from a float pointer (not integer addresses): LLVM's access analysis sees that
            // neighbouring x read neighbouring floats.
            llvm::Value* index = b.CreateAdd(b.CreateMul(b.CreateSExt(operand(I, 1)[0], i64), stride), b.CreateSExt(operand(I, 0)[0], i64));
            Comps r;
            for (int c = 0; c < n; ++c) {
                llvm::Value* base = winPtr_[static_cast<std::size_t>(site)][static_cast<std::size_t>(c)];
                auto* l = llvm::cast<llvm::LoadInst>(load(f32, b.CreateGEP(f32, base, index)));
                l->setMetadata(llvm::LLVMContext::MD_access_group, accessGroup_);
                r.push_back(l);
            }
            return r;
        }
        if (lanes_) return sampleWindowLanes(I);
        auto* win = llvm::BasicBlock::Create(C, "s.win", fn_);
        auto* view = llvm::BasicBlock::Create(C, "s.view", fn_);
        auto* done = llvm::BasicBlock::Create(C, "s.wdone", fn_);
        b.CreateCondBr(b.CreateICmpNE(stride, b.getInt64(0)), win, view);
        b.SetInsertPoint(win);
        llvm::Value* index = b.CreateAdd(b.CreateMul(b.CreateSExt(operand(I, 1)[0], i64), stride), b.CreateSExt(operand(I, 0)[0], i64));
        llvm::Value* byteOffset = b.CreateMul(index, b.getInt64(4));
        Comps fast;
        for (int c = 0; c < n; ++c)
            fast.push_back(load(f32, b.CreateIntToPtr(b.CreateAdd(winBase_[static_cast<std::size_t>(site)][static_cast<std::size_t>(c)], byteOffset), bytePtr)));
        b.CreateBr(done);
        b.SetInsertPoint(view);
        const Comps slow = sampleView(I);
        llvm::BasicBlock* viewEnd = b.GetInsertBlock();
        b.CreateBr(done);
        b.SetInsertPoint(done);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::PHINode* phi = b.CreatePHI(f32, 2);
            phi->addIncoming(fast[static_cast<std::size_t>(c)], win);
            phi->addIncoming(slow[static_cast<std::size_t>(c)], viewEnd);
            r.push_back(phi);
        }
        return r;
    }

    // A filtered read with a proven range in an SPMD body (2026-12-10): weights lane by lane (the
    // cubic and sinc ones kept while every lane's fraction stays the same: translates compute
    // them once per row), then, when the row's lanes have footprints one pixel apart on one row
    // inside the call's window (step 1: translates, filtered neighbourhoods), one vector load per
    // tap and channel (masked to the row's pixels at its end). The sums run tap by tap in
    // sampleFiltered's order, lane by lane: the same bits. Otherwise (NaN positions, rounding
    // that breaks the step, idle lanes of a masked body) the reference call per lane. Gathers
    // for the other cases doubled the code (lanczos6: 576 of them) for the rare case.
    Comps sampleFilteredLanes(const ir::Inst& I) {
        const std::size_t site = static_cast<std::size_t>(I.imm);
        const ir::SampleRef& ref = f_.samples[site];
        const int n = I.type.components();
        llvm::Value* stride = winStride_[site];
        // Lane by lane: the whole scalar read (no window this call), or, for lanes outside the
        // window (NaN positions; rare), the reference call per lane: eight inlined copies of the
        // scalar read's paths made compiles 10x longer (translate lanczos6 97 -> 1117 ms).
        auto perLane = [&](bool reference) {
            const int saved = lanes_;
            lanes_ = 0;
            Comps r = reference ? scalarized(I, [&] { return sampleFilteredCall(I); }) : scalarized(I);
            lanes_ = saved;
            return r;
        };
        // Only the step-1 vector version (windows present: the dispatcher checked); a vector body
        // for every step keeps the scalar read per lane (zoomed out its lanes are strided).
        if (!stride || !windowsAtStepOne_) return perLane(false);
        llvm::Type* t = I.type.scalar == Scalar::Double ? f64 : f32;
        auto* vtT = llvm::FixedVectorType::get(t, kLanes);
        auto* vf = llvm::FixedVectorType::get(f32, kLanes);
        auto* vi32 = llvm::FixedVectorType::get(i32, kLanes);
        auto lanesOf = [&](llvm::Value* v) { return v->getType()->isVectorTy() ? v : b.CreateVectorSplat(kLanes, v); };
        const Input& in = inputs_[static_cast<std::size_t>(ref.input)];
        llvm::Value* frame = I.operands.size() > 2 ? operand(I, 2)[0] : frame_;  // uniform (vectorizable)
        const View v = viewLookup(static_cast<int>(site), in, n, frame);
        std::vector<llvm::Value*> wx, wy;
        llvm::Value* ix0 = filterWeightsIR(ref.filter, vtT, lanesOf(operand(I, 0)[0]), wx, true);
        llvm::Value* iy0 = filterWeightsIR(ref.filter, vtT, lanesOf(operand(I, 1)[0]), wy, true);
        const int taps = filterTaps(ref.filter);
        llvm::Value* ix1 = b.CreateAdd(ix0, llvm::ConstantInt::get(vi32, std::uint64_t(taps - 1)));
        llvm::Value* iy1 = b.CreateAdd(iy0, llvm::ConstantInt::get(vi32, std::uint64_t(taps - 1)));
        const std::vector<llvm::Value*>& box = winBox_[site];
        auto splat = [&](llvm::Value* x) { return b.CreateVectorSplat(kLanes, x); };
        llvm::Value* inBox = b.CreateAnd(b.CreateAnd(b.CreateICmpSGE(ix0, splat(box[0])), b.CreateICmpSLT(ix1, splat(box[2]))),
                                         b.CreateAnd(b.CreateICmpSGE(iy0, splat(box[1])), b.CreateICmpSLT(iy1, splat(box[3]))));
        // The row's pixels (masked at its end; every lane in a masked body, whose idle lanes may
        // hold anything: they fall back).
        llvm::Value* rowLanes = curMask_ ? llvm::Constant::getAllOnesValue(llvm::FixedVectorType::get(b.getInt1Ty(), kLanes)) : mask_;
        std::vector<llvm::Constant*> steps;
        for (int l = 0; l < kLanes; ++l) steps.push_back(b.getInt32(static_cast<std::uint32_t>(l)));
        llvm::Value* x0 = b.CreateExtractElement(ix0, std::uint64_t(0));
        llvm::Value* y0 = b.CreateExtractElement(iy0, std::uint64_t(0));
        llvm::Value* ok = b.CreateAnd(b.CreateAnd(inBox, b.CreateICmpEQ(ix0, b.CreateAdd(splat(x0), llvm::ConstantVector::get(steps)))),
                                      b.CreateICmpEQ(iy0, splat(y0)));
        ok = b.CreateOr(ok, b.CreateNot(rowLanes));
        llvm::Value* useWin = b.CreateAnd(b.CreateICmpNE(stride, b.getInt64(0)), b.CreateAndReduce(ok));
        auto* seq = llvm::BasicBlock::Create(C, "fv.seq", fn_);
        auto* lanes = llvm::BasicBlock::Create(C, "fv.lanes", fn_);
        auto* done = llvm::BasicBlock::Create(C, "fv.done", fn_);
        b.CreateCondBr(useWin, seq, lanes);

        b.SetInsertPoint(seq);
        Comps seqValues;
        {
            llvm::Value* zero = llvm::Constant::getNullValue(vf);
            llvm::Value* first = b.CreateAdd(b.CreateMul(b.CreateSExt(y0, i64), stride), b.CreateSExt(x0, i64));
            for (int c = 0; c < n; ++c) {
                llvm::Value* acc = nullptr;
                for (int j = 0; j < taps; ++j) {
                    llvm::Value* row = nullptr;
                    for (int i = 0; i < taps; ++i) {
                        llvm::Value* index = b.CreateAdd(first, b.CreateAdd(b.CreateMul(stride, b.getInt64(j)), b.getInt64(i)));
                        llvm::Value* ptr = b.CreateBitCast(b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], index), ptrTo(vf));
                        llvm::Value* p = b.CreateMaskedLoad(vf, ptr, llvm::Align(4), rowLanes, zero);
                        if (t == f64) p = b.CreateFPExt(p, vtT);
                        llvm::Value* term = b.CreateFMul(wx[static_cast<std::size_t>(i)], p);
                        row = i == 0 ? term : b.CreateFAdd(row, term);
                    }
                    llvm::Value* term = b.CreateFMul(wy[static_cast<std::size_t>(j)], row);
                    acc = j == 0 ? term : b.CreateFAdd(acc, term);
                }
                // No view, an empty one or a missing channel: +0, as in sampleFiltered.
                llvm::Value* valid = b.CreateAnd(v.nonEmpty, b.CreateICmpSGE(v.channel[static_cast<std::size_t>(c)], b.getInt32(0)));
                seqValues.push_back(b.CreateSelect(valid, acc, llvm::Constant::getNullValue(vtT)));
            }
        }
        llvm::BasicBlock* seqEnd = b.GetInsertBlock();
        b.CreateBr(done);

        b.SetInsertPoint(lanes);
        const Comps laneValues = perLane(true);
        llvm::BasicBlock* lanesEnd = b.GetInsertBlock();
        b.CreateBr(done);

        b.SetInsertPoint(done);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::PHINode* phi = b.CreatePHI(vtT, 2);
            phi->addIncoming(seqValues[static_cast<std::size_t>(c)], seqEnd);
            phi->addIncoming(laneValues[static_cast<std::size_t>(c)], lanesEnd);
            r.push_back(phi);
        }
        return r;
    }

    // An exact read with a proven range in an SPMD body (2026-12-08): with the call's window, the
    // lanes' positions are clamped into it (a no-op for the lanes that are pixels of this block:
    // the range analysis proved them; idle lanes of a masked body may hold anything) and read as
    // one vector load per channel when they are consecutive (step 1, a whole chunk), else
    // gathered. Without a window, lane by lane through the view.
    Comps sampleWindowLanes(const ir::Inst& I) {
        const std::size_t site = static_cast<std::size_t>(I.imm);
        const int n = I.type.components();
        auto* vf = llvm::FixedVectorType::get(f32, kLanes);
        auto* vi64 = llvm::FixedVectorType::get(i64, kLanes);
        llvm::Value* stride = winStride_[site];
        if (windowsAtStepOne_) return windowLanesAtStepOne(I);
        auto* win = llvm::BasicBlock::Create(C, "v.win", fn_);
        auto* seq = llvm::BasicBlock::Create(C, "v.seq", fn_);
        auto* gather = llvm::BasicBlock::Create(C, "v.gather", fn_);
        auto* view = llvm::BasicBlock::Create(C, "v.view", fn_);
        auto* done = llvm::BasicBlock::Create(C, "v.wdone", fn_);
        b.CreateCondBr(b.CreateICmpNE(stride, b.getInt64(0)), win, view);

        b.SetInsertPoint(win);
        const std::vector<llvm::Value*>& box = winBox_[site];
        auto clampLanes = [&](llvm::Value* v, llvm::Value* lo, llvm::Value* end) {
            if (!v->getType()->isVectorTy()) v = b.CreateVectorSplat(kLanes, v);
            llvm::Value* l = b.CreateVectorSplat(kLanes, lo);
            llvm::Value* h = b.CreateVectorSplat(kLanes, b.CreateSub(end, b.getInt32(1)));
            v = b.CreateSelect(b.CreateICmpSLT(v, l), l, v);
            return b.CreateSelect(b.CreateICmpSGT(v, h), h, v);
        };
        llvm::Value* xs = clampLanes(operand(I, 0)[0], box[0], box[2]);
        llvm::Value* ys = clampLanes(operand(I, 1)[0], box[1], box[3]);
        llvm::Value* index = b.CreateAdd(b.CreateMul(b.CreateSExt(ys, vi64), b.CreateVectorSplat(kLanes, stride)), b.CreateSExt(xs, vi64));
        llvm::Value* first = b.CreateExtractElement(index, std::uint64_t(0));
        std::vector<llvm::Constant*> steps;
        for (int l = 0; l < kLanes; ++l) steps.push_back(b.getInt64(static_cast<std::uint64_t>(l)));
        llvm::Value* consecutive =
            b.CreateAndReduce(b.CreateICmpEQ(index, b.CreateAdd(b.CreateVectorSplat(kLanes, first), llvm::ConstantVector::get(steps))));
        // Lanes step pixels apart (sampled renders, consecutive samples of a row): steps 2 and 4
        // load the span as step vectors (the last masked to what the lanes need, so nothing past
        // the window is touched) and keep every step-th float.
        auto* strided = llvm::BasicBlock::Create(C, "v.strided", fn_);
        auto* s2 = llvm::BasicBlock::Create(C, "v.s2", fn_);
        auto* s4 = llvm::BasicBlock::Create(C, "v.s4", fn_);
        b.CreateCondBr(consecutive, seq, strided);
        b.SetInsertPoint(strided);
        {
            llvm::Value* step64 = b.CreateSExt(step_, i64);
            llvm::Value* expect = b.CreateAdd(b.CreateVectorSplat(kLanes, first),
                                              b.CreateMul(llvm::ConstantVector::get(steps), b.CreateVectorSplat(kLanes, step64)));
            llvm::Value* even = b.CreateAndReduce(b.CreateICmpEQ(index, expect));
            auto* pick = llvm::BasicBlock::Create(C, "v.pick", fn_);
            b.CreateCondBr(even, pick, gather);
            b.SetInsertPoint(pick);
            llvm::SwitchInst* sw = b.CreateSwitch(step_, gather, 2);
            sw->addCase(b.getInt32(2), s2);
            sw->addCase(b.getInt32(4), s4);
        }
        auto stridedLoads = [&](int s) {
            Comps values;
            std::vector<llvm::Constant*> lastMask;
            for (int l = 0; l < kLanes; ++l) lastMask.push_back(b.getInt1(l < kLanes + 1 - s));
            llvm::Value* tail = llvm::ConstantVector::get(lastMask);
            for (int c = 0; c < n; ++c) {
                std::vector<llvm::Value*> parts;
                for (int k = 0; k < s; ++k) {
                    llvm::Value* p = b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], b.CreateAdd(first, b.getInt64(8 * k)));
                    p = b.CreateBitCast(p, ptrTo(vf));
                    parts.push_back(k + 1 < s ? static_cast<llvm::Value*>(b.CreateAlignedLoad(vf, p, llvm::Align(4)))
                                              : b.CreateMaskedLoad(vf, p, llvm::Align(4), tail, llvm::Constant::getNullValue(vf)));
                }
                // Every s-th float of the concatenated parts, as pairs of vectors.
                std::vector<int> pickIdx;
                if (s == 2) {
                    for (int l = 0; l < kLanes; ++l) pickIdx.push_back(2 * l);
                    values.push_back(b.CreateShuffleVector(parts[0], parts[1], pickIdx));
                } else {
                    // Parts 0, 1 give lanes 0-3 (floats 0, 4, 8, 12), parts 2, 3 lanes 4-7.
                    std::vector<int> both;
                    std::vector<int> half{0, 4, 8, 12, 0, 4, 8, 12};
                    llvm::Value* a = b.CreateShuffleVector(parts[0], parts[1], half);
                    llvm::Value* c2 = b.CreateShuffleVector(parts[2], parts[3], half);
                    for (int l = 0; l < kLanes; ++l) both.push_back(l < 4 ? l : kLanes + l - 4);
                    values.push_back(b.CreateShuffleVector(a, c2, both));
                }
            }
            b.CreateBr(done);
            return values;
        };
        b.SetInsertPoint(s2);
        const Comps s2Values = stridedLoads(2);
        b.SetInsertPoint(s4);
        const Comps s4Values = stridedLoads(4);

        b.SetInsertPoint(seq);
        Comps seqValues;
        for (int c = 0; c < n; ++c) {
            llvm::Value* p = b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], first);
            seqValues.push_back(b.CreateAlignedLoad(vf, b.CreateBitCast(p, ptrTo(vf)), llvm::Align(4)));
        }
        b.CreateBr(done);

        b.SetInsertPoint(gather);
        Comps gatherValues;
        llvm::Value* all = llvm::Constant::getAllOnesValue(llvm::FixedVectorType::get(b.getInt1Ty(), kLanes));
        for (int c = 0; c < n; ++c) {
            llvm::Value* ptrs = b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], index);
            gatherValues.push_back(b.CreateMaskedGather(vf, ptrs, llvm::Align(4), all));
        }
        b.CreateBr(done);

        b.SetInsertPoint(view);
        const int saved = lanes_;
        lanes_ = 0;
        const Comps viewValues = scalarized(I);
        lanes_ = saved;
        llvm::BasicBlock* viewEnd = b.GetInsertBlock();
        b.CreateBr(done);

        b.SetInsertPoint(done);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::PHINode* phi = b.CreatePHI(vf, 5);
            phi->addIncoming(seqValues[static_cast<std::size_t>(c)], seq);
            phi->addIncoming(s2Values[static_cast<std::size_t>(c)], s2);
            phi->addIncoming(s4Values[static_cast<std::size_t>(c)], s4);
            phi->addIncoming(gatherValues[static_cast<std::size_t>(c)], gather);
            phi->addIncoming(viewValues[static_cast<std::size_t>(c)], viewEnd);
            r.push_back(phi);
        }
        return r;
    }

    // Lane 0's x when v is X plus or minus values that are the same for every lane (scalars in
    // the vector body), else null.
    llvm::Value* laneZeroX(ir::ValueId v, int depth = 0) {
        const ir::Inst& I = f_[v];
        if (I.op == Op::Builtin && static_cast<BuiltinVar>(I.imm) == BuiltinVar::X) return x_;
        if (depth > 8 || (I.op != Op::Add && I.op != Op::Sub) || I.type != Type::intType()) return nullptr;
        auto scalar = [&](ir::ValueId o) -> llvm::Value* {
            const Comps& c = vals_[o];
            return c.size() == 1 && c[0] && !c[0]->getType()->isVectorTy() ? c[0] : nullptr;
        };
        if (llvm::Value* l = laneZeroX(I.operands[0], depth + 1))
            if (llvm::Value* r = scalar(I.operands[1])) return I.op == Op::Add ? b.CreateAdd(l, r) : b.CreateSub(l, r);
        if (I.op == Op::Add)
            if (llvm::Value* r = laneZeroX(I.operands[1], depth + 1))
                if (llvm::Value* l = scalar(I.operands[0])) return b.CreateAdd(l, r);
        return nullptr;
    }
    // sampleWindowLanes in the step-1 vector version: the window is there, lanes are consecutive
    // except in a row's partial last chunk or at data-dependent positions (gathered).
    Comps windowLanesAtStepOne(const ir::Inst& I) {
        const std::size_t site = static_cast<std::size_t>(I.imm);
        const int n = I.type.components();
        auto* vf = llvm::FixedVectorType::get(f32, kLanes);
        // x = X + (a value every lane shares) and y the same for every lane (s(x + i, y + j) in
        // loops over uniform counters): lane l reads lane 0's address + l, the window holds every
        // pixel's reads (proven), so one load per channel with no check, clamp or gather; masked
        // to the row's pixels (a partial last chunk's other lanes get 0 and are never stored).
        if (!curMask_) {
            llvm::Value* x0 = laneZeroX(I.operands[0]);
            llvm::Value* y = vals_[I.operands[1]][0];
            if (x0 && !y->getType()->isVectorTy()) {
                llvm::Value* first = b.CreateAdd(b.CreateMul(b.CreateSExt(y, i64), winStride_[site]), b.CreateSExt(x0, i64));
                llvm::Value* zero = llvm::Constant::getNullValue(vf);
                auto* whole = llvm::BasicBlock::Create(C, "v1.whole", fn_);
                auto* part = llvm::BasicBlock::Create(C, "v1.part", fn_);
                auto* done = llvm::BasicBlock::Create(C, "v1.adone", fn_);
                b.CreateCondBr(full_, whole, part);
                Comps w, pt;
                b.SetInsertPoint(whole);
                for (int c = 0; c < n; ++c) {
                    llvm::Value* p = b.CreateBitCast(b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], first), ptrTo(vf));
                    w.push_back(b.CreateAlignedLoad(vf, p, llvm::Align(4)));
                }
                b.CreateBr(done);
                b.SetInsertPoint(part);
                for (int c = 0; c < n; ++c) {
                    llvm::Value* p = b.CreateBitCast(b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], first), ptrTo(vf));
                    pt.push_back(b.CreateMaskedLoad(vf, p, llvm::Align(4), mask_, zero));
                }
                b.CreateBr(done);
                b.SetInsertPoint(done);
                Comps r;
                for (int c = 0; c < n; ++c) {
                    llvm::PHINode* phi = b.CreatePHI(vf, 2);
                    phi->addIncoming(w[static_cast<std::size_t>(c)], whole);
                    phi->addIncoming(pt[static_cast<std::size_t>(c)], part);
                    r.push_back(phi);
                }
                return r;
            }
        }
        auto* vi64 = llvm::FixedVectorType::get(i64, kLanes);
        const std::vector<llvm::Value*>& box = winBox_[site];
        auto clampLanes = [&](llvm::Value* v, llvm::Value* lo, llvm::Value* end) {
            if (!v->getType()->isVectorTy()) v = b.CreateVectorSplat(kLanes, v);
            llvm::Value* l = b.CreateVectorSplat(kLanes, lo);
            llvm::Value* h = b.CreateVectorSplat(kLanes, b.CreateSub(end, b.getInt32(1)));
            v = b.CreateSelect(b.CreateICmpSLT(v, l), l, v);
            return b.CreateSelect(b.CreateICmpSGT(v, h), h, v);
        };
        llvm::Value* xs = clampLanes(operand(I, 0)[0], box[0], box[2]);
        llvm::Value* ys = clampLanes(operand(I, 1)[0], box[1], box[3]);
        llvm::Value* index =
            b.CreateAdd(b.CreateMul(b.CreateSExt(ys, vi64), b.CreateVectorSplat(kLanes, winStride_[site])), b.CreateSExt(xs, vi64));
        llvm::Value* first = b.CreateExtractElement(index, std::uint64_t(0));
        std::vector<llvm::Constant*> steps;
        for (int l = 0; l < kLanes; ++l) steps.push_back(b.getInt64(static_cast<std::uint64_t>(l)));
        llvm::Value* consecutive =
            b.CreateAndReduce(b.CreateICmpEQ(index, b.CreateAdd(b.CreateVectorSplat(kLanes, first), llvm::ConstantVector::get(steps))));
        auto* seq = llvm::BasicBlock::Create(C, "v1.seq", fn_);
        auto* gather = llvm::BasicBlock::Create(C, "v1.gather", fn_);
        auto* done = llvm::BasicBlock::Create(C, "v1.done", fn_);
        b.CreateCondBr(consecutive, seq, gather);
        b.SetInsertPoint(seq);
        Comps seqValues, gatherValues;
        for (int c = 0; c < n; ++c) {
            llvm::Value* p = b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], first);
            seqValues.push_back(b.CreateAlignedLoad(vf, b.CreateBitCast(p, ptrTo(vf)), llvm::Align(4)));
        }
        b.CreateBr(done);
        b.SetInsertPoint(gather);
        llvm::Value* all = llvm::Constant::getAllOnesValue(llvm::FixedVectorType::get(b.getInt1Ty(), kLanes));
        for (int c = 0; c < n; ++c)
            gatherValues.push_back(b.CreateMaskedGather(vf, b.CreateGEP(f32, winPtr_[site][static_cast<std::size_t>(c)], index), llvm::Align(4), all));
        b.CreateBr(done);
        b.SetInsertPoint(done);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::PHINode* phi = b.CreatePHI(vf, 2);
            phi->addIncoming(seqValues[static_cast<std::size_t>(c)], seq);
            phi->addIncoming(gatherValues[static_cast<std::size_t>(c)], gather);
            r.push_back(phi);
        }
        return r;
    }

    // Exact read through the view: clamp, row table, pixel.
    Comps sampleView(const ir::Inst& I) {
        const int site = I.imm;
        const ir::SampleRef& ref = f_.samples[static_cast<std::size_t>(site)];
        const int n = I.type.components();
        const Input& in = inputs_[static_cast<std::size_t>(ref.input)];
        llvm::Value* x = operand(I, 0)[0];
        llvm::Value* y = operand(I, 1)[0];
        llvm::Value* frame = I.operands.size() > 2 ? operand(I, 2)[0] : frame_;
        llvm::Value* zero = llvm::ConstantFP::get(f32, 0.0);
        const View view = viewLookup(site, in, n, frame);
        llvm::Value *bx1 = view.bx1, *by1 = view.by1, *bx2 = view.bx2, *by2 = view.by2;
        const std::vector<llvm::Value*>& channelIndex = view.channel;
        llvm::Value* nonEmpty = view.nonEmpty;

        auto* pixel = llvm::BasicBlock::Create(C, "s.px", fn_);
        auto* done = llvm::BasicBlock::Create(C, "s.done", fn_);
        llvm::BasicBlock* before = b.GetInsertBlock();
        b.CreateCondBr(nonEmpty, pixel, done);

        b.SetInsertPoint(pixel);
        auto clampTo = [&](llvm::Value* p, llvm::Value* lo, llvm::Value* hi) {
            llvm::Value* last = b.CreateSub(hi, b.getInt32(1));
            return b.CreateSelect(b.CreateICmpSLT(p, lo), lo, b.CreateSelect(b.CreateICmpSGT(p, last), last, p));
        };
        llvm::Value* cx = clampTo(x, bx1, bx2);
        llvm::Value* cy = clampTo(y, by1, by2);
        llvm::Value* rowIndex = rowIndexAt(view, cx, cy);
        Comps values;
        for (int c = 0; c < n; ++c) {  // a missing channel (-1) reads another channel's table, then 0
            llvm::Value* p = pixelAt(rowAddress(view.rowTable[static_cast<std::size_t>(c)], rowIndex), cx);
            values.push_back(b.CreateSelect(b.CreateICmpSGE(channelIndex[static_cast<std::size_t>(c)], b.getInt32(0)), p, zero));
        }
        llvm::BasicBlock* last = b.GetInsertBlock();
        b.CreateBr(done);

        b.SetInsertPoint(done);
        Comps r;
        for (int c = 0; c < n; ++c) {
            llvm::PHINode* phi = b.CreatePHI(f32, 2);
            phi->addIncoming(zero, before);
            phi->addIncoming(values[static_cast<std::size_t>(c)], last);
            r.push_back(phi);
        }
        return r;
    }

    // splat(px, py, value, weight, filter), as splatInto() in filters.cpp: non-finite positions are
    // dropped; weights inline; when the footprint lies inside the target, unrolled load-add-store
    // per tap (j-major, then i; channels 0..3, then the weight); otherwise the reference call.
    // Accumulator loads are not invariant: the kernel writes them.
    void splat(const ir::Inst& I) {
        const bool dbl = kindOf(I.operands[0]) == Scalar::Double;
        const bool depth = (I.imm & ir::kSplatDepth) != 0;
        llvm::Type* t = dbl ? f64 : f32;
        const auto filter = static_cast<Filter>(ir::splatFilter(I.imm));
        llvm::Value* px = operand(I, 0)[0];
        llvm::Value* py = operand(I, 1)[0];
        llvm::Value* inf = llvm::ConstantFP::getInfinity(t);
        llvm::Value* go = b.CreateAnd(b.CreateFCmpOLT(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, px), inf),
                                      b.CreateFCmpOLT(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, py), inf));
        llvm::Value* z = nullptr;
        if (depth) {  // a NaN or infinite depth drops the splat
            z = operand(I, 3)[0];
            go = b.CreateAnd(go, b.CreateFCmpOLT(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, z), llvm::ConstantFP::getInfinity(f64)));
        } else {  // without depth there is nothing to do in the depth pass
            go = b.CreateAnd(go, b.CreateICmpNE(splatPass_, b.getInt32(0)));
        }
        auto* check = llvm::BasicBlock::Create(C, "sp.check", fn_);
        auto* body = llvm::BasicBlock::Create(C, "sp.body", fn_);
        auto* slow = llvm::BasicBlock::Create(C, "sp.slow", fn_);
        auto* done = llvm::BasicBlock::Create(C, "sp.done", fn_);
        b.CreateCondBr(go, check, done);
        // Recording (threaded scatter: an empty target): compact records stored here, the rest
        // through the call, no weights.
        b.SetInsertPoint(check);
        const std::size_t nvals = I.operands.size() - 4;
        if (nvals <= 4 && (ir::splatRecordLayout(f_) == 1 || (!dbl && !depth))) {
            auto* record = llvm::BasicBlock::Create(C, "sp.rec", fn_);
            b.CreateCondBr(b.CreateICmpSGE(accX1_, accX2_), record, body);
            b.SetInsertPoint(record);
            recordInline(I, filter, slow, done);
        } else {
            b.CreateCondBr(b.CreateICmpSGE(accX1_, accX2_), slow, body);
        }

        b.SetInsertPoint(body);
        std::vector<llvm::Value*> wx, wy;
        llvm::Value* ix0 = filterWeightsIR(filter, t, px, wx, true);
        llvm::Value* iy0 = filterWeightsIR(filter, t, py, wy, true);
        const int taps = filterTaps(filter);
        llvm::Value* inside =
            b.CreateAnd(b.CreateAnd(b.CreateICmpSGE(ix0, accX1_), b.CreateICmpSLT(b.CreateAdd(ix0, b.getInt32(taps - 1)), accX2_)),
                        b.CreateAnd(b.CreateICmpSGE(iy0, accY1_), b.CreateICmpSLT(b.CreateAdd(iy0, b.getInt32(taps - 1)), accY2_)));
        auto offsetOf = [&](llvm::Value* base, int i, int j) {
            return b.CreateAdd(base, b.CreateAdd(b.CreateMul(accStride_, b.getInt64(j)), b.getInt64(i)));
        };
        auto planePtr = [&](llvm::Value* plane, llvm::Value* o) { return b.CreateBitCast(elementPtr(f64, plane, o), ptrTo(f64)); };
        auto tapWeight = [&](int i, int j) { return b.CreateFMul(wx[static_cast<std::size_t>(i)], wy[static_cast<std::size_t>(j)]); };

        auto* accumulate = llvm::BasicBlock::Create(C, "sp.acc", fn_);
        if (depth) {
            // Depth pass: every tap with w > 0 keeps the smallest z.
            auto* depthFast = llvm::BasicBlock::Create(C, "sp.zfast", fn_);
            auto* depthPass = llvm::BasicBlock::Create(C, "sp.zpass", fn_);
            b.CreateCondBr(b.CreateICmpEQ(splatPass_, b.getInt32(0)), depthPass, accumulate);
            b.SetInsertPoint(depthPass);
            b.CreateCondBr(inside, depthFast, slow);
            b.SetInsertPoint(depthFast);
            llvm::Value* base = b.CreateAdd(b.CreateMul(b.CreateSExt(b.CreateSub(iy0, accY1_), i64), accStride_),
                                            b.CreateSExt(b.CreateSub(ix0, accX1_), i64));
            for (int j = 0; j < taps; ++j)
                for (int i = 0; i < taps; ++i) {
                    llvm::Value* p = planePtr(zNear_, offsetOf(base, i, j));
                    llvm::Value* old = b.CreateLoad(f64, p);
                    llvm::Value* claim = b.CreateAnd(b.CreateFCmpOGT(tapWeight(i, j), llvm::ConstantFP::get(t, 0.0)), b.CreateFCmpOLT(z, old));
                    b.CreateStore(b.CreateSelect(claim, z, old), p);
                }
            b.CreateBr(done);
        } else {
            b.CreateBr(accumulate);
        }

        // Accumulate pass.
        b.SetInsertPoint(accumulate);
        auto* fast = llvm::BasicBlock::Create(C, "sp.fast", fn_);
        b.CreateCondBr(inside, fast, slow);
        b.SetInsertPoint(fast);
        llvm::Value* base = b.CreateAdd(b.CreateMul(b.CreateSExt(b.CreateSub(iy0, accY1_), i64), accStride_),
                                        b.CreateSExt(b.CreateSub(ix0, accX1_), i64));
        const std::size_t nv = I.operands.size() - 4;
        llvm::Value* weight = operand(I, 2)[0];
        auto acceptAt = [&](llvm::Value* o) -> llvm::Value* {  // depth test: a hidden tap leaves the accumulators as they are
            if (!depth) return nullptr;
            llvm::Value* zn = b.CreateLoad(f64, planePtr(zNear_, o));
            return b.CreateFCmpOLE(z, b.CreateFAdd(zn, b.CreateFMul(depthTolerance_, b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, zn))));
        };
        auto add = [&](llvm::Value* plane, llvm::Value* o, llvm::Value* v, llvm::Value* accept) {
            llvm::Value* p = planePtr(plane, o);
            llvm::Value* old = b.CreateLoad(f64, p);
            llvm::Value* sum = b.CreateFAdd(old, v);
            b.CreateStore(accept ? b.CreateSelect(accept, sum, old) : sum, p);
        };
        std::vector<llvm::Value*> wds;  // per tap, j-major
        for (int j = 0; j < taps; ++j)
            for (int i = 0; i < taps; ++i) {
                llvm::Value* w = tapWeight(i, j);
                llvm::Value* o = offsetOf(base, i, j);
                llvm::Value* accept = acceptAt(o);
                if (!dbl) w = b.CreateFPExt(w, f64);
                llvm::Value* wd = b.CreateFMul(w, weight);
                wds.push_back(wd);
                for (std::size_t c = 0; c < nv; ++c) add(accum_[c], o, b.CreateFMul(wd, operand(I, 4 + c)[0]), accept);
                add(weightAcc_, o, wd, accept);
            }
        // The pass channels (the source pixel's other channels, a count known per call): a loop
        // over them around the taps.
        {
            auto* head = llvm::BasicBlock::Create(C, "sp.pass", fn_);
            auto* loop = llvm::BasicBlock::Create(C, "sp.passk", fn_);
            auto* after = llvm::BasicBlock::Create(C, "sp.passdone", fn_);
            llvm::Value* srcOff = b.CreateAdd(b.CreateMul(b.CreateSExt(b.CreateSub(y_, passY1_), i64), passStride_),
                                              b.CreateSExt(b.CreateSub(x_, passX1_), i64));
            llvm::BasicBlock* from = b.GetInsertBlock();
            b.CreateBr(head);
            b.SetInsertPoint(head);
            llvm::PHINode* k = b.CreatePHI(i32, 2, "k");
            k->addIncoming(b.getInt32(0), from);
            b.CreateCondBr(b.CreateICmpSLT(k, numPass_), loop, after);
            b.SetInsertPoint(loop);
            llvm::Value* src = element(bytePtr, passPlanes_, b.CreateSExt(k, i64));
            llvm::Value* v = b.CreateFPExt(b.CreateLoad(f32, b.CreateBitCast(elementPtr(f32, src, srcOff), ptrTo(f32))), f64);
            llvm::Value* plane = b.CreateLoad(bytePtr, b.CreateInBoundsGEP(bytePtr, b.CreateBitCast(accArr_, ptrTo(bytePtr)),
                                                                            b.CreateSExt(b.CreateAdd(k, b.getInt32(int(nv))), i64)));
            std::size_t tap = 0;
            for (int j = 0; j < taps; ++j)
                for (int i = 0; i < taps; ++i) {
                    llvm::Value* o = offsetOf(base, i, j);
                    add(plane, o, b.CreateFMul(wds[tap++], v), acceptAt(o));
                }
            k->addIncoming(b.CreateAdd(k, b.getInt32(1)), b.GetInsertBlock());
            b.CreateBr(head);
            b.SetInsertPoint(after);
        }
        b.CreateBr(done);

        b.SetInsertPoint(slow);
        splatCall(I);
        b.CreateBr(done);
        b.SetInsertPoint(done);
    }

    // A write recorded as recordSplat (kernel_args.cpp) does for a compact record (2026-12-10),
    // without the call: a SplatRecord (float positions, no depth) or, in kernels with double or
    // depth-tested writes, a SplatRecordD (double positions and depth); 4 values (rgba, no pass
    // channels) and a weight that floats hold exactly; the bins its footprint may touch counted.
    // Anything else (more channels, a value or weight a float doesn't hold, NaN included, a full
    // buffer) takes the call.
    void recordInline(const ir::Inst& I, Filter filter, llvm::BasicBlock* slow, llvm::BasicBlock* done) {
        const std::size_t nv = I.operands.size() - 4;
        llvm::Value* sink = field(bytePtr, args_, off::splatSink);
        auto sinkField = [&](llvm::Type* ty, int64_t o) {  // not invariant: records are added during the call
            return b.CreateLoad(ty, b.CreateBitCast(b.CreateConstInBoundsGEP1_64(i8, sink, static_cast<std::uint64_t>(o)), ptrTo(ty)));
        };
        auto exact = [&](llvm::Value* d) { return b.CreateFCmpOEQ(b.CreateFPExt(b.CreateFPTrunc(d, f32), f64), d); };
        llvm::Value* weight = operand(I, 2)[0];
        llvm::Value* size = sinkField(i64, off::sinkSize);
        llvm::Value* ok = b.CreateICmpSLT(size, sinkField(i64, off::sinkCapacity));
        // Every write adds rgba (sema), so a compact record has no room for pass channels.
        ok = b.CreateAnd(ok, b.CreateICmpEQ(numPass_, b.getInt32(0)));
        ok = b.CreateAnd(ok, exact(weight));
        for (std::size_t c = 0; c < nv; ++c) ok = b.CreateAnd(ok, exact(operand(I, 4 + c)[0]));
        auto* store = llvm::BasicBlock::Create(C, "sp.store", fn_);
        b.CreateCondBr(ok, store, slow);
        b.SetInsertPoint(store);
        // SplatRecord (layout 0) or SplatRecordD (layout 1): where the values start.
        const bool wide = ir::splatRecordLayout(f_) == 1;
        const int64_t valuesAt = wide ? 24 : 8;
        llvm::Value* rec = b.CreateInBoundsGEP(i8, sinkField(bytePtr, off::sinkRecords), b.CreateMul(size, b.getInt64(wide ? 56 : 36)));
        auto put = [&](llvm::Value* base, int64_t o, llvm::Value* v) {
            b.CreateStore(v, b.CreateBitCast(b.CreateConstInBoundsGEP1_64(i8, base, static_cast<std::uint64_t>(o)), ptrTo(v->getType())));
        };
        llvm::Value* px = operand(I, 0)[0];
        llvm::Value* py = operand(I, 1)[0];
        const bool isFloat = px->getType() == f32;
        if (wide) {
            put(rec, 0, isFloat ? b.CreateFPExt(px, f64) : px);
            put(rec, 8, isFloat ? b.CreateFPExt(py, f64) : py);
            put(rec, 16, operand(I, 3)[0]);  // z (as passed: the call gets it too)
            put(rec, 40, b.CreateFPTrunc(weight, f32));
            put(rec, 44, b.getInt32(-1));
            put(rec, 48, b.getInt16(static_cast<std::uint16_t>(filter)));
            put(rec, 50, b.getInt8((I.imm & ir::kSplatDepth) != 0 ? 1 : 0));
            put(rec, 51, b.getInt8(isFloat ? 1 : 0));
        } else {
            put(rec, 0, px);
            put(rec, 4, py);
            put(rec, 24, b.CreateFPTrunc(weight, f32));
            put(rec, 28, b.getInt32(-1));
            put(rec, 32, b.getInt32(static_cast<int>(filter)));
        }
        for (std::size_t c = 0; c < nv; ++c) put(rec, valuesAt + 4 * static_cast<int64_t>(c), b.CreateFPTrunc(operand(I, 4 + c)[0], f32));
        // Bins, conservatively, as recordSplat: the footprint's pixels [floor(p) - reach,
        // floor(p) + reach] clipped to the target, in bins of 2^binShift.
        llvm::Value* dx = isFloat ? b.CreateFPExt(px, f64) : px;
        llvm::Value* dy = isFloat ? b.CreateFPExt(py, f64) : py;
        llvm::Value* big = llvm::ConstantFP::get(f64, 1e9);
        llvm::Value* near = b.CreateAnd(b.CreateFCmpOLT(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, dx), big),
                                        b.CreateFCmpOLT(b.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, dy), big));
        llvm::Value* binsPtr = b.CreateInBoundsGEP(i8, sinkField(bytePtr, off::sinkBins), b.CreateMul(size, b.getInt64(8)));
        auto* clipped = llvm::BasicBlock::Create(C, "sp.recclip", fn_);
        auto* none = llvm::BasicBlock::Create(C, "sp.recnone", fn_);
        auto* count = llvm::BasicBlock::Create(C, "sp.reccount", fn_);
        auto* finish = llvm::BasicBlock::Create(C, "sp.recdone", fn_);
        b.CreateCondBr(near, clipped, none);
        b.SetInsertPoint(clipped);
        const int reach = filterRadius(filter) + 1;
        llvm::Value* fx = b.CreateFPToSI(b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, dx), i32);
        llvm::Value* fy = b.CreateFPToSI(b.CreateUnaryIntrinsic(llvm::Intrinsic::floor, dy), i32);
        auto smax = [&](llvm::Value* a, llvm::Value* c) { return b.CreateSelect(b.CreateICmpSGT(a, c), a, c); };
        auto smin = [&](llvm::Value* a, llvm::Value* c) { return b.CreateSelect(b.CreateICmpSLT(a, c), a, c); };
        llvm::Value* one = b.getInt32(1);
        llvm::Value* x1 = smax(b.CreateSub(fx, b.getInt32(reach)), sinkField(i32, off::sinkTx1));
        llvm::Value* y1 = smax(b.CreateSub(fy, b.getInt32(reach)), sinkField(i32, off::sinkTy1));
        llvm::Value* x2 = smin(b.CreateAdd(fx, b.getInt32(reach)), b.CreateSub(sinkField(i32, off::sinkTx2), one));
        llvm::Value* y2 = smin(b.CreateAdd(fy, b.getInt32(reach)), b.CreateSub(sinkField(i32, off::sinkTy2), one));
        b.CreateCondBr(b.CreateAnd(b.CreateICmpSLE(x1, x2), b.CreateICmpSLE(y1, y2)), count, none);

        b.SetInsertPoint(count);
        llvm::Value* shift = sinkField(i32, off::sinkBinShift);
        llvm::Value* gx1 = sinkField(i32, off::sinkGx1);
        llvm::Value* gy1 = sinkField(i32, off::sinkGy1);
        llvm::Value* bx1 = b.CreateSub(b.CreateAShr(x1, shift), gx1);  // floor division by a power of two
        llvm::Value* by1 = b.CreateSub(b.CreateAShr(y1, shift), gy1);
        llvm::Value* bx2 = b.CreateSub(b.CreateAShr(x2, shift), gx1);
        llvm::Value* by2 = b.CreateSub(b.CreateAShr(y2, shift), gy1);
        put(binsPtr, 0, b.CreateTrunc(bx1, b.getInt16Ty()));
        put(binsPtr, 2, b.CreateTrunc(by1, b.getInt16Ty()));
        put(binsPtr, 4, b.CreateTrunc(bx2, b.getInt16Ty()));
        put(binsPtr, 6, b.CreateTrunc(by2, b.getInt16Ty()));
        {  // ++binCounts[by * binsX + bx] over the bins (usually one)
            llvm::Value* counts = sinkField(bytePtr, off::sinkBinCounts);
            llvm::Value* binsX = sinkField(i32, off::sinkBinsX);
            llvm::BasicBlock* pre = b.GetInsertBlock();
            auto* rowHead = llvm::BasicBlock::Create(C, "sp.binrow", fn_);
            auto* colHead = llvm::BasicBlock::Create(C, "sp.bincol", fn_);
            auto* rowEnd = llvm::BasicBlock::Create(C, "sp.binrowend", fn_);
            b.CreateBr(rowHead);
            b.SetInsertPoint(rowHead);
            llvm::PHINode* by = b.CreatePHI(i32, 2);
            by->addIncoming(by1, pre);
            b.CreateBr(colHead);
            b.SetInsertPoint(colHead);
            llvm::PHINode* bx = b.CreatePHI(i32, 2);
            bx->addIncoming(bx1, rowHead);
            llvm::Value* cell = elementPtr(i32, counts, b.CreateSExt(b.CreateAdd(b.CreateMul(by, binsX), bx), i64));
            llvm::Value* cp = b.CreateBitCast(cell, ptrTo(i32));
            b.CreateStore(b.CreateAdd(b.CreateLoad(i32, cp), one), cp);
            llvm::Value* nbx = b.CreateAdd(bx, one);
            bx->addIncoming(nbx, colHead);
            b.CreateCondBr(b.CreateICmpSLE(nbx, bx2), colHead, rowEnd);
            b.SetInsertPoint(rowEnd);
            llvm::Value* nby = b.CreateAdd(by, one);
            by->addIncoming(nby, rowEnd);
            b.CreateCondBr(b.CreateICmpSLE(nby, by2), rowHead, finish);
        }
        b.SetInsertPoint(none);
        put(binsPtr, 0, b.getInt16(0));
        put(binsPtr, 2, b.getInt16(0));
        put(binsPtr, 4, b.getInt16(static_cast<std::uint16_t>(-1)));
        put(binsPtr, 6, b.getInt16(static_cast<std::uint16_t>(-1)));
        b.CreateBr(finish);
        b.SetInsertPoint(finish);
        llvm::Value* sp = b.CreateBitCast(b.CreateConstInBoundsGEP1_64(i8, sink, static_cast<std::uint64_t>(off::sinkSize)), ptrTo(i64));
        b.CreateStore(b.CreateAdd(size, b.getInt64(1)), sp);
        b.CreateBr(done);
    }

    // The reference splat (filters.cpp), called through KernelArgs.
    void splatCall(const ir::Inst& I) {
        const bool dbl = kindOf(I.operands[0]) == Scalar::Double;
        llvm::Type* t = dbl ? f64 : f32;
        auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), {bytePtr, i32, t, t, ptrTo(f64), f64, i32, f64, i32, i32}, false);
        llvm::Value* fn = field(ptrTo(fnTy), args_, dbl ? off::splatD : off::splatF);
        const std::size_t nv = I.operands.size() - 4;
        if (!splatScratch_) {
            llvm::IRBuilder<> eb(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
            splatScratch_ = eb.CreateAlloca(llvm::ArrayType::get(f64, std::max<std::size_t>(f_.outputs.size(), 1)));
        }
        llvm::Value* value = b.CreateBitCast(splatScratch_, ptrTo(f64));
        for (std::size_t c = 0; c < nv; ++c) b.CreateStore(operand(I, 4 + c)[0], b.CreateInBoundsGEP(f64, value, b.getInt64(int64_t(c))));
        const bool depth = (I.imm & ir::kSplatDepth) != 0;
        b.CreateCall(fnTy, fn, {args_, b.getInt32(ir::splatFilter(I.imm)), operand(I, 0)[0], operand(I, 1)[0], value, operand(I, 2)[0],
                                b.getInt32(depth ? 1 : 0), operand(I, 3)[0], x_, y_});
    }

    // The first sample site with the same input and channels: its channel table is identical.
    std::size_t canonicalSite(int site) const {
        const ir::SampleRef& s = f_.samples[static_cast<std::size_t>(site)];
        for (std::size_t i = 0; i < f_.samples.size(); ++i)
            if (f_.samples[i].input == s.input && f_.samples[i].channels == s.channels) return i;
        return static_cast<std::size_t>(site);
    }

    void terminator(const ir::Inst& I) {
        switch (I.op) {
        case Op::Br: b.CreateBr(target(0, I.target[0])); return;
        case Op::CondBr: {
            llvm::BasicBlock* t0 = target(0, I.target[0]);
            llvm::BasicBlock* t1 = target(1, I.target[1]);
            llvm::Value* cond = vals_[I.operands[0]][0];
            if (cond->getType()->isVectorTy()) throw std::logic_error("JIT: a varying branch in the vector body");  // (the masked body)
            b.CreateCondBr(cond, t0, t1);
            return;
        }
        case Op::Ret: {
            if (doneState_) b.CreateStore(b.getInt32(-1), stateSlot(b.CreateSub(col_, ccol_)));  // later segments skip it
            if (I.operands.empty()) {  // splat kernel: nothing to store
                b.CreateBr(xLatch_);
                return;
            }
            llvm::Value* o = b.CreateAdd(rowOff_, col_);
            if (vecBody_) {  // kLanes consecutive output pixels per channel (fewer at a row's end)
                auto* vecTy = llvm::FixedVectorType::get(f32, kLanes);
                std::vector<std::pair<llvm::Value*, llvm::Value*>> stores;
                for (std::size_t k = 0; k < I.operands.size(); ++k) {
                    llvm::Value* v = vals_[I.operands[k]][0];
                    if (!v->getType()->isVectorTy()) v = b.CreateVectorSplat(kLanes, v);
                    stores.emplace_back(v, b.CreateBitCast(elementPtr(f32, out_[k], o), ptrTo(vecTy)));
                }
                auto* whole = llvm::BasicBlock::Create(C, "v.store", fn_);
                auto* part = llvm::BasicBlock::Create(C, "v.storepart", fn_);
                b.CreateCondBr(full_, whole, part);
                b.SetInsertPoint(whole);
                for (const auto& [v, ptr] : stores) b.CreateAlignedStore(v, ptr, llvm::Align(4));
                b.CreateBr(xLatch_);
                b.SetInsertPoint(part);
                for (const auto& [v, ptr] : stores) b.CreateMaskedStore(v, ptr, llvm::Align(4), mask_);
                b.CreateBr(xLatch_);
                return;
            }
            for (std::size_t k = 0; k < I.operands.size(); ++k) {
                llvm::StoreInst* st = b.CreateStore(operand(I, k)[0], elementPtr(f32, out_[k], o));
                if (accessGroup_) st->setMetadata(llvm::LLVMContext::MD_access_group, accessGroup_);
            }
            b.CreateBr(xLatch_);
            return;
        }
        default: throw std::logic_error("JIT: not a terminator");
        }
    }

    // ---- colour calls batched per chunk of a row (2026-11-29) ----------------------------------
    // An OCIO conversion (ColorCall Transform) that every pixel passes exactly once (its block in
    // no loop, on every path to the end: no early return around it) in a gather splits the kernel
    // there. Each row runs in chunks of kChunk pixels: segment 0 runs for the chunk's pixels up to
    // the call, storing the colour into planar rows and the values the rest needs (`lives`) into a
    // stack buffer; one colorRowsF converts the chunk; segment 1 loads them and goes on, and so on.
    // OCIO's row apply gives the bits of its per-pixel one, so this changes no pixel (the
    // interpreter, the reference, stays per pixel; tests compare them).
    static constexpr int kChunk = 64;          // pixels per batch (rows of 64: 340 vs 331 ms for 256)
    static constexpr int kMaxLiveSlots = 64;   // components carried across one split (8-byte slots)
    struct Split {
        ir::ValueId call = 0;
        ir::BlockId block = 0;
        std::int32_t site = 0;           // KernelArgs::colorProcs index
        std::vector<ir::ValueId> lives;  // carried into the next segment
        int slots = 0;                   // their components
    };
    std::vector<Split> splits_;
    std::vector<int> blockSeg_, instSeg_;  // the segment where a block starts / an instruction runs
    llvm::Value* ccol_ = nullptr;          // the chunk's first output column
    // Calls in branches (2026-12-08): a split is conditional when some pixels pass around it (an
    // edge from its segment into the next one that isn't the call: a crossing) or end before it (a
    // return). Each pixel leaving such a segment leaves a state (stateBuf, per column): the index
    // of its colour among the chunk's takers (>= 0; the rows hold takers only, so OCIO converts
    // those), -1 done (returned: later segments skip it), or -2 - e: it left by crossing e. The
    // next segment loads the lives, then dispatches on the state.
    struct Crossing {
        ir::BlockId from = 0, to = 0;
        int succ = 0;  // which successor of `from`
    };
    std::vector<std::vector<Crossing>> crossings_;  // per split
    std::vector<bool> conditional_;                 // per split
    std::vector<ir::BlockId> idom_, instBlock_;
    llvm::Value* stateBuf_ = nullptr;   // i32 [kChunk]
    llvm::Value* takers_ = nullptr;     // i32: the chunk's takers so far in this segment
    bool doneState_ = false;            // returns store -1 (a later split is conditional)
    ir::BlockId curBlock_ = 0;          // the block whose terminator is being emitted
    int curSeg_ = 0;
    llvm::Value* liveBufCur_ = nullptr;
    std::map<std::pair<ir::BlockId, ir::BlockId>, llvm::BasicBlock*> crossPred_;  // (from, to) -> its dispatch block

    llvm::Value* stateSlot(llvm::Value* index) { return b.CreateInBoundsGEP(i32, b.CreateBitCast(stateBuf_, ptrTo(i32)), index); }

    // A branch target: the block, or for an edge crossing out of a conditional split's segment, a
    // stub that stores the lives and the edge's state and ends the pixel's part of this segment.
    llvm::BasicBlock* target(int succ, ir::BlockId to) {
        if (splits_.empty() || curSeg_ >= int(splits_.size()) || !conditional_[std::size_t(curSeg_)]) return bb_[to];
        const std::vector<Crossing>& cs = crossings_[std::size_t(curSeg_)];
        for (std::size_t e = 0; e < cs.size(); ++e) {
            if (cs[e].from != curBlock_ || cs[e].succ != succ) continue;
            llvm::BasicBlock* here = b.GetInsertBlock();
            auto* stub = llvm::BasicBlock::Create(C, "cross", fn_);
            b.SetInsertPoint(stub);
            llvm::Value* index = b.CreateSub(col_, ccol_);
            storeLives(splits_[std::size_t(curSeg_)], liveBufCur_, index, curBlock_, nullptr);
            b.CreateStore(b.getInt32(-2 - int(e)), stateSlot(index));
            b.CreateBr(xLatch_);
            b.SetInsertPoint(here);
            return stub;
        }
        return bb_[to];
    }

    // IR dominators (Cooper, Harvey, Kennedy; blocks are in RPO).
    void dominators() {
        const std::size_t nb = f_.blocks.size();
        idom_.assign(nb, ir::BlockId(-1));
        idom_[0] = 0;
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t bi = 1; bi < nb; ++bi) {
                ir::BlockId d = ir::BlockId(-1);
                for (ir::BlockId p : f_.blocks[bi].preds) {
                    if (idom_[p] == ir::BlockId(-1)) continue;
                    if (d == ir::BlockId(-1)) {
                        d = p;
                        continue;
                    }
                    ir::BlockId x = p, y = d;
                    while (x != y) {
                        while (x > y) x = idom_[x];
                        while (y > x) y = idom_[y];
                    }
                    d = x;
                }
                if (d != idom_[bi]) idom_[bi] = d, changed = true;
            }
        }
        instBlock_.assign(f_.insts.size(), 0);
        for (std::size_t bi = 0; bi < nb; ++bi)
            for (ir::ValueId v : f_.blocks[bi].insts) instBlock_[v] = ir::BlockId(bi);
    }
    bool dominates(ir::BlockId a, ir::BlockId bb) const {
        for (;;) {
            if (a == bb) return true;
            if (bb == 0 || idom_[bb] == ir::BlockId(-1)) return false;
            bb = idom_[bb];
        }
    }

    std::vector<ir::BlockId> successors(ir::BlockId bi) const {
        const ir::Inst& t = f_[f_.blocks[bi].insts.back()];
        if (t.op == Op::Br) return {t.target[0]};
        if (t.op == Op::CondBr) return {t.target[0], t.target[1]};
        return {};
    }
    // Blocks reachable from `from` through at least one edge, not passing through `avoid`.
    std::vector<bool> reachable(ir::BlockId from, ir::BlockId avoid) const {
        std::vector<bool> seen(f_.blocks.size(), false);
        std::vector<ir::BlockId> todo = successors(from);
        while (!todo.empty()) {
            const ir::BlockId bi = todo.back();
            todo.pop_back();
            if (seen[bi]) continue;
            seen[bi] = true;
            if (bi == avoid) continue;
            for (ir::BlockId n : successors(bi)) todo.push_back(n);
        }
        return seen;
    }
    bool constInt(ir::ValueId v, std::int64_t& out) const {
        const ir::Inst& I = f_[v];
        if (I.op != Op::Const) return false;
        out = static_cast<std::int64_t>(f_.constants[static_cast<std::size_t>(I.imm)]);
        return true;
    }

    void findSplits(const std::vector<bool>& inPrologue) {
        splits_.clear();
        for (const ir::Inst& I : f_.insts)
            if (I.op == Op::Splat || I.op == Op::Reduce || I.op == Op::Store) return;  // scatters, measuring and local arrays (one per pixel): per pixel
        const auto nb = static_cast<ir::BlockId>(f_.blocks.size());
        for (ir::BlockId bi = 0; bi < nb; ++bi) {
            bool checked = false, ok = false;
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                std::int64_t op = -1, site = -1;
                if (I.op != Op::Call || static_cast<BuiltinFn>(I.imm) != BuiltinFn::ColorCall || inPrologue[v]) continue;
                if (!constInt(I.operands[1], op) || op != std::int64_t(ColorOp::Transform) || !constInt(I.operands[2], site)) continue;
                if (!checked) {
                    checked = true;
                    // Not in a loop; after the previous split on every path through it (in a branch is
                    // fine: pixels may pass around it or return before it).
                    ok = !reachable(bi, nb)[bi] && (splits_.empty() || splits_.back().block == bi || reachable(splits_.back().block, nb)[bi]);
                }
                if (ok) splits_.push_back(Split{v, bi, static_cast<std::int32_t>(site), {}, 0});
            }
        }
        if (splits_.empty()) return;
        dominators();
        // Blocks are in RPO and each split block follows the one before, so this is their order.
        while (!splits_.empty()) {
            segments(inPrologue);
            std::size_t worst = splits_.size();
            for (std::size_t k = 0; k < splits_.size(); ++k)
                if (splits_[k].slots > kMaxLiveSlots) worst = k;
            // An edge may cross into the next segment only (not past a split it never sees).
            const auto nbs = f_.blocks.size();
            for (std::size_t u = 0; u < nbs && worst == splits_.size(); ++u)
                for (ir::BlockId v : successors(ir::BlockId(u)))
                    if (blockSeg_[v] - instSeg_[f_.blocks[u].insts.back()] > 1) worst = std::size_t(blockSeg_[v] - 1);
            if (worst == splits_.size()) break;
            splits_.erase(splits_.begin() + static_cast<std::ptrdiff_t>(worst));  // per pixel
        }
        // Crossings and conditional splits.
        const std::size_t S = splits_.size();
        crossings_.assign(S, {});
        conditional_.assign(S, false);
        for (std::size_t u = 0; u < f_.blocks.size(); ++u) {
            const ir::Inst& t = f_[f_.blocks[u].insts.back()];
            const int su = instSeg_[f_.blocks[u].insts.back()];
            if (t.op == Op::Ret)
                for (int k = su; k < int(S); ++k) conditional_[std::size_t(k)] = true;  // pixels end before split k
            const std::vector<ir::BlockId> succ = successors(ir::BlockId(u));
            for (std::size_t i = 0; i < succ.size(); ++i)
                if (blockSeg_[succ[i]] == su + 1) {
                    crossings_[std::size_t(su)].push_back({ir::BlockId(u), succ[i], int(i)});
                    conditional_[std::size_t(su)] = true;
                }
        }
    }

    void segments(const std::vector<bool>& inPrologue) {
        const std::size_t nb = f_.blocks.size();
        blockSeg_.assign(nb, 0);
        instSeg_.assign(f_.insts.size(), 0);
        for (const Split& sp : splits_) {
            const std::vector<bool> after = reachable(sp.block, static_cast<ir::BlockId>(nb));
            for (std::size_t bi = 0; bi < nb; ++bi)
                if (after[bi] && bi != sp.block) ++blockSeg_[bi];
        }
        for (std::size_t bi = 0; bi < nb; ++bi) {
            int seg = blockSeg_[bi];
            for (ir::ValueId v : f_.blocks[bi].insts) {
                if (seg < int(splits_.size()) && splits_[static_cast<std::size_t>(seg)].call == v) ++seg;  // runs in the next one
                instSeg_[v] = seg;
            }
        }
        for (std::size_t k = 0; k < splits_.size(); ++k) {
            Split& sp = splits_[k];
            if (instSeg_[sp.call] != int(k) + 1) throw std::logic_error("JIT: colour splits out of order");
            std::vector<bool> live(f_.insts.size(), false);
            sp.lives.clear();
            sp.slots = 0;
            for (std::size_t bi = 0; bi < nb; ++bi)
                for (ir::ValueId u : f_.blocks[bi].insts) {
                    if (instSeg_[u] <= int(k)) continue;
                    for (ir::ValueId o : f_[u].operands) {
                        if (live[o] || inPrologue[o] || instSeg_[o] > int(k)) continue;
                        if (const auto h = hoistedAt_.find(o); h != hoistedAt_.end() && !h->second.root) continue;
                        live[o] = true;
                        sp.lives.push_back(o);
                        sp.slots += f_[o].type.components();
                    }
                }
        }
    }

    // Emits the IR instructions of segment `seg` (blocks starting in it, and the rest of the
    // split block it resumes), then fills in the phis of the blocks starting in it.
    void emitSegment(int seg, const std::vector<bool>& inPrologue, llvm::BasicBlock* resume, llvm::Value* liveBuf,
                     llvm::Value* const* rgbBuf) {
        const int S = static_cast<int>(splits_.size());
        curSeg_ = seg;
        liveBufCur_ = liveBuf;
        for (ir::BlockId bi = 0; bi < f_.blocks.size(); ++bi) {
            const bool starts = blockSeg_[bi] == seg;
            const bool resumes = seg > 0 && splits_[static_cast<std::size_t>(seg - 1)].block == bi;
            if (!starts && !resumes) continue;
            if (starts) {
                b.SetInsertPoint(bb_[bi]);
                for (ir::ValueId v : f_.blocks[bi].insts) {
                    const ir::Inst& I = f_[v];
                    if (I.op != Op::Phi) continue;
                    std::vector<llvm::Value*> comps;
                    for (int c = 0; c < I.type.components(); ++c)
                        comps.push_back(b.CreatePHI(scalarType(I.type.scalar), static_cast<unsigned>(I.operands.size())));
                    vals_[v] = std::move(comps);
                }
            } else {
                b.SetInsertPoint(resume);
            }
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                if (seg < S && splits_[static_cast<std::size_t>(seg)].call == v) {
                    storeSplit(splits_[static_cast<std::size_t>(seg)], liveBuf, rgbBuf);
                    break;
                }
                if (instSeg_[v] != seg || I.op == Op::Phi || inPrologue[v]) continue;
                if (seg > 0 && splits_[static_cast<std::size_t>(seg - 1)].call == v) continue;  // loaded at the resume
                if (const auto h = hoistedAt_.find(v); h != hoistedAt_.end()) {
                    if (h->second.root) vals_[v] = loadHoisted(v, h->second);
                    continue;
                }
                if (ir::isTerminator(I.op)) {
                    endBB_[bi] = b.GetInsertBlock();
                    curBlock_ = bi;
                    doneState_ = seg < S;  // conditional_[seg] holds whenever a return is in this segment
                    terminator(I);
                    doneState_ = false;
                } else {
                    vals_[v] = emit(I);
                }
            }
        }
        for (ir::BlockId bi = 0; bi < f_.blocks.size(); ++bi) {
            if (blockSeg_[bi] != seg) continue;
            for (ir::ValueId v : f_.blocks[bi].insts) {
                const ir::Inst& I = f_[v];
                if (I.op != Op::Phi) continue;
                for (std::size_t p = 0; p < I.operands.size(); ++p) {
                    const ir::BlockId pred = f_.blocks[bi].preds[p];
                    const auto via = crossPred_.find({pred, bi});
                    llvm::BasicBlock* from = via != crossPred_.end() && instSeg_[f_.blocks[pred].insts.back()] < seg ? via->second : endBB_[pred];
                    for (std::size_t c = 0; c < vals_[v].size(); ++c)
                        llvm::cast<llvm::PHINode>(vals_[v][c])->addIncoming(vals_[I.operands[p]][c], from);
                }
            }
        }
    }

    llvm::Value* liveSlot(llvm::Value* liveBuf, int slot, llvm::Value* index, llvm::Type* t) {
        llvm::Value* i = b.CreateAdd(b.getInt64(std::int64_t(slot) * kChunk), index);
        return b.CreateBitCast(b.CreateInBoundsGEP(i64, b.CreateBitCast(liveBuf, ptrTo(i64)), i), ptrTo(t));
    }
    llvm::Value* rgbSlot(llvm::Value* buf, llvm::Value* index) {
        return b.CreateInBoundsGEP(f32, b.CreateBitCast(buf, ptrTo(f32)), index);
    }

    // The lives available at an exit of segment curSeg_ (the end of block `at`, or the call
    // `call` in it): loaded at the segment's start, or defined where they dominate the exit.
    void storeLives(const Split& sp, llvm::Value* liveBuf, llvm::Value* index, ir::BlockId at, const ir::Inst* call) {
        int slot = 0;
        for (ir::ValueId v : sp.lives) {
            const bool there = instSeg_[v] < curSeg_ || (instBlock_[v] == at ? true : dominates(instBlock_[v], at));
            (void)call;
            if (there)
                for (llvm::Value* c : vals_[v]) b.CreateStore(c, liveSlot(liveBuf, slot++, index, c->getType()));
            else
                slot += f_[v].type.components();  // a sibling branch's value (maybe not emitted yet)
        }
    }

    // At the call, in its segment: the colour and the lives to the buffers, then the next pixel.
    // A conditional split puts the colour at the next taker's place and the place in the state.
    void storeSplit(const Split& sp, llvm::Value* liveBuf, llvm::Value* const* rgbBuf) {
        llvm::Value* index = b.CreateSub(col_, ccol_);  // the pixel within the chunk
        llvm::Value* at = index;
        if (conditional_[std::size_t(curSeg_)]) {
            storeLives(sp, liveBuf, index, sp.block, &f_[sp.call]);
            llvm::Value* n = b.CreateLoad(i32, takers_);
            b.CreateStore(b.CreateAdd(n, b.getInt32(1)), takers_);
            b.CreateStore(n, stateSlot(index));
            at = b.CreateSExt(n, i64);
        } else {
            int slot = 0;
            for (ir::ValueId v : sp.lives)
                for (llvm::Value* c : vals_[v]) b.CreateStore(c, liveSlot(liveBuf, slot++, index, c->getType()));
        }
        const Comps& c = operand(f_[sp.call], 0);
        for (int k = 0; k < 3; ++k) {
            llvm::Value* x = c[static_cast<std::size_t>(k)];
            if (x->getType() == f64) x = b.CreateFPTrunc(x, f32);
            b.CreateStore(x, rgbSlot(rgbBuf[k], at));
        }
        b.CreateBr(xLatch_);
    }

    // At the start of the next segment: the lives and the converted colour back. A double colour
    // is converted only when colorCallD would (a processor and colorApply), else it stays as it was.
    void loadSplit(const Split& sp, llvm::Value* liveBuf, llvm::Value* const* rgbBuf, std::size_t k) {
        llvm::Value* index = b.CreateSub(col_, ccol_);
        llvm::Value* at = index;
        if (conditional_[k]) {
            // The state: a taker goes on after the call; a done pixel skips; a crossing goes to its
            // edge's target (whose phis take the edge's incoming from the case block).
            llvm::Value* state = b.CreateLoad(i32, stateSlot(index));
            int slot0 = 0;
            for (ir::ValueId v : sp.lives) {
                Comps loaded;
                for (llvm::Value* c : vals_[v]) loaded.push_back(b.CreateLoad(c->getType(), liveSlot(liveBuf, slot0++, index, c->getType())));
                vals_[v] = std::move(loaded);
            }
            auto* taker = llvm::BasicBlock::Create(C, "taker", fn_);
            const std::vector<Crossing>& cs = crossings_[k];
            llvm::SwitchInst* sw = b.CreateSwitch(state, taker, static_cast<unsigned>(cs.size() + 1));
            auto* done = llvm::BasicBlock::Create(C, "done", fn_);
            sw->addCase(b.getInt32(-1), done);
            for (std::size_t e = 0; e < cs.size(); ++e) {
                auto* go = llvm::BasicBlock::Create(C, "via", fn_);
                sw->addCase(b.getInt32(-2 - int(e)), go);
                b.SetInsertPoint(go);
                b.CreateBr(bb_[cs[e].to]);
                crossPred_[{cs[e].from, cs[e].to}] = go;
            }
            b.SetInsertPoint(done);
            b.CreateBr(xLatch_);
            b.SetInsertPoint(taker);
            at = b.CreateSExt(state, i64);
            loadColour(sp, rgbBuf, at);
            return;
        }
        int slot = 0;
        for (ir::ValueId v : sp.lives) {
            Comps loaded;
            for (llvm::Value* c : vals_[v]) loaded.push_back(b.CreateLoad(c->getType(), liveSlot(liveBuf, slot++, index, c->getType())));
            vals_[v] = std::move(loaded);
        }
        loadColour(sp, rgbBuf, at);
    }
    void loadColour(const Split& sp, llvm::Value* const* rgbBuf, llvm::Value* index) {
        const ir::Inst& I = f_[sp.call];
        const Comps& c = operand(I, 0);
        Comps r = c;
        llvm::Value* applies = nullptr;
        if (c[0]->getType() == f64) {
            llvm::Value* procs = field(bytePtr, args_, off::colorProcs);
            llvm::Value* hasProcs = b.CreateICmpNE(b.CreatePtrToInt(procs, i64), b.getInt64(0));
            // No table: read element 0 of the zero block (null) instead.
            llvm::Value* table = b.CreateSelect(hasProcs, procs, zeros());
            llvm::Value* proc = element(bytePtr, table, b.CreateSelect(hasProcs, b.getInt64(sp.site), b.getInt64(0)));
            llvm::Value* apply = field(bytePtr, args_, off::colorApply);
            applies = b.CreateAnd(b.CreateICmpNE(b.CreatePtrToInt(proc, i64), b.getInt64(0)),
                                  b.CreateICmpNE(b.CreatePtrToInt(apply, i64), b.getInt64(0)));
        }
        for (int k = 0; k < 3; ++k) {
            llvm::Value* x = b.CreateLoad(f32, rgbSlot(rgbBuf[k], index));
            if (applies) x = b.CreateSelect(applies, b.CreateFPExt(x, f64), c[static_cast<std::size_t>(k)]);
            r[static_cast<std::size_t>(k)] = x;
        }
        vals_[sp.call] = std::move(r);
    }

    // The pixel loops with splits: for y { for chunks of kChunk pixels { segment 0 for its pixels;
    // colorRowsF; segment 1; ... } }.
    void runSplit(llvm::BasicBlock* yHead, llvm::BasicBlock* yLatch, llvm::BasicBlock* exit, llvm::BasicBlock* before, llvm::Value* col0,
                  const std::vector<bool>& inPrologue) {
        const int S = static_cast<int>(splits_.size());
        int slots = 1;
        for (const Split& sp : splits_) slots = std::max(slots, sp.slots);
        llvm::Value* liveBuf;
        // Two sets of colour rows, split k using set k % 2: a conditional split's takers are packed,
        // so split k + 1's stores would overwrite colours of split k not loaded yet.
        llvm::Value* rgbBuf[6];
        {
            llvm::IRBuilder<> eb(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
            liveBuf = eb.CreateAlloca(llvm::ArrayType::get(i64, static_cast<std::uint64_t>(slots) * kChunk));
            for (llvm::Value*& r : rgbBuf) r = eb.CreateAlloca(llvm::ArrayType::get(f32, kChunk));
            stateBuf_ = eb.CreateAlloca(llvm::ArrayType::get(i32, kChunk));
            takers_ = eb.CreateAlloca(i32);
            // Lives a pixel's path didn't store are loaded anyway (and never used): defined bytes.
            if (std::find(conditional_.begin(), conditional_.end(), true) != conditional_.end())
                eb.CreateMemSet(liveBuf, eb.getInt8(0), eb.getInt64(std::int64_t(slots) * kChunk * 8), llvm::MaybeAlign(8));
        }
        auto* rowsTy = llvm::FunctionType::get(b.getVoidTy(), {bytePtr, i32, ptrTo(f32), ptrTo(f32), ptrTo(f32), i64}, false);
        llvm::Value* rows = hostFn("tc_host_colorRowsF", rowsTy);

        b.SetInsertPoint(yHead);
        y_ = b.CreatePHI(i32, 2, "y");
        y_->addIncoming(y1_, before);
        rowOff_ = b.CreateMul(b.CreateSExt(b.CreateSDiv(b.CreateSub(y_, outY1_), step_), i64), outStride_);
        auto* chunkHead = llvm::BasicBlock::Create(C, "c.head", fn_);
        auto* chunkBody = llvm::BasicBlock::Create(C, "c.body", fn_);
        auto* chunkLatch = llvm::BasicBlock::Create(C, "c.latch", fn_);
        b.CreateCondBr(b.CreateICmpSLT(y_, y2_), chunkHead, exit);
        b.SetInsertPoint(chunkHead);
        llvm::PHINode* cx = b.CreatePHI(i32, 2, "cx");
        cx->addIncoming(x1_, yHead);
        llvm::PHINode* ccol = b.CreatePHI(i64, 2, "ccol");
        ccol->addIncoming(col0, yHead);
        ccol_ = ccol;
        b.CreateCondBr(b.CreateICmpSLT(cx, x2_), chunkBody, yLatch);
        b.SetInsertPoint(chunkBody);
        // The chunk's end: min(cx + kChunk * step, x2), without overflowing.
        llvm::Value* span = b.CreateMul(step_, b.getInt32(kChunk));
        llvm::Value* xe = b.CreateSelect(b.CreateICmpSGT(b.CreateSub(x2_, cx), span), b.CreateAdd(cx, span), x2_);
        for (int seg = 0; seg <= S; ++seg) {
            auto* head = llvm::BasicBlock::Create(C, "s" + std::to_string(seg) + ".head", fn_);
            auto* latch = llvm::BasicBlock::Create(C, "s" + std::to_string(seg) + ".latch", fn_);
            auto* done = llvm::BasicBlock::Create(C, "s" + std::to_string(seg) + ".done", fn_);
            llvm::BasicBlock* resume = seg == 0 ? bb_[0] : llvm::BasicBlock::Create(C, "s" + std::to_string(seg) + ".resume", fn_);
            if (seg < S && conditional_[std::size_t(seg)]) b.CreateStore(b.getInt32(0), takers_);
            llvm::BasicBlock* into = b.GetInsertBlock();
            b.CreateBr(head);
            b.SetInsertPoint(head);
            x_ = b.CreatePHI(i32, 2, "x");
            x_->addIncoming(cx, into);
            col_ = b.CreatePHI(i64, 2, "col");
            col_->addIncoming(ccol, into);
            b.CreateCondBr(b.CreateICmpSLT(x_, xe), resume, done);
            xLatch_ = latch;
            if (seg > 0) {
                b.SetInsertPoint(resume);
                loadSplit(splits_[static_cast<std::size_t>(seg - 1)], liveBuf, rgbBuf + 3 * ((seg - 1) % 2), static_cast<std::size_t>(seg - 1));
                resume = b.GetInsertBlock();
            }
            emitSegment(seg, inPrologue, resume, liveBuf, rgbBuf + 3 * (seg % 2));
            b.SetInsertPoint(latch);
            x_->addIncoming(b.CreateNSWAdd(x_, step_), latch);
            col_->addIncoming(b.CreateNSWAdd(col_, b.getInt64(1)), latch);
            b.CreateBr(head);
            b.SetInsertPoint(done);
            if (seg < S) {
                llvm::Value* n = conditional_[std::size_t(seg)] ? b.CreateSExt(b.CreateLoad(i32, takers_), i64) : b.CreateSub(col_, ccol);
                auto ptr = [&](llvm::Value* buf) { return b.CreateBitCast(buf, ptrTo(f32)); };
                b.CreateCall(rowsTy, rows, {b.CreateBitCast(args_, bytePtr), b.getInt32(splits_[static_cast<std::size_t>(seg)].site),
                                            ptr(rgbBuf[3 * (seg % 2)]), ptr(rgbBuf[3 * (seg % 2) + 1]), ptr(rgbBuf[3 * (seg % 2) + 2]), n});
            }
        }
        b.CreateBr(chunkLatch);
        b.SetInsertPoint(chunkLatch);
        cx->addIncoming(xe, chunkLatch);
        ccol->addIncoming(b.CreateAdd(ccol, b.getInt64(kChunk)), chunkLatch);
        b.CreateBr(chunkHead);
        b.SetInsertPoint(yLatch);
        y_->addIncoming(b.CreateAdd(y_, step_), yLatch);
        b.CreateBr(yHead);
        b.SetInsertPoint(exit);
        b.CreateRetVoid();
    }

    // ---- hoisting (ir::HoistedLoop) ---------------------------------------------------------
    struct Hoisted {
        bool root = false;
        std::size_t loop = 0;
        int offset = 0;  // the root's first slot within an iteration's row
    };
    struct HoistTable {
        llvm::Value* table = nullptr;  // [cap * rowSlots] x i64
        int rowSlots = 0;
        int cap = 0;                 // iterations it holds
        llvm::Value* fits = nullptr;  // i1: this call's loop fits in it (else its uses compute in place)
    };
    // Prologue: per hoisted loop, run its counter's sequence (init, init + step, ... while the
    // header's test holds) and compute its hoisted instructions for each value, storing the roots.
    // Iterations past what the table holds compute their values where they are used (loadHoisted).
    void emitHoistTables() {
        static constexpr int kTableSlots = 8192;  // 64 KB of stack per hoisted loop at most
        tables_.resize(f_.hoisted.size());
        for (std::size_t li = 0; li < f_.hoisted.size(); ++li) {
            const ir::HoistedLoop& L = f_.hoisted[li];
            HoistTable& t = tables_[li];
            for (ir::ValueId r : L.roots) {
                hoistedAt_[r] = {true, li, t.rowSlots};
                t.rowSlots += f_[r].type.components();
            }
            for (ir::ValueId v : L.insts)
                if (!hoistedAt_.count(v)) hoistedAt_[v] = {false, li, 0};
            const int cap = t.cap = std::max(1, kTableSlots / std::max(1, t.rowSlots));
            {
                llvm::IRBuilder<> entry(&fn_->getEntryBlock(), fn_->getEntryBlock().begin());
                t.table = entry.CreateAlloca(llvm::ArrayType::get(i64, static_cast<std::uint64_t>(cap) * static_cast<std::uint64_t>(t.rowSlots)));
            }
            // Values from outside the loop (init, bound, operands): computed here if the entry
            // block didn't (computable from entry-block values, e.g. a bound in the header).
            std::function<void(ir::ValueId)> ensure = [&](ir::ValueId v) {
                if (!vals_[v].empty() || v == L.counter) return;
                for (ir::ValueId o : f_[v].operands) ensure(o);
                vals_[v] = emit(f_[v]);
            };
            ensure(L.init);
            ensure(L.bound);
            for (ir::ValueId v : L.insts)
                for (ir::ValueId o : f_[v].operands)
                    if (!hoistedAt_.count(o) || hoistedAt_[o].loop != li) ensure(o);
            llvm::Value* first = b.CreateBitCast(t.table, ptrTo(i64));
            llvm::BasicBlock* pre = b.GetInsertBlock();
            auto* head = llvm::BasicBlock::Create(C, "hoist.head", fn_);
            auto* check = llvm::BasicBlock::Create(C, "hoist.check", fn_);
            auto* body = llvm::BasicBlock::Create(C, "hoist.body", fn_);
            auto* done = llvm::BasicBlock::Create(C, "hoist.done", fn_);
            b.CreateBr(head);
            b.SetInsertPoint(head);
            llvm::PHINode* c = b.CreatePHI(i32, 2, "hoist.c");
            llvm::PHINode* i = b.CreatePHI(i64, 2, "hoist.i");
            c->addIncoming(vals_[L.init][0], pre);
            i->addIncoming(b.getInt64(0), pre);
            // The header's test, on c.
            const ir::Inst& test = f_[L.test];
            const std::vector<llvm::Value*> saved = vals_[L.counter];
            vals_[L.counter] = {c};
            llvm::Value* pass = emit(test)[0];
            if (!L.stayOn) pass = b.CreateNot(pass);
            llvm::BasicBlock* tested = b.GetInsertBlock();
            b.CreateCondBr(pass, check, done);
            b.SetInsertPoint(check);
            auto* full = llvm::BasicBlock::Create(C, "hoist.full", fn_);
            b.CreateCondBr(b.CreateICmpSLT(i, b.getInt64(cap)), body, full);
            b.SetInsertPoint(full);
            b.CreateBr(done);
            b.SetInsertPoint(body);
            for (ir::ValueId v : L.insts) vals_[v] = emit(f_[v]);
            llvm::Value* row = b.CreateMul(i, b.getInt64(t.rowSlots));
            for (ir::ValueId r : L.roots) {
                const int off = hoistedAt_[r].offset;
                for (std::size_t k = 0; k < vals_[r].size(); ++k) {
                    llvm::Value* slot = b.CreateGEP(i64, first, b.CreateAdd(row, b.getInt64(off + static_cast<int64_t>(k))));
                    b.CreateStore(vals_[r][k], b.CreateBitCast(slot, ptrTo(vals_[r][k]->getType())));
                }
            }
            c->addIncoming(b.CreateAdd(c, b.getInt32(L.step)), b.GetInsertBlock());
            i->addIncoming(b.CreateAdd(i, b.getInt64(1)), b.GetInsertBlock());
            b.CreateBr(head);
            b.SetInsertPoint(done);
            llvm::PHINode* fits = b.CreatePHI(i1, 2, "hoist.fits");
            fits->addIncoming(b.getTrue(), tested);
            fits->addIncoming(b.getFalse(), full);
            t.fits = fits;
            vals_[L.counter] = saved;
            for (ir::ValueId v : L.insts) vals_[v].clear();
        }
    }
    // A root's value at this iteration: its row is (counter - init) / step (exact: the counter
    // is init + row * step, and |row * step| < 2^31, so the wrapping subtraction gives it).
    std::vector<llvm::Value*> loadHoisted(ir::ValueId v, const Hoisted& h) {
        const ir::HoistedLoop& L = f_.hoisted[h.loop];
        const HoistTable& t = tables_[h.loop];
        llvm::Value* c = vals_[L.counter][0];
        llvm::Value* init = vals_[L.init][0];
        llvm::Value* idx = L.step == 1 ? b.CreateSub(c, init)
                           : L.step == -1 ? b.CreateSub(init, c)
                                          : b.CreateExactSDiv(b.CreateSub(c, init), b.getInt32(L.step));
        idx = b.CreateSExt(idx, i64);
        // Rows past the table's: computed here (the same operations, so the same bits).
        auto* load = llvm::BasicBlock::Create(C, "hoist.load", fn_);
        auto* calc = llvm::BasicBlock::Create(C, "hoist.calc", fn_);
        auto* join = llvm::BasicBlock::Create(C, "hoist.join", fn_);
        b.CreateCondBr(t.fits, load, calc);  // the same every iteration and pixel of the call
        b.SetInsertPoint(load);
        llvm::Value* row = b.CreateMul(idx, b.getInt64(t.rowSlots));
        llvm::Value* first = b.CreateBitCast(t.table, ptrTo(i64));
        std::vector<llvm::Value*> loaded;
        const ir::Inst& I = f_[v];
        llvm::Type* ty = scalarType(I.type.scalar);
        for (int k = 0; k < I.type.components(); ++k) {
            llvm::Value* slot = b.CreateGEP(i64, first, b.CreateAdd(row, b.getInt64(h.offset + k)));
            loaded.push_back(b.CreateLoad(ty, b.CreateBitCast(slot, ptrTo(ty))));
        }
        llvm::BasicBlock* loadEnd = b.GetInsertBlock();
        b.CreateBr(join);
        b.SetInsertPoint(calc);
        const std::vector<llvm::Value*> computed = computeHoisted(v, h.loop);
        llvm::BasicBlock* calcEnd = b.GetInsertBlock();
        b.CreateBr(join);
        b.SetInsertPoint(join);
        std::vector<llvm::Value*> out;
        for (std::size_t k = 0; k < loaded.size(); ++k) {
            llvm::PHINode* phi = b.CreatePHI(loaded[k]->getType(), 2);
            phi->addIncoming(loaded[k], loadEnd);
            phi->addIncoming(computed[k], calcEnd);
            out.push_back(phi);
        }
        return out;
    }
    // Hoisted instruction v of loop li computed at this iteration: the hoisted instructions it
    // depends on, in order (roots of other loops from their tables); vals_ left as it was.
    std::vector<llvm::Value*> computeHoisted(ir::ValueId v, std::size_t li) {
        std::vector<ir::ValueId> order;
        std::unordered_map<ir::ValueId, bool> seen;
        std::function<void(ir::ValueId)> visit = [&](ir::ValueId x) {
            if (seen[x]) return;
            seen[x] = true;
            for (ir::ValueId o : f_[x].operands) {
                const auto h = hoistedAt_.find(o);
                if (h != hoistedAt_.end() && h->second.loop == li) visit(o);
            }
            order.push_back(x);
        };
        visit(v);
        std::vector<std::pair<ir::ValueId, std::vector<llvm::Value*>>> saved;
        auto set = [&](ir::ValueId x, std::vector<llvm::Value*> val) {
            saved.emplace_back(x, vals_[x]);
            vals_[x] = std::move(val);
        };
        for (ir::ValueId x : order) {
            for (ir::ValueId o : f_[x].operands) {
                const auto h = hoistedAt_.find(o);
                if (h != hoistedAt_.end() && h->second.loop != li) set(o, loadHoisted(o, h->second));  // another loop's root
            }
            set(x, emit(f_[x]));
        }
        std::vector<llvm::Value*> result = vals_[v];
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) vals_[it->first] = std::move(it->second);
        return result;
    }
    bool hoist_ = false;
    std::unordered_map<ir::ValueId, Hoisted> hoistedAt_;
    std::vector<HoistTable> tables_;

    llvm::LLVMContext& C;
    llvm::Module& M;
    llvm::IRBuilder<> b;
    const ir::Function& f_;
    llvm::Type *i1, *i8, *i32, *i64, *f32, *f64;
    llvm::PointerType* bytePtr;
    llvm::Function* fn_;
    llvm::Value* args_;
    llvm::GlobalVariable* zeros_ = nullptr;
    llvm::AllocaInst* scratch_ = nullptr;
    std::vector<std::vector<llvm::AllocaInst*>> arrays_;  // per local array, per component
    std::vector<Comps> vals_;
    bool windowsOnly_ = false;
    bool spmd_ = false;                       // gSpmd: the vector body when the kernel allows it
    int forceSpmd_ = -1;                      // 1 / 0: the vector / scalar body whatever the cost model says
    bool windowsAtStepOne_ = false;           // windowsAtStepOne()
    SpmdMode spmdMode_ = SpmdMode::Auto;
    bool vecBody_ = false;                    // emitting the vector body
    bool spmdBody_ = false;                   // an SPMD body is emitted (arrays hold vectors)
    llvm::Value* curMask_ = nullptr;          // the masked body: the lanes running the current block
    int lanes_ = 0;                           // kLanes while a varying instruction of it is emitted
    llvm::Value* xv_ = nullptr;               // the chunk's x per lane
    llvm::Value* full_ = nullptr;             // the chunk has kLanes pixels (else a row's end)
    llvm::Value* mask_ = nullptr;             // its lanes that are pixels
    llvm::MDNode* accessGroup_ = nullptr;  // windows-only version: window loads and output stores
    std::vector<llvm::BasicBlock*> bb_, endBB_;
    llvm::BasicBlock* xLatch_ = nullptr;
    std::vector<llvm::Value*> winStride_;              // per site (null: no proven range)
    std::vector<std::vector<llvm::Value*>> winBase_;   // per site and channel
    std::vector<std::vector<llvm::Value*>> winPtr_;    // winBase_ as float pointers (windows-only loads)
    std::vector<std::vector<llvm::Value*>> winBox_;    // per filtered site with a proven range: x1, y1, x2, y2
    llvm::PHINode *x_ = nullptr, *y_ = nullptr, *col_ = nullptr;
    llvm::Value* rowOff_ = nullptr;
    llvm::Value* step_ = nullptr;
    llvm::Value *x1_, *y1_, *x2_, *y2_, *frame_, *width_, *height_, *formatWidth_, *formatHeight_, *outStride_, *outX1_, *outY1_, *channels_, *rowTables_;
    std::vector<llvm::Value*> out_;
    std::vector<llvm::Value*> accum_;  // per output channel: its accumulator plane
    llvm::Value* measure_ = nullptr;  // KernelArgs::measure
    llvm::Value *accArr_ = nullptr, *weightAcc_ = nullptr, *passPlanes_ = nullptr, *numPass_ = nullptr, *passStride_ = nullptr;
    llvm::Value *passX1_ = nullptr, *passY1_ = nullptr, *splatScratch_ = nullptr;
    llvm::Value *accStride_, *accX1_, *accY1_, *accX2_, *accY2_, *splatPass_, *zNear_, *depthTolerance_;
    std::vector<Input> inputs_;
    std::vector<llvm::Value*> siteBase_, uPtr_, uLen_;
};

// A noise function called once by a kernel body gets an internal copy that LLVM inlines, as
// before noise was shared: called out of line, lone noises rendered 25-37% slower on 1 thread
// (1080p SPMD noise(vec3) 17.7 -> 24.1 ms, noise(vec2) 9.8 -> 13.5). Bodies with several calls
// keep calling the shared function (compiled once per process, ensureShared).
void inlineLoneNoise(llvm::LLVMContext& ctx, llvm::Module& m) {
    static const ir::Function empty;
    std::vector<llvm::Function*> bodies;
    for (llvm::Function& F : m.functions())
        if (!F.isDeclaration()) bodies.push_back(&F);
    for (llvm::Function* F : bodies) {
        std::map<llvm::Function*, std::vector<llvm::CallInst*>> calls;
        for (llvm::BasicBlock& bb : *F)
            for (llvm::Instruction& i : bb)
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&i))
                    if (llvm::Function* callee = call->getCalledFunction(); callee && callee->getName().str().rfind("tc_noise_", 0) == 0)
                        calls[callee].push_back(call);
        for (auto& [callee, list] : calls) {
            if (list.size() != 1) continue;
            llvm::Function* copy = Codegen(ctx, m, empty, "tc_shared_unused", false, true)
                                       .defineShared(callee->getName().str(), callee->getFunctionType(), callee->getName().str() + ".inline");
            list[0]->setCalledFunction(copy);
        }
    }
    std::vector<llvm::Function*> unused;
    for (llvm::Function& F : m.functions())
        if (F.isDeclaration() && F.use_empty() && F.getName().str().rfind("tc_noise_", 0) == 0) unused.push_back(&F);
    for (llvm::Function* F : unused) F->eraseFromParent();
}

// The vectorising experiment (2026-11-27): kernels with proven exact reads also get a
// windows-only version (no view fallback, step 1, GEP loads, llvm.loop.parallel_accesses), chosen
// per call by a dispatcher. LLVM's loop vectorizer then widens x 8 wide (AVX2) when the
// neighbourhood loops unroll fully. Bits are unchanged (per-lane operations in the same order).
// Measured (release-native, 1080p, 1 / 12 threads, off -> on): 3x3 loop 21.8 -> 13.3 / 5.95 ->
// 5.32 ms; three taps 17.0 -> 10.4 / 5.2 -> 5.3; 3-tap loop 13.4 -> 10.4 / 5.4 -> 5.3; 9x9 blur
// unchanged (its j loop stays rolled, so x isn't innermost: 130 / 18.4 -> 20.1). With 12 threads
// these kernels are memory-bound, and compiling two versions costs 42 -> 103 ms (3x3) and
// 55 -> 90 ms (9x9) per script apply. Off: the app renders on every thread, where it gains
// nothing. Revisit for math-heavy kernels or machines with more cores per memory channel.
constexpr bool kWindowsOnlyVersion = false;

std::unique_ptr<llvm::Module> generate(llvm::LLVMContext& ctx, const ir::Function& f, const std::string& name,
                                       const llvm::DataLayout* layout) {
    auto m = std::make_unique<llvm::Module>(name, ctx);
    if (layout) m->setDataLayout(*layout);
    std::vector<int> proven, windowed;  // exact reads with proven ranges; any read with one
    for (std::size_t s = 0; s < f.samples.size(); ++s) {
        if (f.samples[s].bounded() && f.samples[s].filter == Filter::None) proven.push_back(static_cast<int>(s));
        if (f.samples[s].bounded()) windowed.push_back(static_cast<int>(s));
    }
    // The SPMD body only at step 1 (2026-12-09): kernels that gain from vector window loads only
    // (neighbourhoods) get a vector version for calls at step 1 and a scalar one for the others.
    std::pair<bool, bool> spmd{false, false};
    if (f.hoisted.empty()) {
        llvm::Module probe("probe", ctx);
        spmd = Codegen(ctx, probe, f, name).spmdChoice();
    }
    if (!f.hoisted.empty()) {
        // Hoisted loops: their tables once per call (one version: rows past a table's compute
        // in place).
        Codegen(ctx, *m, f, name, false, false, true).run();
    } else if (spmd.first && !spmd.second) {
        Codegen vec(ctx, *m, f, name + ".vector", false, true);
        vec.forceSpmd(true);
        vec.windowsAtStepOne();
        vec.run();
        Codegen scalar(ctx, *m, f, name + ".scalar", false, true);
        scalar.forceSpmd(false);
        scalar.run();
        llvm::IRBuilder<> b(ctx);
        llvm::Type* bytePtr = llvm::PointerType::getUnqual(b.getInt8Ty());
        auto* fn = llvm::Function::Create(llvm::FunctionType::get(b.getVoidTy(), {bytePtr}, false), llvm::Function::ExternalLinkage, name, m.get());
        fn->addParamAttr(0, llvm::Attribute::NoAlias);
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        llvm::Value* args = fn->getArg(0);
        b.SetInsertPoint(llvm::BasicBlock::Create(ctx, "entry", fn));
        llvm::Value* p = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), args, static_cast<std::uint64_t>(off::step));
        llvm::Value* step = b.CreateLoad(b.getInt32Ty(), b.CreateBitCast(p, llvm::PointerType::getUnqual(b.getInt32Ty())));
        llvm::Value* ok = b.CreateICmpEQ(step, b.getInt32(1));
        llvm::Value* sp = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), args, static_cast<std::uint64_t>(off::windowStride));
        llvm::Value* strides = b.CreateLoad(bytePtr, b.CreateBitCast(sp, llvm::PointerType::getUnqual(bytePtr)));
        for (int site : windowed) {  // filtered ones too: without their windows they would go lane by lane
            llvm::Value* e = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), strides, 8 * static_cast<std::uint64_t>(site));
            ok = b.CreateAnd(ok, b.CreateICmpNE(b.CreateLoad(b.getInt64Ty(), b.CreateBitCast(e, llvm::PointerType::getUnqual(b.getInt64Ty()))), b.getInt64(0)));
        }
        auto* yes = llvm::BasicBlock::Create(ctx, "vector", fn);
        auto* no = llvm::BasicBlock::Create(ctx, "scalar", fn);
        b.CreateCondBr(ok, yes, no);
        b.SetInsertPoint(yes);
        b.CreateCall(m->getFunction(name + ".vector"), {args});
        b.CreateRetVoid();
        b.SetInsertPoint(no);
        b.CreateCall(m->getFunction(name + ".scalar"), {args});
        b.CreateRetVoid();
    } else if (proven.empty() || !kWindowsOnlyVersion) {
        Codegen(ctx, *m, f, name).run();
    } else {
        // Two versions and a dispatcher: the windows-only one when the step is 1 and every proven
        // site has its window this call (the common case: KernelCall builds them per call).
        Codegen(ctx, *m, f, name + ".general", false, true).run();
        Codegen(ctx, *m, f, name + ".windows", true, true).run();
        llvm::IRBuilder<> b(ctx);
        llvm::Type* bytePtr = llvm::PointerType::getUnqual(b.getInt8Ty());
        auto* fnTy = llvm::FunctionType::get(b.getVoidTy(), {bytePtr}, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::ExternalLinkage, name, m.get());
        fn->addParamAttr(0, llvm::Attribute::NoAlias);
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        llvm::Value* args = fn->getArg(0);
        b.SetInsertPoint(llvm::BasicBlock::Create(ctx, "entry", fn));
        auto loadField = [&](llvm::Type* ty, llvm::Value* base, std::int64_t offset) {
            llvm::Value* p = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), base, static_cast<std::uint64_t>(offset));
            return b.CreateLoad(ty, b.CreateBitCast(p, llvm::PointerType::getUnqual(ty)));
        };
        llvm::Value* ok = b.CreateICmpEQ(loadField(b.getInt32Ty(), args, off::step), b.getInt32(1));
        llvm::Value* strides = loadField(bytePtr, args, off::windowStride);
        for (int site : proven)
            ok = b.CreateAnd(ok, b.CreateICmpNE(loadField(b.getInt64Ty(), strides, 8 * std::int64_t(site)), b.getInt64(0)));
        auto* yes = llvm::BasicBlock::Create(ctx, "windows", fn);
        auto* no = llvm::BasicBlock::Create(ctx, "general", fn);
        b.CreateCondBr(ok, yes, no);
        b.SetInsertPoint(yes);
        b.CreateCall(m->getFunction(name + ".windows"), {args});
        b.CreateRetVoid();
        b.SetInsertPoint(no);
        b.CreateCall(m->getFunction(name + ".general"), {args});
        b.CreateRetVoid();
    }
    inlineLoneNoise(ctx, *m);
    std::string err;
    llvm::raw_string_ostream os(err);
    if (llvm::verifyModule(*m, &os)) throw std::runtime_error("JIT: generated invalid IR: " + os.str());
    return m;
}

// The module's target triple. LLVM 21+ takes an llvm::Triple, older versions a string.
void setTargetTriple(llvm::Module& m, const llvm::TargetMachine& tm) {
#if LLVM_VERSION_MAJOR >= 21
    m.setTargetTriple(tm.getTargetTriple());
#else
    m.setTargetTriple(tm.getTargetTriple().str());
#endif
}

// Object code for a module: from the disk cache when it holds this IR, else optimised and
// compiled (and stored there). `source` says which; `prefix` starts the file's name.
enum class ObjectSource { Compiled, CompiledAndStored, Disk };
std::unique_ptr<llvm::MemoryBuffer> objectFor(Engine& e, llvm::Module& m, ObjectSource& source, const char* prefix = "") {
    const std::filesystem::path& dir = DiskCache::get().dir;
    std::string ir;
    std::filesystem::path path;
    if (!dir.empty()) {
        llvm::raw_string_ostream os(ir);
        m.print(os, nullptr);
        os.flush();
        path = diskPath(e.codeIdentity(), ir, prefix);
        if (auto obj = diskLoad(path, e.codeIdentity(), ir)) {
            source = ObjectSource::Disk;
            return obj;
        }
    }
    optimize(m, e.targetMachine());
    auto obj = e.compileObject(m);
    source = !dir.empty() && diskStore(path, e.codeIdentity(), ir, *obj) ? ObjectSource::CompiledAndStored : ObjectSource::Compiled;
    return obj;
}

// A type of another context (float, double, ints, fixed vectors, literal structs and functions of them) in
// `ctx`.
llvm::Type* typeIn(llvm::Type* t, llvm::LLVMContext& ctx) {
    if (t->isFloatTy()) return llvm::Type::getFloatTy(ctx);
    if (t->isDoubleTy()) return llvm::Type::getDoubleTy(ctx);
    if (t->isIntegerTy()) return llvm::IntegerType::get(ctx, t->getIntegerBitWidth());
    if (auto* v = llvm::dyn_cast<llvm::FixedVectorType>(t)) return llvm::FixedVectorType::get(typeIn(v->getElementType(), ctx), v->getNumElements());
    if (auto* f = llvm::dyn_cast<llvm::FunctionType>(t)) {
        std::vector<llvm::Type*> params;
        for (llvm::Type* p : f->params()) params.push_back(typeIn(p, ctx));
        return llvm::FunctionType::get(typeIn(f->getReturnType(), ctx), params, false);
    }
    if (auto* s = llvm::dyn_cast<llvm::StructType>(t)) {
        std::vector<llvm::Type*> el;
        for (llvm::Type* e : s->elements()) el.push_back(typeIn(e, ctx));
        return llvm::StructType::get(ctx, el);
    }
    throw std::logic_error("JIT: unexpected type in a shared function");
}

// Defines the shared functions `m` declares (own math, Codegen::ownMath; noise,
// Codegen::noiseShared) that this process hasn't yet: a module each, compiled once (or loaded from
// the disk cache) into the main JITDylib, which every kernel's JITDylib links against. Under
// e.mutex.
void ensureShared(Engine& e, const llvm::Module& m) {
    static const ir::Function empty;
    for (const llvm::Function& decl : m.functions()) {
        const std::string name = decl.getName().str();
        if (!decl.isDeclaration() || (name.rfind("tc_own_", 0) != 0 && name.rfind("tc_noise_", 0) != 0)) continue;
        if (e.ownDefined.count(name)) continue;
        auto ctx = std::make_unique<llvm::LLVMContext>();
        llvm::Module own(name, *ctx);
        own.setDataLayout(e.jit().getDataLayout());
        setTargetTriple(own, e.targetMachine());
        Codegen(*ctx, own, empty, "tc_shared_unused", false, true)
            .defineShared(name, llvm::cast<llvm::FunctionType>(typeIn(decl.getFunctionType(), *ctx)));
        std::string err;
        llvm::raw_string_ostream os(err);
        if (llvm::verifyModule(own, &os)) throw std::runtime_error("JIT: generated invalid shared IR: " + os.str());
        ObjectSource source;
        auto obj = objectFor(e, own, source, "own-");  // (own- files: tests count kernels apart)
        if (auto error = e.jit().addObjectFile(e.jit().getMainJITDylib(), std::move(obj)))
            throw std::runtime_error("JIT: " + errorText(std::move(error)));
        e.ownDefined.insert(name);
        ++e.stats.ownFunctions;
    }
}

}  // namespace

std::shared_ptr<const JitKernel> jitCompile(const ir::Function& f, const std::string& key) {
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    const SpmdMode mode = gSpmd;
    const std::string fullKey = mode == SpmdMode::Auto ? key : key + (mode == SpmdMode::Off ? "\x01scalar" : "\x01spmd");
    if (auto it = e.cache.find(fullKey); it != e.cache.end()) {
        ++e.stats.cacheHits;
        return it->second;
    }
    const auto t0 = std::chrono::steady_clock::now();
    // Every kernel has its own JITDylib, so one name serves all (and the IR, the disk key, doesn't
    // depend on how many kernels this process compiled before).
    const std::string name = "tc_kernel";
    auto ctx = std::make_unique<llvm::LLVMContext>();
    auto m = generate(*ctx, f, name, &e.jit().getDataLayout());
    setTargetTriple(*m, e.targetMachine());
    auto kernel = std::make_shared<JitKernel>();
    ensureShared(e, *m);
    ObjectSource source;
    auto obj = objectFor(e, *m, source);
    if (source == ObjectSource::Disk) {
        ++e.stats.diskHits;
        kernel->fromDisk = true;
    } else if (source == ObjectSource::CompiledAndStored) {
        ++e.stats.diskWrites;
    }
    kernel->fn = e.addObject<KernelFn>(std::move(obj), name);
    kernel->compileMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ++e.stats.compiles;
    e.cache.emplace(fullKey, kernel);
    return kernel;
}

std::string jitDumpIR(const ir::Function& f, bool optimized) {
    llvm::LLVMContext ctx;
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    auto m = generate(ctx, f, "kernel", &e.jit().getDataLayout());
    if (optimized) {
        setTargetTriple(*m, e.targetMachine());
        optimize(*m, e.targetMachine());
    }
    std::string s;
    llvm::raw_string_ostream os(s);
    m->print(os, nullptr);
    return os.str();
}

void jitSetSpmd(SpmdMode mode) { gSpmd = mode; }

void jitSetDiskCache(const std::string& dir) {
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    DiskCache& dc = DiskCache::get();
    dc.dir = dir;
    dc.trimmed = false;
}

std::string jitDiskCache() {
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    return DiskCache::get().dir.string();
}
SpmdMode jitSpmd() { return gSpmd; }

JitStats jitStats() {
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    return e.stats;
}

namespace detail {

void jitForgetKernels() {
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    e.cache.clear();
}

int jitSmokeAdd(int a, int b) {
    Engine& e = Engine::get();
    std::lock_guard lock(e.mutex);
    static int (*fn)(int, int) = nullptr;
    if (!fn) {
        auto ctx = std::make_unique<llvm::LLVMContext>();
        auto m = std::make_unique<llvm::Module>("smoke", *ctx);
        m->setDataLayout(e.jit().getDataLayout());
        llvm::IRBuilder<> ir(*ctx);
        auto* i32 = ir.getInt32Ty();
        auto* f = llvm::Function::Create(llvm::FunctionType::get(i32, {i32, i32}, false),
                                         llvm::Function::ExternalLinkage, "tc_smoke_add", m.get());
        ir.SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", f));
        ir.CreateRet(ir.CreateAdd(f->getArg(0), f->getArg(1)));
        fn = e.add<int (*)(int, int)>(std::move(m), std::move(ctx), "tc_smoke_add");
    }
    return fn(a, b);
}

}  // namespace detail

}  // namespace tc::expr
