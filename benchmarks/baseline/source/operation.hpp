#pragma once

#include <coroutine>
#include <cstddef>
#include <liburing.h>
#include <memory>
#include <mutex>
#include <sys/socket.h>
#include <vector>

namespace labchat::coro {

class UringExecutor;

enum class OperationKind { Accept, Recv, Send };

struct Operation;

struct CompletionTag {
    Operation* operation{};
    bool timeout{};
};

struct Operation {
    OperationKind kind{OperationKind::Recv};
    UringExecutor* executor{};
    std::coroutine_handle<> continuation{};

    int fd{-1};
    void* buffer{};
    std::size_t length{};
    int flags{};
    sockaddr* address{};
    socklen_t* address_length{};

    int timeout_seconds{};
    __kernel_timespec timeout{};

    int result{};
    int main_result{};
    int timeout_result{};
    bool main_done{};
    bool timeout_done{};
    bool timed_out{};
    bool resume_posted{};
    bool resume_finished{};
    bool active_registered{};
    bool released{};

    CompletionTag main_tag{this, false};
    CompletionTag timeout_tag{this, true};
    mutable std::mutex state_mutex;

    void reset();
};

class OperationPool {
public:
    explicit OperationPool(std::size_t capacity);

    OperationPool(const OperationPool&) = delete;
    OperationPool& operator=(const OperationPool&) = delete;

    Operation* acquire();
    void release(Operation* operation);

private:
    std::vector<std::unique_ptr<Operation>> storage_;
    std::vector<Operation*> free_;
    std::mutex mutex_;
};

}  // namespace labchat::coro
