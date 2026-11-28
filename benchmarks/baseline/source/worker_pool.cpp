#include "worker_pool.hpp"

#include <cstdio>

namespace labchat::coro {

WorkerPool::WorkerPool(std::size_t count) {
    if (count == 0)
        count = 1;
    workers_.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        workers_.emplace_back([this] { worker_loop(); });
}

WorkerPool::~WorkerPool() {
    shutdown();
}

bool WorkerPool::post(std::function<void()> job) {
    if (!job)
        return false;
    {
        std::lock_guard lock(mutex_);
        if (stopping_)
            return false;
        jobs_.push_back(std::move(job));
    }
    condition_.notify_one();
    return true;
}

void WorkerPool::wait_idle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] {
        return jobs_.empty() && active_ == 0;
    });
}

void WorkerPool::shutdown() {
    {
        std::lock_guard lock(mutex_);
        if (stopping_ && workers_.empty())
            return;
        stopping_ = true;
    }
    condition_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable())
            worker.join();
    }
    workers_.clear();
}

void WorkerPool::worker_loop() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(mutex_);
            condition_.wait(lock, [this] {
                return stopping_ || !jobs_.empty();
            });
            if (stopping_ && jobs_.empty())
                return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
            ++active_;
        }

        try {
            job();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "worker exception: %s\n", error.what());
        } catch (...) {
            std::fprintf(stderr, "worker exception: unknown\n");
        }

        {
            std::lock_guard lock(mutex_);
            --active_;
        }
        idle_.notify_all();
    }
}

}  // namespace labchat::coro
