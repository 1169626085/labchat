#pragma once

#include "operation.hpp"
#include "task.hpp"
#include "worker_pool.hpp"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <liburing.h>
#include <mutex>
#include <sys/socket.h>
#include <thread>
#include <unordered_set>
#include <functional>

namespace labchat::coro {

class Awaiter {
public:
    Awaiter(class UringExecutor* executor,
            Operation* operation,
            int immediate_result = -ENOMEM) noexcept
        : executor_(executor),
          operation_(operation),
          immediate_result_(immediate_result) {}

    bool await_ready() const noexcept {
        return operation_ == nullptr;
    }

    bool await_suspend(std::coroutine_handle<> continuation) noexcept;
    int await_resume();

private:
    class UringExecutor* executor_{};
    Operation* operation_{};
    int immediate_result_{-ENOMEM};
};

class UringExecutor {
public:
    explicit UringExecutor(
        std::size_t operation_capacity = 8192,
        std::size_t worker_count = std::thread::hardware_concurrency());
    ~UringExecutor();

    UringExecutor(const UringExecutor&) = delete;
    UringExecutor& operator=(const UringExecutor&) = delete;

    bool stopping() const noexcept {
        return stopping_.load(std::memory_order_acquire);
    }

    void request_stop() noexcept {
        stopping_.store(true, std::memory_order_release);
    }

    void shutdown();

    void spawn(Task<void> task);

    // Schedule a small shard-owned callback on this executor's worker pool.
    bool post(std::function<void()> job);

    Awaiter async_accept(int fd, sockaddr* address,
                         socklen_t* address_length,
                         int timeout_seconds = 1);

    Awaiter async_recv(int fd, void* buffer, std::size_t length,
                       int timeout_seconds = 300);

    Awaiter async_send(int fd, const void* buffer, std::size_t length,
                       int flags = MSG_NOSIGNAL,
                       int timeout_seconds = 30);

private:
    friend class Awaiter;

    Operation* make_operation(OperationKind kind);
    bool submit(Operation* operation) noexcept;
    void mark_submission_failed(Operation* operation) noexcept;
    void post_resume(Operation* operation);
    void on_cqe(CompletionTag* tag, int result);
    void fail_active_operations(int result) noexcept;
    void finish(Operation* operation);
    void maybe_release(Operation* operation);
    void completion_loop();
    void cancel_all() noexcept;

    io_uring ring_{};
    OperationPool operations_;
    WorkerPool workers_;

    std::mutex submit_mutex_;
    std::thread completion_thread_;

    std::atomic<bool> stopping_{false};
    std::atomic<bool> shutdown_started_{false};
    std::atomic<bool> completion_failed_{false};
    std::atomic<std::size_t> active_operations_{0};

    std::mutex active_mutex_;
    std::condition_variable active_condition_;
    std::unordered_set<Operation*> active_set_;
};

}  // namespace labchat::coro
