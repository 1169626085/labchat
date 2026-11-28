#include "storage/storage.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace labchat::storage;

namespace {

void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

#ifdef LABCHAT_HAS_MYSQL
void cleanup_fixture(const DatabaseConfig& config, const std::string& prefix) {
    auto* connection = mysql_init(nullptr);
    if (!connection)
        throw std::runtime_error("mysql_init failed");
    if (!mysql_real_connect(connection, config.host.c_str(), config.user.c_str(),
                            config.password.c_str(), config.database.c_str(), config.port,
                            nullptr, 0)) {
        const std::string error = mysql_error(connection);
        mysql_close(connection);
        throw std::runtime_error(error);
    }
    const std::string names = "('" + prefix + "alice','" + prefix +
                              "bob','" + prefix + "carol')";
    const std::string ids = "(SELECT id FROM users WHERE username IN " + names + ")";
    const std::string rooms = "(SELECT id FROM rooms WHERE owner_id IN " + ids + ")";
    const std::vector<std::string> statements{
        "DELETE FROM offline_messages WHERE message_id IN (SELECT id FROM messages WHERE sender_id IN " + ids + ") OR user_id IN " + ids,
        "DELETE FROM messages WHERE sender_id IN " + ids + " OR recipient_id IN " + ids,
        "DELETE FROM room_invites WHERE room_id IN " + rooms + " OR inviter_id IN " + ids + " OR invitee_id IN " + ids,
        "DELETE FROM room_members WHERE room_id IN " + rooms + " OR user_id IN " + ids,
        "DELETE FROM rooms WHERE owner_id IN " + ids,
        "DELETE FROM friend_requests WHERE from_user_id IN " + ids + " OR to_user_id IN " + ids,
        "DELETE FROM users WHERE username IN " + names,
    };
    bool ok = mysql_query(connection, "START TRANSACTION") == 0;
    for (const auto& sql : statements)
        ok = ok && mysql_query(connection, sql.c_str()) == 0;
    if (ok)
        ok = mysql_query(connection, "COMMIT") == 0;
    else
        mysql_query(connection, "ROLLBACK");
    mysql_close(connection);
    require(ok, "cleanup test records failed");
}
#endif

void exercise(DatabaseConfig config, bool mysql, const std::string& prefix = "") {
    std::uint64_t alice_id{};
    std::uint64_t bob_id{};
    {
        Database database(config);
        require(database.mysql_backend_available() == mysql,
                "unexpected storage backend");
        UserRecord alice, bob, carol;
        require(database.register_user(prefix + "alice", hash_password("a"), alice).ok,
                "register alice failed");
        require(database.register_user(prefix + "bob", hash_password("b"), bob).ok,
                "register bob failed");
        require(database.register_user(prefix + "carol", hash_password("c"), carol).ok,
                "register carol failed");
        alice_id = alice.id;
        bob_id = bob.id;

        FriendRequestRecord request;
        require(database.create_friend_request(alice.id, bob.username, request).ok,
                "friend request failed");
        require(database.respond_friend_request(request.id, bob.id, true).ok,
                "friend response failed");
        require(database.are_friends(alice.id, bob.id), "friendship missing");

        RoomRecord room;
        require(database.create_room(alice.id, "test room", room).ok,
                "create room failed");
        require(database.join_room(room.id, bob.id).ok, "join room failed");
        RoomInviteRecord invite;
        require(database.create_room_invite(alice.id, room.id, carol.username, invite).ok,
                "create invite failed");
        require(database.respond_room_invite(invite.id, carol.id, true).ok,
                "accept invite failed");
        require(database.is_room_member(room.id, carol.id), "invite membership missing");

        std::vector<std::thread> writers;
        for (int worker = 0; worker < 8; ++worker) {
            writers.emplace_back([&, worker] {
                for (int index = 0; index < 30; ++index) {
                    MessageRecord message;
                    message.sender_id = alice.id;
                    message.sender_username = alice.username;
                    message.recipient_id = bob.id;
                    message.recipient_username = bob.username;
                    message.text = std::to_string(worker) + ":" + std::to_string(index);
                    require(database.store_message(message, {}).ok, "store message failed");
                }
            });
        }
        for (auto& writer : writers)
            writer.join();
        const auto history = database.history_direct(alice.id, bob.id, 1000);
        require(history.size() == 240, "concurrent messages missing");
        require(std::is_sorted(history.begin(), history.end(),
                               [](const auto& a, const auto& b) {
                                   return a.id < b.id;
                               }), "message history out of order");

        if (!mysql) {
            MessageRecord async_message;
            async_message.sender_id = alice.id;
            async_message.sender_username = alice.username;
            async_message.recipient_id = bob.id;
            async_message.recipient_username = bob.username;
            async_message.text = "memory async";
            bool delivered = false;
            database.store_message_async(
                std::move(async_message), {},
                [&](OperationResult result, MessageRecord stored) {
                    delivered = result.ok && stored.id != 0;
                });
            require(delivered, "memory async write did not complete");
            require(database.history_direct(alice.id, bob.id, 1000).size() == 241,
                    "memory async message missing");
        }

        if (mysql) {
            const auto before = database.message_batch_stats();
            std::mutex completed_mutex;
            std::condition_variable completed_ready;
            std::size_t completed = 0;
            std::atomic<bool> failed{false};
            for (int index = 0; index < 100; ++index) {
                MessageRecord message;
                message.sender_id = alice.id;
                message.sender_username = alice.username;
                message.recipient_id = bob.id;
                message.recipient_username = bob.username;
                message.text = "batch:" + std::to_string(index);
                database.store_message_async(
                    std::move(message), {},
                    [&](OperationResult result, MessageRecord stored) {
                        if (!result.ok || stored.id == 0)
                            failed.store(true);
                        {
                            std::lock_guard lock(completed_mutex);
                            ++completed;
                        }
                        completed_ready.notify_one();
                    });
            }
            std::unique_lock lock(completed_mutex);
            require(completed_ready.wait_for(lock, std::chrono::seconds(15),
                                             [&] { return completed == 100; }),
                    "batched writes did not complete");
            require(!failed.load(), "batched write failed");
            const auto after = database.message_batch_stats();
            require(after.messages - before.messages == 100,
                    "batch message count mismatch");
            require(after.largest_batch == 100,
                    "100 concurrent messages were not combined");
            require(database.history_direct(alice.id, bob.id, 1000).size() == 340,
                    "batched messages missing from cache");

            for (int index = 0; index < 4; ++index) {
                MessageRecord pending;
                pending.sender_id = alice.id;
                pending.sender_username = alice.username;
                pending.recipient_id = bob.id;
                pending.recipient_username = bob.username;
                pending.text = "pending:" + std::to_string(index);
                database.store_message_async(std::move(pending), {bob.id},
                                             [](OperationResult, MessageRecord) {});
            }
            require(database.take_offline_messages(bob.id).size() == 4,
                    "offline retrieval did not wait for queued writes");
            require(database.take_offline_messages(bob.id).empty(),
                    "queued offline messages delivered twice");
        }

        MessageRecord offline;
        offline.sender_id = alice.id;
        offline.sender_username = alice.username;
        offline.recipient_id = bob.id;
        offline.recipient_username = bob.username;
        offline.text = "offline";
        require(database.store_message(offline, {bob.id}).ok,
                "offline message write failed");
        require(database.take_offline_messages(bob.id).size() == 1,
                "offline message missing");
        require(database.take_offline_messages(bob.id).empty(),
                "offline message delivered twice");

        if (mysql) {
            MessageRecord invalid = offline;
            invalid.text = "must rollback";
            require(!database.store_message(invalid, {999999999}).ok,
                    "invalid offline recipient was accepted");
            require(database.history_direct(alice.id, bob.id, 1000).size() == 345,
                    "failed transaction changed cache");

            std::promise<OperationResult> valid_result;
            std::promise<OperationResult> invalid_result;
            auto valid_done = valid_result.get_future();
            auto invalid_done = invalid_result.get_future();
            MessageRecord valid = offline;
            valid.text = "batch must rollback together";
            database.store_message_async(
                std::move(valid), {},
                [&valid_result](OperationResult result, MessageRecord) {
                    valid_result.set_value(std::move(result));
                });
            database.store_message_async(
                std::move(invalid), {999999999},
                [&invalid_result](OperationResult result, MessageRecord) {
                    invalid_result.set_value(std::move(result));
                });
            require(!valid_done.get().ok && !invalid_done.get().ok,
                    "failed batch partially committed");
            require(database.history_direct(alice.id, bob.id, 1000).size() == 345,
                    "failed batch changed cache");
        }
    }

    if (mysql) {
        Database restored(config);
        require(restored.mysql_backend_available(), "reconnect failed");
        require(restored.are_friends(alice_id, bob_id), "friendship not persisted");
        require(restored.history_direct(alice_id, bob_id, 1000).size() == 345,
                "message persistence or rollback failed");
        require(restored.take_offline_messages(bob_id).empty(),
                "delivered offline message reappeared");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const bool mysql = argc > 1 && std::string(argv[1]) == "--mysql";
    DatabaseConfig config;
    if (mysql) {
#ifdef LABCHAT_HAS_MYSQL
        config = database_config_from_environment();
        config.pool_size = 4;
        config.message_batch_wait_ms = 50;
        MySqlConnectionPool pool(config);
        auto first = pool.acquire();
        auto second = pool.acquire();
        require(first && second && first.get() != second.get(),
                "connection pool did not create independent connections");
        first = {};
        second = {};
        const std::string prefix = "labchat_test_" + std::to_string(getpid()) + "_";
        try {
            exercise(config, true, prefix);
        } catch (...) {
            cleanup_fixture(config, prefix);
            throw;
        }
        cleanup_fixture(config, prefix);
#else
        throw std::runtime_error("MySQL C API unavailable");
#endif
    } else {
        config.host = "127.0.0.1";
        config.port = 1;
        exercise(config, false);
    }
}
