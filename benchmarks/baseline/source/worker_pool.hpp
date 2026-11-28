#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace labchat::coro {

class WorkerPool {
public:
    explicit WorkerPool(std::size_t count);
    ~WorkerPool();

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    bool post(std::function<void()> job);
    void wait_idle();
    void shutdown();

private:
    void worker_loop();

    std::vector<std::thread> workers_;
    std::deque<std::function<void()>> jobs_;
    std::mutex mutex_;
    std::condition_variable condition_;
    std::condition_variable idle_;
    std::size_t active_ = 0;
    bool stopping_ = false;
};

}  // namespace labchat::coro
