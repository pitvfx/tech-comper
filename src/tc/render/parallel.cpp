#include "tc/render/parallel.h"

#if defined(TC_HAS_THREADS)
// collaborative_call_once is a preview feature in oneTBB 2021.5 (Ubuntu 22.04's).
#define TBB_PREVIEW_COLLABORATIVE_CALL_ONCE 1
#include <tbb/blocked_range.h>
#include <tbb/collaborative_call_once.h>
#include <tbb/parallel_for.h>
#include <tbb/partitioner.h>
#include <tbb/task_arena.h>
#else
#include <mutex>
#endif

namespace tc::render::detail {

#if defined(TC_HAS_THREADS)

void parallelFor(int n, const std::function<void(int)>& body) {
    if (n <= 0) return;
    if (n == 1) {
        body(0);
        return;
    }
    // simple_partitioner + grain 1: one task per item. The items are heavy and uneven (a tile at
    // the frame's edge, a strip of sky vs one of geometry), so chunking them would idle threads.
    //
    // An isolated context: by default a throw in one loop cancels every loop nested in it, also
    // those running inside another item's tile render, and a cancelled loop returns normally with
    // items skipped. That render would then finish with holes and be cached. Isolated, a loop
    // either runs every item or throws; a failure only skips items that haven't started.
    tbb::task_group_context context(tbb::task_group_context::isolated);
    tbb::parallel_for(
        tbb::blocked_range<int>(0, n, 1),
        [&](const tbb::blocked_range<int>& r) {
            for (int i = r.begin(); i != r.end(); ++i) body(i);
        },
        tbb::simple_partitioner(), context);
}

int currentConcurrency() { return tbb::this_task_arena::max_concurrency(); }

struct OnceFlag::Impl {
    tbb::collaborative_once_flag flag;
};

void callOnce(OnceFlag& flag, const std::function<void()>& body) { tbb::collaborative_call_once(flag.impl_->flag, body); }

struct Arena::Impl {
    tbb::task_arena arena;
    explicit Impl(int threads) : arena(threads > 0 ? threads : tbb::task_arena::automatic) { arena.initialize(); }
};

Arena::Arena(int threads) : impl_(std::make_unique<Impl>(threads)) {}
void Arena::execute(const std::function<void()>& f) { impl_->arena.execute(f); }
int Arena::concurrency() const { return impl_->arena.max_concurrency(); }

#else

void parallelFor(int n, const std::function<void(int)>& body) {
    for (int i = 0; i < n; ++i) body(i);
}

int currentConcurrency() { return 1; }

// Without TBB, callers are separate std::threads (or one), so blocking is fine.
struct OnceFlag::Impl {
    std::once_flag flag;
};

void callOnce(OnceFlag& flag, const std::function<void()>& body) { std::call_once(flag.impl_->flag, body); }

struct Arena::Impl {};

Arena::Arena(int) : impl_(std::make_unique<Impl>()) {}
void Arena::execute(const std::function<void()>& f) { f(); }
int Arena::concurrency() const { return 1; }

#endif

OnceFlag::OnceFlag() : impl_(std::make_unique<Impl>()) {}
OnceFlag::~OnceFlag() = default;
Arena::~Arena() = default;

}  // namespace tc::render::detail
