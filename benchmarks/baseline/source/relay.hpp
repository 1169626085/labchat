#pragma once

#include "frame_decoder.hpp"
#include "io_shard.hpp"
#include "redis_cache.hpp"
#include "storage.hpp"
#include "task.hpp"
#include "uring_executor.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace labchat::relay {

constexpr std::size_t kReadBufferSize = 16 * 1024;
constexpr std::size_t kMaxUsernameBytes = 32;
constexpr std::size_t kMaxChatMessageBytes = 4 * 1024;
constexpr std::size_t kNormalOutputHighWatermark = 1024 * 1024;
constexpr std::size_t kNormalOutputLowWatermark = 256 * 1024;
constexpr std::size_t kMaxPendingOutputBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaxControlOutputBytes = 16 * 1024;

// Registration/login may require the user to read the terminal prompt first.
constexpr auto kLoginTimeout = std::chrono::seconds(300);
constexpr auto kIdleTimeout = std::chrono::seconds(60);
constexpr auto kBackpressureTimeout = std::chrono::seconds(30);

enum class SessionState {
    Connected,
    Authenticated,
    Closing,
    Closed,
};

enum class EnqueueResult {
    Accepted,
    Backpressured,
    Closed,
};

struct Client;

struct Registry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<Client>> clients;
    std::unordered_map<std::string, std::weak_ptr<Client>> users;
    std::unordered_set<std::uint64_t> lobby_members;
    std::uint64_t next_message_id = 1;
    std::shared_ptr<storage::Database> database;
    std::shared_ptr<storage::DatabaseThreadPool> database_pool;
    std::shared_ptr<storage::RedisPresence> presence;
    std::shared_ptr<ShardManager> shards;
    std::atomic<bool> stopping{false};
};

struct Client {
    std::shared_ptr<Registry> registry;
    coro::UringExecutor* executor{};
    std::uint64_t id{};
    std::uint64_t user_id{};
    std::string username;
    int fd{-1};
    IoShard* shard{};
    std::size_t shard_id{};

    std::mutex session_mutex;
    SessionState state{SessionState::Connected};
    std::chrono::steady_clock::time_point last_activity{};
    protocol::FrameDecoder decoder;

    std::mutex output_mutex;
    std::deque<std::string> control_output;
    std::deque<std::string> output;
    std::size_t pending_control_bytes{};
    std::size_t pending_output_bytes{};
    bool writer_running{};
    bool write_backpressured{};
    std::chrono::steady_clock::time_point backpressure_since{};
    std::atomic<bool> closing{false};

    ~Client();
};

void close_client(const std::shared_ptr<Client>& client,
                  const char* reason);

EnqueueResult enqueue_frame(const std::shared_ptr<Client>& client,
                            std::string frame,
                            bool control = false);

void send_error(const std::shared_ptr<Client>& client,
                std::uint64_t request_id,
                const char* code,
                const char* message);

coro::Task<void> writer_loop(coro::UringExecutor& executor,
                             std::shared_ptr<Client> client);

coro::Task<void> client_loop(coro::UringExecutor& executor,
                             std::shared_ptr<Client> client);

coro::Task<void> accept_loop(
    coro::UringExecutor& executor,
    const std::shared_ptr<Registry>& registry,
    int listen_fd,
    std::uint64_t* next_id,
    ShardManager& shards);

int make_listener(std::uint16_t port);
void close_all(const std::shared_ptr<Registry>& registry);

}  // namespace labchat::relay
