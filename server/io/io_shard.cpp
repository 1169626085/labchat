#include "io_shard.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

#if defined(__linux__)
#include <sys/eventfd.h>
#endif

namespace labchat::relay {
namespace {

std::size_t default_shard_count() {
    const auto hardware = std::thread::hardware_concurrency();
    return std::clamp<std::size_t>(hardware == 0 ? 2 : hardware, 1, 16);
}

std::size_t worker_count_for(std::size_t shard_count) {
    const auto hardware = std::thread::hardware_concurrency();
    const auto available = hardware == 0 ? 2u : hardware;
    return std::max<std::size_t>(1, available / std::max<std::size_t>(1, shard_count));
}

}  // namespace

thread_local IoShard* IoShard::current_ordered_shard_ = nullptr;

IoShard::IoShard(std::size_t shard_id,
                 std::size_t queue_capacity,
                 std::size_t operation_capacity,
                 std::size_t worker_count)
    : id_(shard_id),
      executor_(operation_capacity, worker_count),
      queue_(queue_capacity),
      ordered_capacity_(queue_capacity == 0 ? 1 : queue_capacity) {
#if defined(__linux__)
    wake_fd_ = ::eventfd(0, EFD_CLOEXEC);
    if (wake_fd_ < 0)
        throw std::system_error(errno, std::system_category(), "eventfd");
#else
    throw std::runtime_error("LabChat I/O shards require Linux eventfd");
#endif
    dispatcher_thread_ = std::thread([this] { dispatch_loop(); });
}

IoShard::~IoShard() {
    shutdown();
}

bool IoShard::post(Job job) {
    if (!job || !accepting_.load(std::memory_order_acquire) ||
        stopping_.load(std::memory_order_acquire))
        return false;
    if (!queue_.try_push(std::move(job))) {
        rejected_tasks_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    update_queue_high_watermark();
    wake();
    return true;
}

bool IoShard::post_ordered(Job job) {
    if (!job || !accepting_.load(std::memory_order_acquire) ||
        stopping_.load(std::memory_order_acquire))
        return false;
    bool schedule = false;
    {
        std::lock_guard lock(ordered_mutex_);
        if (ordered_jobs_.size() >= ordered_capacity_) {
            rejected_tasks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ordered_jobs_.push_back(std::move(job));
        if (!ordered_running_) {
            ordered_running_ = true;
            schedule = true;
        }
    }
    update_queue_high_watermark();
    if (!schedule || post([this] { run_ordered(); }))
        return true;

    std::lock_guard lock(ordered_mutex_);
    ordered_jobs_.clear();
    ordered_running_ = false;
    rejected_tasks_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void IoShard::wake() noexcept {
#if defined(__linux__)
    if (wake_fd_ < 0)
        return;
    const std::uint64_t one = 1;
    const auto result = ::write(wake_fd_, &one, sizeof(one));
    if (result < 0 && errno != EAGAIN && errno != EINTR)
        std::fprintf(stderr, "shard=%zu eventfd write: %s\n", id_,
                     std::strerror(errno));
#endif
}

void IoShard::dispatch_loop() noexcept {
#if defined(__linux__)
    for (;;) {
        std::uint64_t notifications = 0;
        const auto result = ::read(wake_fd_, &notifications, sizeof(notifications));
        if (result < 0 && errno == EINTR)
            continue;
        if (result < 0 && errno != EAGAIN) {
            std::fprintf(stderr, "shard=%zu eventfd read: %s\n", id_,
                         std::strerror(errno));
            break;
        }

        Job job;
        while (queue_.try_pop(job)) {
            if (!executor_.post(std::move(job)))
                rejected_tasks_.fetch_add(1, std::memory_order_relaxed);
            job = {};
        }
        if (stopping_.load(std::memory_order_acquire) && queue_.empty())
            break;
    }
#endif
}

void IoShard::run_ordered() noexcept {
    Job job;
    {
        std::lock_guard lock(ordered_mutex_);
        if (ordered_jobs_.empty()) {
            ordered_running_ = false;
            return;
        }
        job = std::move(ordered_jobs_.front());
        ordered_jobs_.pop_front();
    }
    const auto previous_shard = current_ordered_shard_;
    current_ordered_shard_ = this;
    try {
        job();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "shard=%zu ordered job: %s\n", id_, error.what());
    } catch (...) {
        std::fprintf(stderr, "shard=%zu ordered job: unknown exception\n", id_);
    }
    current_ordered_shard_ = previous_shard;

    bool schedule = false;
    {
        std::lock_guard lock(ordered_mutex_);
        if (ordered_jobs_.empty())
            ordered_running_ = false;
        else
            schedule = true;
    }
    if (schedule && !post([this] { run_ordered(); })) {
        std::lock_guard lock(ordered_mutex_);
        ordered_jobs_.clear();
        ordered_running_ = false;
    }
}

void IoShard::update_queue_high_watermark() noexcept {
    const auto queue_size = queue_.size();
    std::size_t ordered_size = 0;
    {
        std::lock_guard lock(ordered_mutex_);
        ordered_size = ordered_jobs_.size();
    }
    const auto depth = queue_size + ordered_size;
    auto high = queue_high_watermark_.load(std::memory_order_relaxed);
    while (depth > high &&
           !queue_high_watermark_.compare_exchange_weak(
               high, depth, std::memory_order_release,
               std::memory_order_relaxed)) {}
}

bool IoShard::owns_current_ordered_job() const noexcept {
    return current_ordered_shard_ == this;
}

void IoShard::add_client(std::uint64_t) {
    connections_.fetch_add(1, std::memory_order_relaxed);
}

void IoShard::remove_client(std::uint64_t) {
    auto current = connections_.load(std::memory_order_relaxed);
    while (current != 0 &&
           !connections_.compare_exchange_weak(current, current - 1,
                                                std::memory_order_release,
                                                std::memory_order_relaxed)) {}
}

void IoShard::shutdown() noexcept {
    bool expected = false;
    if (!stopping_.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel))
        return;
    queue_.close();
    {
        std::lock_guard lock(ordered_mutex_);
        ordered_jobs_.clear();
        ordered_running_ = false;
    }
    wake();
    if (dispatcher_thread_.joinable())
        dispatcher_thread_.join();
    executor_.shutdown();
#if defined(__linux__)
    if (wake_fd_ >= 0) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
#endif
}

ShardMetrics IoShard::metrics() const {
    const auto queue_size = queue_.size();
    std::size_t ordered_size = 0;
    {
        std::lock_guard lock(ordered_mutex_);
        ordered_size = ordered_jobs_.size();
    }
    return ShardMetrics{
        .shard_id = id_,
        .connections = connections_.load(std::memory_order_acquire),
        .queue_size = queue_size + ordered_size,
        .queue_high_watermark = queue_high_watermark_.load(
            std::memory_order_acquire),
        .received_messages = received_messages_.load(std::memory_order_acquire),
        .sent_messages = sent_messages_.load(std::memory_order_acquire),
        .rejected_tasks = rejected_tasks_.load(std::memory_order_acquire),
        .closed_connections = closed_connections_.load(std::memory_order_acquire),
    };
}

ShardManager::ShardManager(std::size_t shard_count,
                           std::size_t queue_capacity,
                           std::size_t operation_capacity) {
    if (shard_count == 0)
        shard_count = default_shard_count();
    const auto worker_count = worker_count_for(shard_count);
    shards_.reserve(shard_count);
    try {
        for (std::size_t id = 0; id < shard_count; ++id)
            shards_.push_back(std::make_unique<IoShard>(
                id, queue_capacity, operation_capacity, worker_count));
    } catch (...) {
        shutdown();
        throw;
    }
}

ShardManager::~ShardManager() {
    shutdown();
}

IoShard& ShardManager::next_shard() noexcept {
    return shard(next_.fetch_add(1, std::memory_order_relaxed));
}

void ShardManager::request_stop() noexcept {
    for (const auto& shard_ptr : shards_)
        shard_ptr->request_stop();
}

void ShardManager::shutdown() noexcept {
    bool expected = false;
    if (!shutdown_started_.compare_exchange_strong(expected, true,
                                                   std::memory_order_acq_rel))
        return;
    request_stop();
    for (const auto& shard_ptr : shards_)
        shard_ptr->shutdown();
}

std::vector<ShardMetrics> ShardManager::metrics() const {
    std::vector<ShardMetrics> result;
    result.reserve(shards_.size());
    for (const auto& shard_ptr : shards_)
        result.push_back(shard_ptr->metrics());
    return result;
}

}  // namespace labchat::relay
