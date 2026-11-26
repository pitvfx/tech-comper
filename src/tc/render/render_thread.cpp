#include "tc/render/render_thread.h"

#include <cassert>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace tc::render {

struct RenderThread::State {
    mutable std::mutex mutex;
    std::condition_variable wake;  // a job was queued, or quit
    std::condition_variable idle;  // a job finished
    Job queued;
    bool running = false;
    bool quit = false;
    int started = 0;
    std::atomic<bool> cancel{false};
    std::thread thread;

    void run() {
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return quit || queued; });
            if (quit) return;
            Job job = std::move(queued);
            queued = nullptr;
            running = true;
            ++started;
            cancel.store(false, std::memory_order_relaxed);
            lock.unlock();
            try {
                job(cancel);
            } catch (...) {
                // Cancelled, or the job's own error it didn't report: either way the thread goes on.
            }
            job = nullptr;  // its captures go before the job counts as finished
            lock.lock();
            running = false;
            idle.notify_all();
        }
    }
};

RenderThread::RenderThread() : state_(std::make_unique<State>()) {
    state_->thread = std::thread([s = state_.get()] { s->run(); });
}

RenderThread::~RenderThread() {
    stop();
    {
        std::lock_guard lock(state_->mutex);
        state_->quit = true;
    }
    state_->wake.notify_all();
    state_->thread.join();
}

void RenderThread::submit(Job job) {
    {
        std::lock_guard lock(state_->mutex);
        if (state_->running) state_->cancel.store(true, std::memory_order_relaxed);
        state_->queued = std::move(job);
    }
    state_->wake.notify_all();
}

void RenderThread::cancel() {
    Job dropped;  // destroyed outside the lock
    std::lock_guard lock(state_->mutex);
    if (state_->running) state_->cancel.store(true, std::memory_order_relaxed);
    dropped = std::move(state_->queued);
    state_->queued = nullptr;
}

void RenderThread::stop() {
    assert(std::this_thread::get_id() != state_->thread.get_id() && "RenderThread::stop from inside a job");
    cancel();
    std::unique_lock lock(state_->mutex);
    state_->idle.wait(lock, [&] { return !state_->running; });
}

bool RenderThread::busy() const {
    std::lock_guard lock(state_->mutex);
    return state_->running || state_->queued;
}

int RenderThread::started() const {
    std::lock_guard lock(state_->mutex);
    return state_->started;
}

}  // namespace tc::render
