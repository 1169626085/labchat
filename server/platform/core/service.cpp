#include "service.hpp"
#include "platform/security/password.hpp"
#include <algorithm>
#include <cstdlib>

namespace labchat::platform {
std::string required_text(const Json &p, const char *key, std::size_t maximum) {
    require(p.contains(key) && p[key].is_string(), "BAD_REQUEST", "缺少文本字段或字段类型不正确");
    auto value = p[key].get<std::string>();
    require(!value.empty() && value.size() <= maximum && value.find('\0') == std::string::npos,
            "BAD_REQUEST", "文本为空或超过长度限制");
    return value;
}
Id required_id(const Json &p, const char *key) {
    require(p.contains(key) && p[key].is_number_unsigned(), "BAD_REQUEST", "缺少有效编号");
    auto id = p[key].get<Id>();
    require(id > 0, "BAD_REQUEST", "编号必须大于零");
    return id;
}
std::size_t page_limit(const Json &p) {
    return std::clamp<std::size_t>(p.value("limit", 50u), 1, 100);
}
Service::Service(storage::DatabaseConfig config, storage::RedisConfig redis)
    : sql_(config), redis_(std::move(redis)), batch_size_(config.message_batch_size),
      batch_wait_ms_(config.message_batch_wait_ms), queue_capacity_(config.message_queue_capacity) {
    if (const char *mode = std::getenv("LABCHAT_CLUSTER_ENABLED"); mode && std::string_view(mode) == "true")
        coordinator_ = std::make_unique<Coordinator>(redis_, config.database,
            [this](Id uid, Json event) { events_.post(uid, std::move(event), false); });
    std::size_t writers = 4;
    if (const char *value = std::getenv("LABCHAT_MESSAGE_WRITERS"))
        writers = std::clamp<std::size_t>(std::strtoul(value, nullptr, 10), 1, 16);
    send_queues_.resize(writers);
    for (std::size_t i = 0; i < writers; ++i)
        send_threads_.emplace_back([this, i] { batch_loop(i); });
}
Service::~Service() { shutdown(); }
void Service::shutdown() {
    {
        std::lock_guard lock(send_mutex_);
        send_stopping_ = true;
    }
    send_ready_.notify_all();
    for (auto &thread : send_threads_)
        if (thread.joinable()) thread.join();
    events_.stop();
    coordinator_.reset();
}
Id Service::authenticate(const std::string &token) const {
    if (coordinator_) return coordinator_->authenticate(token_digest(token));
    std::shared_lock lock(session_mutex_);
    auto it = sessions_.find(token_digest(token));
    require(it != sessions_.end() && it->second.expires > std::chrono::steady_clock::now(),
            "SESSION_EXPIRED", "登录已失效，请重新登录");
    return it->second.user_id;
}
bool Service::session_valid(const std::string &token, Id uid) const {
    try {
        return authenticate(token) == uid;
    } catch (...) {
        return false;
    }
}
void Service::revoke(Id uid) {
    if (coordinator_) coordinator_->revoke(uid);
    {
        std::unique_lock lock(session_mutex_);
        auto it = active_.find(uid);
        if (it != active_.end()) {
            sessions_.erase(it->second);
            active_.erase(it);
        }
    }
    notify(uid, "session.revoked");
}
void Service::set_emit(Emit emit) {
    events_.set_emit([this, emit = std::move(emit)](Id uid, const Json &event, bool broadcast) {
        emit(uid, event);
        if (coordinator_ && broadcast) coordinator_->publish(uid, event);
    });
}
void Service::notify(Id uid, const std::string &event, Json data) {
    events_.post(uid, Json{{"event", event}, {"data", std::move(data)}});
}
Json Service::request(const Json &r) {
    try {
        require(r.is_object(), "BAD_REQUEST", "请求必须是 JSON 对象");
        auto op = required_text(r, "op", 80);
        auto p = r.value("params", Json::object());
        require(p.is_object(), "BAD_REQUEST", "params 必须是对象");
        const auto token = r.value("token", std::string{});
        Json data;
        if (op == "attachment.gc") {
            const char *secret = std::getenv("LABCHAT_GATEWAY_SECRET");
            require(secret && std::string_view(secret).size() >= 32 && token == secret, "FORBIDDEN",
                    "网关认证失败");
            data = attachments(0, op, p);
        } else if (op == "auth.register" || op == "auth.login" || op == "auth.resume" ||
                   op == "auth.logout")
            data = auth(op, p, token);
        else {
            Id uid = authenticate(token);
            {
                auto db = sql_.connect();
                auto account = profile(db, uid);
                require(!account["paused"].get<bool>(), "ACCESS_PAUSED", "该账号的通信接入已暂停");
            }
            if (op.starts_with("account.") || op.starts_with("agent.") || op == "auth.password")
                data = accounts(uid, op, p);
            else if (op.starts_with("friend.") || op == "user.search")
                data = social(uid, op, p);
            else if (op.starts_with("group."))
                data = groups(uid, op, p);
            else if (op.starts_with("message."))
                data = messaging(uid, op, p);
            else if (op.starts_with("attachment.") || op == "avatar.get")
                data = attachments(uid, op, p);
            else
                throw Error("NOT_FOUND", "未知操作");
        }
        return {{"ok", true}, {"data", std::move(data)}};
    } catch (const Error &e) {
        return {{"ok", false}, {"error", {{"code", e.code}, {"message", e.what()}}}};
    } catch (const Json::exception &) {
        return {{"ok", false},
                {"error", {{"code", "BAD_REQUEST"}, {"message", "字段类型或格式不正确"}}}};
    } catch (const std::exception &) {
        return {{"ok", false}, {"error", {{"code", "INTERNAL"}, {"message", "请求处理失败"}}}};
    }
}
void Service::request_async(const Json &r, Completion completion) {
    // Sending goes directly to the bounded writer queues. No business worker
    // waits for a future; the writer invokes completion after commit.
    if (!r.is_object() || !r.contains("op") || !r["op"].is_string() || r["op"] != "message.send") {
        completion(request(r));
        return;
    }
    try {
        auto p = r.value("params", Json::object());
        require(p.is_object(), "BAD_REQUEST", "params 必须是对象");
        auto token = r.value("token", std::string{});
        const auto uid = authenticate(token);
        enqueue_send(uid, p, token, completion);
    } catch (const Error &e) {
        completion({{"ok", false}, {"error", {{"code", e.code}, {"message", e.what()}}}});
    } catch (const Json::exception &) {
        completion({{"ok", false}, {"error", {{"code", "BAD_REQUEST"}, {"message", "字段类型或格式不正确"}}}});
    } catch (const std::exception &) {
        completion({{"ok", false}, {"error", {{"code", "INTERNAL"}, {"message", "请求处理失败"}}}});
    }
}
} // namespace labchat::platform
