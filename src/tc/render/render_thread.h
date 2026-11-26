#pragma once

#include <atomic>
#include <functional>
#include <memory>

// One background thread that runs render jobs, latest first: submitting a job cancels the one
// running (it stops at its next checkpoint) and replaces any still queued. For UIs (the viewer)
// that must never wait for pixels. Qt-free: a job reports its result however its owner likes (a
// queued Qt call, a callback).
namespace tc::render {

class RenderThread {
public:
    // A job gets the cancel flag to put in its RenderContexts (graph::RenderContext::cancel).
    // It ends early by throwing graph::RenderCancelled (or by returning); any exception is caught
    // and dropped, so a job reports its own errors.
    using Job = std::function<void(const std::atomic<bool>& cancel)>;

    RenderThread();
    // stop(), then the thread ends.
    ~RenderThread();
    RenderThread(const RenderThread&) = delete;
    RenderThread& operator=(const RenderThread&) = delete;

    // Cancels the running job and queues `job` instead of any queued one; returns at once.
    void submit(Job job);
    // Cancels the running job and drops the queued one; returns at once.
    void cancel();
    // cancel(), then waits until no job runs: afterwards nothing reads the nodes, so they can be
    // edited (a Graph's edit guard). Waits at most one checkpoint interval of the running job
    // (a strip of rows, a band). Never call it from inside a job.
    void stop();
    // A job is running or queued.
    bool busy() const;
    // Jobs that have started (for tests).
    int started() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace tc::render
