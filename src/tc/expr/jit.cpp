// LLVM ORC JIT for expression kernels. All LLVM use is in this file.
#include "tc/expr/jit.h"

#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>

namespace tc::expr {

namespace {

// ---- LLVM version shims (14 .. current) ----------------------------------------------------

template <class Fn>
Fn symbolToFunction(const llvm::orc::LLJIT& /*jit*/,
#if LLVM_VERSION_MAJOR >= 15
                    llvm::orc::ExecutorAddr addr) {
    return addr.toPtr<Fn>();
#else
                    llvm::JITEvaluatedSymbol sym) {
    return reinterpret_cast<Fn>(static_cast<std::uintptr_t>(sym.getAddress()));
#endif
}

std::string errorText(llvm::Error e) {
    std::string s;
    llvm::raw_string_ostream os(s);
    os << e;
    return os.str();
}

// One LLJIT for the process. Kernels are added to its main JITDylib, which also sees the
// process's symbols (libm: tan, atan2, ...). Access is serialised by `mutex`.
class Engine {
public:
    static Engine& get() {
        static Engine e;
        return e;
    }

    std::mutex mutex;

    llvm::orc::LLJIT& jit() { return *jit_; }

    // Adds a module and returns the address of `name` in it.
    template <class Fn>
    Fn add(std::unique_ptr<llvm::Module> m, std::unique_ptr<llvm::LLVMContext> ctx, const std::string& name) {
        if (llvm::verifyModule(*m, &llvm::errs())) throw std::runtime_error("JIT: generated module is invalid");
        if (auto err = jit_->addIRModule(llvm::orc::ThreadSafeModule(std::move(m), std::move(ctx))))
            throw std::runtime_error("JIT: " + errorText(std::move(err)));
        auto sym = jit_->lookup(name);
        if (!sym) throw std::runtime_error("JIT: " + errorText(sym.takeError()));
        return symbolToFunction<Fn>(*jit_, *sym);
    }

private:
    Engine() {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        auto jit = llvm::orc::LLJITBuilder().create();
        if (!jit) throw std::runtime_error("JIT: " + errorText(jit.takeError()));
        jit_ = std::move(*jit);
        auto gen = llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
            jit_->getDataLayout().getGlobalPrefix());
        if (!gen) throw std::runtime_error("JIT: " + errorText(gen.takeError()));
        jit_->getMainJITDylib().addGenerator(std::move(*gen));
    }

    std::unique_ptr<llvm::orc::LLJIT> jit_;
};

}  // namespace

namespace detail {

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
