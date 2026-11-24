#pragma once

#include <functional>
#include <memory>

// The evaluator's only view of threading. With TC_HAS_THREADS these run on oneTBB; without it
// they are serial (parallelFor is a loop, Arena::execute a call), so the core builds with only a
// compiler and CMake. No TBB types appear here: TBB is private to tc_render.
//
// The callables run per tile or per strip, never per pixel, so std::function costs nothing
// measurable.
namespace tc::render {

#if defined(TC_HAS_THREADS)
inline constexpr bool kThreadsAvailable = true;
#else
inline constexpr bool kThreadsAvailable = false;
#endif

namespace detail {

// Calls body(i) for i in [0, n), in parallel and in any order; every index is its own task (the
// items are tiles or strips: few and heavy). Exceptions propagate to the caller.
void parallelFor(int n, const std::function<void(int)>& body);
// Threads parallelFor can use from here (the current arena's; 1 without TBB).
int currentConcurrency();

// Runs `body` once per flag, however many threads call. With threads, callers that find it running
// help with the parallel work inside it instead of blocking, and it runs isolated: a thread waiting
// inside it only takes tasks spawned by it, so it can't pick up outer work that waits for this
// same flag. If body throws, the exception reaches that caller and the next caller runs body again.
class OnceFlag {
public:
    OnceFlag();
    ~OnceFlag();
    OnceFlag(const OnceFlag&) = delete;
    OnceFlag& operator=(const OnceFlag&) = delete;

private:
    friend void callOnce(OnceFlag&, const std::function<void()>&);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
void callOnce(OnceFlag& flag, const std::function<void()>& body);

// A pool of `threads` threads (0: all logical CPUs) that the evaluator's work runs in. execute()
// may be called from any thread, also concurrently; calling it from inside the arena just runs f.
class Arena {
public:
    explicit Arena(int threads);
    ~Arena();
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    void execute(const std::function<void()>& f);
    int concurrency() const;  // threads used, including the caller (1 without TBB)

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace detail
}  // namespace tc::render
