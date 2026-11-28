#pragma once

#include "uring_executor.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace labchat::relay {

// A bounded queue with many producers and one draining consumer. The mutex is
// deliberately small and keeps the backpressure policy explicit at the edge.
template <typename T>
class BoundedMpscQueue {
public:
    explicit BoundedMpscQueue(std::size_t capacity)
        : capacity_(capacity == 0 ? 1 : capacity) {}

    BoundedMpscQueue(const BoundedMpscQueue&) = delete;
    BoundedMpscQueue& operator=(const BoundedMpscQueue&) = delete;

    bool try_push(T value) {
        std::lock_guard lock(mutex_);
        if (closed_ || values_.size() >= capacity_)
            return false;
        values_.push_back(std::move(value));
        const auto depth = values_.size();
        auto high = high_watermark_.load(std::memory_order_relaxed);
        while (depth > high &&
               !high_watermark_.compare_exchange_weak(
                   high, depth, std::memory_order_release,
                   std::memory_order_relaxed)) {}
        return true;
    }

    bool try_pop(T& value) {
        std::lock_guard lock(mutex_);
        if (values_.empty())
            return false;
        value = std::move(values_.front());
        values_.pop_front();
        return true;
    }

    void close() {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }

    bool empty() const {
        std::lock_guard lock(mutex_);
        return values_.empty();
    }

    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return values_.size();
    }

    std::size_t high_watermark() const noexcept {
        return high_watermark_.load(std::memory_order_acquire);
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::deque<T> values_;
    std::atomic<std::size_t> high_watermark_{0};
    bool closed_{false};
};

struct ShardMetrics {
    std::size_t shard_id{};
    std::size_t connections{};
    std::size_t queue_size{};
    std::size_t queue_high_watermark{};
    std::uint64_t received_messages{};
    std::uint64_t sent_messages{};
    std::uint64_t rejected_tasks{};
    std::uint64_t closed_connections{};
};

class IoShard {
public:
    using Job = std::function<void()>;

    IoShard(std::size_t shard_id,
            std::size_t queue_capacity,
            std::size_t operation_capacity,
            std::size_t worker_count);
    ~IoShard();

    IoShard(const IoShard&) = delete;
    IoShard& operator=(const IoShard&) = delete;

    std::size_t id() const noexcept { return id_; }
    coro::UringExecutor& executor() noexcept { return executor_; }
    bool accepting() const noexcept {
        return !stopping_.load(std::memory_order_acquire) &&
               !executor_.stopping();
    }

    // Producers only enqueue here. The dispatcher writes the job to the
    // shard executor after eventfd wakes it.
    bool post(Job job);
    // Queue a job behind other ordered jobs on this shard. Room owners and
    // connection output use this path to preserve arrival order.
    bool post_ordered(Job job);
    bool owns_current_ordered_job() const noexcept;
    void add_client(std::uint64_t client_id);
    void remove_client(std::uint64_t client_id);
    void record_received(std::uint64_t count = 1) noexcept {
        received_messages_.fetch_add(count, std::memory_order_relaxed);
    }
    void record_sent(std::uint64_t count = 1) noexcept {
        sent_messages_.fetch_add(count, std::memory_order_relaxed);
    }
    void record_closed() noexcept {
        closed_connections_.fetch_add(1, std::memory_order_relaxed);
    }
    void request_stop() noexcept {
        accepting_.store(false, std::memory_order_release);
        executor_.request_stop();
    }
    void shutdown() noexcept;
    ShardMetrics metrics() const;

private:
    void dispatch_loop() noexcept;
    void run_ordered() noexcept;
    void wake() noexcept;
    void update_queue_high_watermark() noexcept;

    const std::size_t id_;
    coro::UringExecutor executor_;
    BoundedMpscQueue<Job> queue_;
    const std::size_t ordered_capacity_;
    mutable std::mutex ordered_mutex_;
    std::deque<Job> ordered_jobs_;
    bool ordered_running_{false};
    std::atomic<std::size_t> queue_high_watermark_{0};
    int wake_fd_{-1};
    std::thread dispatcher_thread_;
    std::atomic<bool> accepting_{true};
    std::atomic<bool> stopping_{false};
    std::atomic<std::size_t> connections_{0};
    std::atomic<std::uint64_t> received_messages_{0};
    std::atomic<std::uint64_t> sent_messages_{0};
    std::atomic<std::uint64_t> rejected_tasks_{0};
    std::atomic<std::uint64_t> closed_connections_{0};
    static thread_local IoShard* current_ordered_shard_;
};

class ShardManager {
public:
    explicit ShardManager(
        std::size_t shard_count = 0,
        std::size_t queue_capacity = 4096,
        std::size_t operation_capacity = 8192);
    ~ShardManager();

    ShardManager(const ShardManager&) = delete;
    ShardManager& operator=(const ShardManager&) = delete;

    std::size_t size() const noexcept { return shards_.size(); }
    IoShard& shard(std::size_t id) noexcept { return *shards_[id % shards_.size()]; }
    IoShard& next_shard() noexcept;
    IoShard& room_shard(std::uint64_t room_id) noexcept {
        const auto start = static_cast<std::size_t>(room_id) % shards_.size();
        for (std::size_t offset = 0; offset < shards_.size(); ++offset) {
            auto& candidate = shard(start + offset);
            if (candidate.accepting())
                return candidate;
        }
        return shard(start);
    }

    bool post(std::size_t shard_id, IoShard::Job job) {
        return shard(shard_id).post(std::move(job));
    }
    void request_stop() noexcept;
    void shutdown() noexcept;
    std::vector<ShardMetrics> metrics() const;

private:
    std::vector<std::unique_ptr<IoShard>> shards_;
    std::atomic<std::size_t> next_{0};
    std::atomic<bool> shutdown_started_{false};
};

}  // namespace labchat::relay
