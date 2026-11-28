#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <future>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace labchat::storage {
struct QueueFull : std::runtime_error {
    QueueFull() : std::runtime_error("business queue is full") {}
};

// The database pool owns blocking storage work so socket/coroutine workers do
// not wait while a MySQL query is in flight.
class DatabaseThreadPool {
public:
    explicit DatabaseThreadPool(std::size_t count = 2, std::size_t capacity = 4096);
    ~DatabaseThreadPool();

    DatabaseThreadPool(const DatabaseThreadPool&) = delete;
    DatabaseThreadPool& operator=(const DatabaseThreadPool&) = delete;

    template <typename Function, typename... Args>
    auto submit(Function&& function, Args&&... args)
        -> std::future<std::invoke_result_t<Function, Args...>> {
        using Result = std::invoke_result_t<Function, Args...>;
        using Bound = std::decay_t<Function>;
        using Arguments = std::tuple<std::decay_t<Args>...>;

        auto bound = [fn = Bound(std::forward<Function>(function)),
                      arguments = Arguments(std::forward<Args>(args)...)]
                     () mutable -> Result {
            return std::apply(
                [&fn](auto&&... values) -> Result {
                    return std::invoke(std::move(fn),
                                       std::forward<decltype(values)>(values)...);
                },
                std::move(arguments));
        };

        std::packaged_task<Result()> task(std::move(bound));
        auto result = task.get_future();
        {
            std::lock_guard lock(mutex_);
            if (stopping_)
                throw std::runtime_error("database thread pool is stopped");
            if (jobs_.size() >= capacity_) throw QueueFull();
            jobs_.emplace_back(
                [task = std::move(task)]() mutable { task(); });
        }
        condition_.notify_one();
        return result;
    }

    void wait_idle();
    void shutdown();

private:
    void worker_loop();

    std::vector<std::thread> workers_;
    std::deque<std::packaged_task<void()>> jobs_;
    std::mutex mutex_;
    std::condition_variable condition_;
    std::condition_variable idle_;
    std::size_t active_{};
    bool stopping_{};
    std::size_t capacity_;
};

}  // namespace labchat::storage
