#pragma once

#include <coroutine>
#include <exception>
#include <optional>
#include <stdexcept>
#include <utility>

namespace labchat::coro {

template <typename T>
class Task {
public:
    struct promise_type;
    using handle_type = std::coroutine_handle<promise_type>;

    struct promise_type {
        std::optional<T> value;
        std::exception_ptr exception;
        std::coroutine_handle<> continuation{};

        Task get_return_object() noexcept {
            return Task{handle_type::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }

            std::coroutine_handle<> await_suspend(handle_type handle) noexcept {
                if (handle.promise().continuation)
                    return handle.promise().continuation;
                handle.destroy();
                return std::noop_coroutine();
            }

            void await_resume() const noexcept {}
        };

        FinalAwaiter final_suspend() const noexcept { return {}; }

        template <typename U>
        void return_value(U&& result) {
            value.emplace(std::forward<U>(result));
        }

        void unhandled_exception() noexcept {
            exception = std::current_exception();
        }
    };

    struct Awaiter {
        handle_type handle{};

        bool await_ready() const noexcept {
            return !handle || handle.done();
        }

        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<> parent) noexcept {
            handle.promise().continuation = parent;
            return handle;
        }

        T await_resume() {
            if (!handle)
                throw std::logic_error("awaited empty Task");
            auto exception = handle.promise().exception;
            if (exception) {
                handle.destroy();
                handle = {};
                std::rethrow_exception(exception);
            }
            if (!handle.promise().value) {
                handle.destroy();
                handle = {};
                throw std::logic_error("Task completed without a value");
            }
            T result = std::move(*handle.promise().value);
            handle.destroy();
            handle = {};
            return result;
        }
    };

    Task() = default;
    explicit Task(handle_type handle) : handle_(handle) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    Task(Task&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            if (handle_)
                handle_.destroy();
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~Task() {
        if (handle_)
            handle_.destroy();
    }

    handle_type release() noexcept {
        return std::exchange(handle_, {});
    }

    Awaiter operator co_await() && noexcept {
        return Awaiter{release()};
    }

private:
    handle_type handle_{};
};

template <>
class Task<void> {
public:
    struct promise_type;
    using handle_type = std::coroutine_handle<promise_type>;

    struct promise_type {
        std::exception_ptr exception;
        std::coroutine_handle<> continuation{};

        Task get_return_object() noexcept {
            return Task{handle_type::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }

            std::coroutine_handle<> await_suspend(handle_type handle) noexcept {
                if (handle.promise().continuation)
                    return handle.promise().continuation;
                handle.destroy();
                return std::noop_coroutine();
            }

            void await_resume() const noexcept {}
        };

        FinalAwaiter final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}

        void unhandled_exception() noexcept {
            exception = std::current_exception();
        }
    };

    struct Awaiter {
        handle_type handle{};

        bool await_ready() const noexcept {
            return !handle || handle.done();
        }

        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<> parent) noexcept {
            handle.promise().continuation = parent;
            return handle;
        }

        void await_resume() {
            if (!handle)
                throw std::logic_error("awaited empty Task");
            auto exception = handle.promise().exception;
            handle.destroy();
            handle = {};
            if (exception)
                std::rethrow_exception(exception);
        }
    };

    Task() = default;
    explicit Task(handle_type handle) : handle_(handle) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    Task(Task&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            if (handle_)
                handle_.destroy();
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~Task() {
        if (handle_)
            handle_.destroy();
    }

    handle_type release() noexcept {
        return std::exchange(handle_, {});
    }

    Awaiter operator co_await() && noexcept {
        return Awaiter{release()};
    }

private:
    handle_type handle_{};
};

}  // namespace labchat::coro
