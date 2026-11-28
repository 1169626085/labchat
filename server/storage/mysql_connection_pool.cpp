#include "storage.hpp"

#ifdef LABCHAT_HAS_MYSQL

#include <algorithm>
#include <cstdio>
#include <utility>

namespace labchat::storage {

MySqlConnectionPool::Lease::Lease(MySqlConnectionPool *pool, MYSQL *connection) noexcept
    : pool_(pool), connection_(connection) {}

MySqlConnectionPool::Lease::Lease(Lease &&other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      connection_(std::exchange(other.connection_, nullptr)), healthy_(other.healthy_) {}

MySqlConnectionPool::Lease &MySqlConnectionPool::Lease::operator=(Lease &&other) noexcept {
    if (this != &other) {
        release();
        pool_ = std::exchange(other.pool_, nullptr);
        connection_ = std::exchange(other.connection_, nullptr);
        healthy_ = other.healthy_;
    }
    return *this;
}

MySqlConnectionPool::Lease::~Lease() { release(); }

void MySqlConnectionPool::Lease::release() noexcept {
    if (connection_) {
        pool_->release(connection_, healthy_);
        connection_ = nullptr;
        pool_ = nullptr;
    }
}

MySqlConnectionPool::MySqlConnectionPool(DatabaseConfig config) : config_(std::move(config)) {
    config_.pool_size = std::max<std::size_t>(1, config_.pool_size);
    idle_.reserve(config_.pool_size);
}

MySqlConnectionPool::~MySqlConnectionPool() {
    for (auto *connection : idle_)
        mysql_close(connection);
}

MySqlConnectionPool::Lease MySqlConnectionPool::acquire() {
    std::unique_lock lock(mutex_);
    if (!available_.wait_for(lock, std::chrono::seconds(2), [this] { return !idle_.empty() || total_ < config_.pool_size; }))
        return {};
    if (!idle_.empty()) {
        auto *connection = idle_.back();
        idle_.pop_back();
        return {this, connection};
    }
    ++total_;
    lock.unlock();

    auto *connection = mysql_init(nullptr);
    if (connection) {
        unsigned int timeout = 3;
        mysql_options(connection, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
        mysql_options(connection, MYSQL_OPT_READ_TIMEOUT, &timeout);
        mysql_options(connection, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
        mysql_options(connection, MYSQL_SET_CHARSET_NAME, "utf8mb4");
        if (mysql_real_connect(connection, config_.host.c_str(), config_.user.c_str(),
                               config_.password.c_str(), config_.database.c_str(), config_.port,
                               nullptr, 0)) {
            if (mysql_query(connection, "SET time_zone = '+00:00'") == 0 &&
                mysql_query(connection, "SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED") == 0)
                return {this, connection};
        }
        std::fprintf(stderr, "mysql pool connect %s:%u failed: %s\n", config_.host.c_str(),
                     config_.port, mysql_error(connection));
        mysql_close(connection);
    }
    lock.lock();
    --total_;
    lock.unlock();
    available_.notify_one();
    return {};
}

void MySqlConnectionPool::release(MYSQL *connection, bool healthy) noexcept {
    std::lock_guard lock(mutex_);
    if (healthy) {
        idle_.push_back(connection);
    } else {
        mysql_close(connection);
        --total_;
    }
    available_.notify_one();
}

} // namespace labchat::storage

#endif
