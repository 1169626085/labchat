#include "database_pool.hpp"

#include <cstdio>
#include <stdexcept>

namespace labchat::storage {

DatabaseThreadPool::DatabaseThreadPool(std::size_t count, std::size_t capacity)
    : capacity_(capacity ? capacity : 1) {
    if (count == 0)
        count = 1;
    workers_.reserve(count);
    for (std::size_t index = 0; index < count; ++index)
        workers_.emplace_back([this] { worker_loop(); });
}

DatabaseThreadPool::~DatabaseThreadPool() {
    shutdown();
}

void DatabaseThreadPool::wait_idle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] { return jobs_.empty() && active_ == 0; });
}

void DatabaseThreadPool::shutdown() {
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

void DatabaseThreadPool::worker_loop() {
    for (;;) {
        std::packaged_task<void()> job;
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
            std::fprintf(stderr, "database worker exception: %s\n",
                         error.what());
        } catch (...) {
            std::fprintf(stderr, "database worker exception: unknown\n");
        }

        {
            std::lock_guard lock(mutex_);
            --active_;
        }
        idle_.notify_all();
    }
}

}  // namespace labchat::storage
