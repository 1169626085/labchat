#include "uring_executor.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <system_error>
#include <utility>
#include <vector>

namespace labchat::coro {

UringExecutor::UringExecutor(std::size_t operation_capacity,
                             std::size_t worker_count)
    : operations_(operation_capacity),
      workers_(worker_count == 0 ? 1 : worker_count) {
    int ret = io_uring_queue_init(4096, &ring_, 0);
    if (ret < 0) {
        throw std::system_error(-ret, std::system_category(),
                                "io_uring_queue_init");
    }
    completion_thread_ = std::thread([this] { completion_loop(); });
}

UringExecutor::~UringExecutor() {
    shutdown();
}

void UringExecutor::shutdown() {
    bool expected = false;
    if (!shutdown_started_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        return;
    }

    request_stop();
    cancel_all();
    {
        std::unique_lock lock(active_mutex_);
        active_condition_.wait(lock, [this] {
            return active_operations_.load(std::memory_order_acquire) == 0 ||
                   completion_failed_.load(std::memory_order_acquire);
        });
    }
    if (completion_thread_.joinable())
        completion_thread_.join();
    workers_.wait_idle();
    workers_.shutdown();
    io_uring_queue_exit(&ring_);
}

void UringExecutor::spawn(Task<void> task) {
    auto handle = task.release();
    if (!handle)
        return;
    if (!post([handle] { handle.resume(); }))
        handle.destroy();
}

bool UringExecutor::post(std::function<void()> job) {
    return workers_.post(std::move(job));
}

Awaiter UringExecutor::async_accept(
    int fd, sockaddr* address, socklen_t* address_length,
    int timeout_seconds) {
    Operation* operation = make_operation(OperationKind::Accept);
    if (!operation)
        return Awaiter(this, nullptr);
    operation->fd = fd;
    operation->address = address;
    operation->address_length = address_length;
    operation->timeout_seconds = timeout_seconds;
    return Awaiter(this, operation);
}

Awaiter UringExecutor::async_recv(
    int fd, void* buffer, std::size_t length, int timeout_seconds) {
    Operation* operation = make_operation(OperationKind::Recv);
    if (!operation)
        return Awaiter(this, nullptr);
    operation->fd = fd;
    operation->buffer = buffer;
    operation->length = length;
    operation->timeout_seconds = timeout_seconds;
    return Awaiter(this, operation);
}

Awaiter UringExecutor::async_send(
    int fd, const void* buffer, std::size_t length,
    int flags, int timeout_seconds) {
    Operation* operation = make_operation(OperationKind::Send);
    if (!operation)
        return Awaiter(this, nullptr);
    operation->fd = fd;
    operation->buffer = const_cast<void*>(buffer);
    operation->length = length;
    operation->flags = flags;
    operation->timeout_seconds = timeout_seconds;
    return Awaiter(this, operation);
}

Operation* UringExecutor::make_operation(OperationKind kind) {
    if (stopping())
        return nullptr;
    Operation* operation = operations_.acquire();
    if (operation)
        operation->kind = kind;
    return operation;
}

bool UringExecutor::submit(Operation* operation) noexcept {
    if (stopping())
        return false;

    std::lock_guard lock(submit_mutex_);
    if (io_uring_sq_space_left(&ring_) < 2) {
        int ret = io_uring_submit(&ring_);
        if (ret < 0 || io_uring_sq_space_left(&ring_) < 2)
            return false;
    }

    io_uring_sqe* main_sqe = io_uring_get_sqe(&ring_);
    io_uring_sqe* timer_sqe = io_uring_get_sqe(&ring_);
    if (!main_sqe || !timer_sqe)
        return false;

    switch (operation->kind) {
    case OperationKind::Accept:
        io_uring_prep_accept(main_sqe, operation->fd,
                             operation->address, operation->address_length,
                             SOCK_NONBLOCK | SOCK_CLOEXEC);
        break;
    case OperationKind::Recv:
        io_uring_prep_recv(main_sqe, operation->fd, operation->buffer,
                           operation->length, operation->flags);
        break;
    case OperationKind::Send:
        io_uring_prep_send(main_sqe, operation->fd, operation->buffer,
                           operation->length, operation->flags);
        break;
    }

    main_sqe->flags |= IOSQE_IO_LINK;
    io_uring_sqe_set_data(main_sqe, &operation->main_tag);

    operation->timeout.tv_sec = operation->timeout_seconds;
    operation->timeout.tv_nsec = 0;
    io_uring_prep_link_timeout(timer_sqe, &operation->timeout, 0);
    io_uring_sqe_set_data(timer_sqe, &operation->timeout_tag);

    operation->executor = this;
    {
        std::lock_guard state_lock(operation->state_mutex);
        operation->active_registered = true;
    }
    {
        std::lock_guard active_lock(active_mutex_);
        active_set_.insert(operation);
        active_operations_.fetch_add(1, std::memory_order_release);
    }

    int ret = io_uring_submit(&ring_);
    if (ret < 0) {
        {
            std::lock_guard state_lock(operation->state_mutex);
            operation->active_registered = false;
        }
        {
            std::lock_guard active_lock(active_mutex_);
            active_set_.erase(operation);
            active_operations_.fetch_sub(1, std::memory_order_release);
        }
        return false;
    }
    return true;
}

void UringExecutor::mark_submission_failed(Operation* operation) noexcept {
    std::lock_guard lock(operation->state_mutex);
    operation->result = -EIO;
    operation->main_done = true;
    operation->timeout_done = true;
}

void UringExecutor::post_resume(Operation* operation) {
    auto continuation = operation->continuation;
    if (!continuation)
        return;
    if (!workers_.post([continuation] { continuation.resume(); }))
        continuation.resume();
}

void UringExecutor::on_cqe(CompletionTag* tag, int result) {
    Operation* operation = tag->operation;
    bool resume = false;
    {
        std::lock_guard lock(operation->state_mutex);
        if (tag->timeout) {
            operation->timeout_done = true;
            operation->timeout_result = result;
            if (result == -ETIME && !operation->main_done) {
                operation->timed_out = true;
                operation->result = -ETIME;
            }
        } else {
            operation->main_done = true;
            operation->main_result = result;
            if (result == -ETIME)
                operation->result = result;
        }

        if (operation->timed_out) {
            resume = !operation->resume_posted;
        } else if (operation->main_done &&
                   (operation->main_result != -ECANCELED ||
                    operation->timeout_done)) {
            operation->result = operation->main_result;
            if (operation->main_result == -ECANCELED &&
                operation->timeout_result == -ETIME) {
                operation->result = -ETIME;
            }
            resume = !operation->resume_posted;
        }
        if (resume)
            operation->resume_posted = true;
    }

    if (resume)
        post_resume(operation);
    maybe_release(operation);
}

void UringExecutor::finish(Operation* operation) {
    {
        std::lock_guard lock(operation->state_mutex);
        operation->resume_finished = true;
    }
    maybe_release(operation);
}

void UringExecutor::maybe_release(Operation* operation) {
    bool release = false;
    bool active_registered = false;
    {
        std::lock_guard lock(operation->state_mutex);
        if (!operation->released && operation->main_done &&
            operation->timeout_done && operation->resume_finished) {
            operation->released = true;
            active_registered = operation->active_registered;
            operation->active_registered = false;
            release = true;
        }
    }
    if (!release)
        return;

    if (active_registered) {
        std::lock_guard active_lock(active_mutex_);
        active_set_.erase(operation);
        active_operations_.fetch_sub(1, std::memory_order_release);
    }
    active_condition_.notify_all();
    operations_.release(operation);
}

void UringExecutor::cancel_all() noexcept {
    std::vector<Operation*> pending;
    {
        std::lock_guard lock(active_mutex_);
        pending.assign(active_set_.begin(), active_set_.end());
    }
    if (pending.empty())
        return;

    std::lock_guard lock(submit_mutex_);
    for (Operation* operation : pending) {
        if (io_uring_sq_space_left(&ring_) == 0 &&
            io_uring_submit(&ring_) < 0) {
            break;
        }
        io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (!sqe)
            break;
        io_uring_prep_cancel64(
            sqe, reinterpret_cast<std::uint64_t>(&operation->main_tag), 0);
    }
    io_uring_submit(&ring_);
}

void UringExecutor::fail_active_operations(int result) noexcept {
    std::vector<Operation*> pending;
    {
        std::lock_guard lock(active_mutex_);
        pending.assign(active_set_.begin(), active_set_.end());
    }

    for (Operation* operation : pending) {
        bool resume = false;
        {
            std::lock_guard lock(operation->state_mutex);
            operation->result = result;
            operation->main_result = result;
            operation->timeout_result = -ECANCELED;
            operation->main_done = true;
            operation->timeout_done = true;
            operation->timed_out = false;
            if (!operation->resume_posted) {
                operation->resume_posted = true;
                resume = true;
            }
        }
        if (resume)
            post_resume(operation);
        maybe_release(operation);
    }
}

void UringExecutor::completion_loop() {
    for (;;) {
        __kernel_timespec wait_time{0, 100 * 1000 * 1000};
        io_uring_cqe* cqe = nullptr;
        int ret = io_uring_wait_cqe_timeout(&ring_, &cqe, &wait_time);
        if (ret == -ETIME) {
            if (stopping() &&
                active_operations_.load(std::memory_order_acquire) == 0) {
                break;
            }
            continue;
        }
        if (ret == -EINTR)
            continue;
        if (ret < 0) {
            std::fprintf(stderr, "io_uring_wait_cqe_timeout: %s (%d)\n",
                         std::strerror(-ret), ret);
            completion_failed_.store(true, std::memory_order_release);
            fail_active_operations(-EIO);
            break;
        }

        auto* tag = static_cast<CompletionTag*>(
            io_uring_cqe_get_data(cqe));
        if (tag)
            on_cqe(tag, cqe->res);
        io_uring_cqe_seen(&ring_, cqe);

        if (stopping() &&
            active_operations_.load(std::memory_order_acquire) == 0) {
            break;
        }
    }
}

bool Awaiter::await_suspend(
    std::coroutine_handle<> continuation) noexcept {
    if (!operation_)
        return false;
    operation_->continuation = continuation;
    if (executor_->submit(operation_))
        return true;
    executor_->mark_submission_failed(operation_);
    return false;
}

int Awaiter::await_resume() {
    if (!operation_) {
        throw std::system_error(-immediate_result_, std::system_category(),
                                "operation pool exhausted");
    }
    int result;
    {
        std::lock_guard lock(operation_->state_mutex);
        result = operation_->result;
    }
    executor_->finish(operation_);
    if (result < 0)
        throw std::system_error(-result, std::system_category(),
                                "io_uring operation");
    return result;
}

}  // namespace labchat::coro
