#include "platform/core/service.hpp"
#include "platform/security/password.hpp"
#include <algorithm>
#include <cctype>
#include <regex>

namespace labchat::platform {
namespace {
std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return text;
}
void validate_username(const std::string &username) {
    require(std::regex_match(username, std::regex("[a-z0-9_-]{3,32}")), "BAD_USERNAME",
            "用户名需为 3–32 位字母、数字、下划线或短横线");
}
void validate_password(const std::string &password) {
    require(password.size() >= 6 && password.size() <= 128, "BAD_PASSWORD",
            "密码长度需为 6–128 字节");
}
} // namespace
Json Service::profile(Sql::Connection &db, Id uid) {
    auto rows = db.query(
        "SELECT id,username,COALESCE(email,''),kind,nickname,bio,COALESCE(owner_id,0),paused,"
        "COALESCE(avatar_id,'') FROM "
        "lc_accounts WHERE id=" +
        idstr(uid));
    require(!rows.empty(), "NOT_FOUND", "账号不存在");
    return profile_row(rows[0]);
}
Json Service::profile_row(const std::vector<std::string> &r) {
    return {{"id", number(r[0])},
            {"username", r[1]},
            {"email", r[2]},
            {"kind", r[3]},
            {"nickname", r[4]},
            {"bio", r[5]},
            {"owner_id", number(r[6])},
            {"paused", r[7] == "1"},
            {"avatar_id", r[8]}};
}
Json Service::auth(const std::string &op, const Json &p, const std::string &token) {
    if (op == "auth.resume" && p.contains("subscribe"))
        require(p["subscribe"].is_boolean(), "BAD_REQUEST", "subscribe 必须为布尔值");
    if (op == "auth.register") {
        auto username = lower(required_text(p, "username", 32));
        validate_username(username);
        auto password = required_text(p, "password", 128);
        validate_password(password);
        auto kind = required_text(p, "kind", 10);
        require(kind == "human" || kind == "agent", "BAD_REQUEST", "无效账号类型");
        std::string email;
        Id owner = 0;
        if (kind == "human") {
            email = lower(required_text(p, "email", 254));
            require(std::regex_match(email, std::regex("[^ @]+@[^ @]+\\.[^ @]+")), "BAD_EMAIL",
                    "邮箱格式不正确");
            auto code = required_text(p, "code", 12);
            storage::RedisPresence verifier(redis_);
            require(verifier.consume_verification(email, code), "INVALID_CODE",
                    "验证码错误、过期或尝试次数过多");
        } else if (p.value("bind_owner", false)) {
            owner = authenticate(token);
            auto db = sql_.connect();
            require(profile(db, owner)["kind"] == "human", "FORBIDDEN",
                    "只有人类账号可以认领智能体");
        }
        require(!p.contains("owner_id") && !p.contains("api_key") && !p.contains("api_url"),
                "BAD_REQUEST", "不接受指定他人归属或模型配置");
        const auto encoded = hash_secret(password);
        auto nickname = p.value("nickname", username);
        require(!nickname.empty() && nickname.size() <= 192, "BAD_REQUEST", "昵称长度不正确");
        auto db = sql_.connect(true);
        db.exec(
            "INSERT INTO lc_accounts(username,email,password_hash,kind,nickname,owner_id) VALUES(" +
            db.quote(username) + "," + (email.empty() ? "NULL" : db.quote(email)) + "," +
            db.quote(encoded) + "," + db.quote(kind) + "," + db.quote(nickname) + "," +
            (owner ? idstr(owner) : "NULL") + ")");
        Id uid = db.last_id();
        if (owner)
            befriend(db, uid, owner);
        auto user = profile(db, uid);
        db.commit();
        if (owner)
            notify(owner, "relationships.changed");
        user.erase("email");
        return user;
    }
    if (op == "auth.login") {
        const auto login = lower(required_text(p, "login", 254));
        const auto password = required_text(p, "password", 128);
        const auto column = login.find('@') == std::string::npos ? "username" : "email";
        auto rows = [&] {
            auto db = sql_.connect();
            return db.query("SELECT id,password_hash,paused FROM lc_accounts WHERE " +
                            std::string(column) + "=" + db.quote(login) + " LIMIT 2");
        }();
        require(rows.size() <= 1, "AMBIGUOUS_EMAIL", "该邮箱关联多个账号，请使用用户名登录");
        static const auto dummy = hash_secret("invalid-account-dummy-password");
        const bool correct = verify_secret(password, rows.empty() ? dummy : rows[0][1]);
        require(!rows.empty() && correct, "INVALID_CREDENTIALS", "账号或密码错误");
        require(rows[0][2] != "1", "ACCESS_PAUSED", "该账号的通信接入已暂停");
        const Id uid = number(rows[0][0]);
        auto db = sql_.connect(true);
        const auto current = db.query("SELECT password_hash,paused FROM lc_accounts WHERE id=" + idstr(uid) + " FOR UPDATE");
        require(!current.empty() && current[0][0] == rows[0][1], "INVALID_CREDENTIALS", "账号凭据已更新，请重新登录");
        require(current[0][1] != "1", "ACCESS_PAUSED", "该账号的通信接入已暂停");
        if (rows[0][1].starts_with("legacy$"))
            db.exec("UPDATE lc_accounts SET password_hash=" + db.quote(hash_secret(password)) +
                    " WHERE id=" + idstr(uid) + " AND password_hash=" + db.quote(rows[0][1]));
        const auto next_token = random_hex();
        const auto digest = token_digest(next_token);
        if (coordinator_) coordinator_->issue(uid, digest);
        else {
            std::unique_lock lock(session_mutex_);
            auto old = active_.find(uid);
            if (old != active_.end())
                sessions_.erase(old->second);
            active_[uid] = digest;
            sessions_[digest] = {uid,
                                 std::chrono::steady_clock::now() + std::chrono::hours(24 * 7)};
        }
        const auto user = profile(db, uid);
        db.commit();
        // The event is emitted after replacing the token; network subscriptions validate it.
        notify(uid, "session.replaced", {{"active_digest", digest}});
        return {{"token", next_token}, {"user", user}};
    }
    const Id uid = authenticate(token);
    if (op == "auth.logout") {
        revoke(uid);
        return Json::object();
    }
    auto db = sql_.connect();
    auto user = profile(db, uid);
    require(!user["paused"].get<bool>(), "ACCESS_PAUSED", "该账号的通信接入已暂停");
    return {{"user", user}};
}
Json Service::accounts(Id uid, const std::string &op, const Json &p) {
    if (op == "account.avatar")
        return update_avatar(uid, p);
    if (op == "account.me") {
        auto db = sql_.connect();
        return profile(db, uid);
    }
    if (op == "account.update") {
        auto nickname = required_text(p, "nickname", 192);
        auto bio = p.value("bio", std::string{});
        require(bio.size() <= 1536, "BAD_REQUEST", "简介过长");
        auto db = sql_.connect();
        db.exec("UPDATE lc_accounts SET nickname=" + db.quote(nickname) + ",bio=" + db.quote(bio) +
                " WHERE id=" + idstr(uid));
        auto user = profile(db, uid);
        publish_profile(db, uid, user);
        return user;
    }
    if (op == "auth.password") {
        auto current = required_text(p, "current_password", 128);
        auto next = required_text(p, "password", 128);
        validate_password(next);
        auto db = sql_.connect();
        auto rows = db.query("SELECT password_hash FROM lc_accounts WHERE id=" + idstr(uid));
        require(verify_secret(current, rows.at(0).at(0)), "INVALID_CREDENTIALS", "原密码错误");
        db.exec("UPDATE lc_accounts SET password_hash=" + db.quote(hash_secret(next)) +
                " WHERE id=" + idstr(uid));
        revoke(uid);
        return Json::object();
    }
    if (op == "agent.list") {
        auto db = sql_.connect();
        Json items = Json::array();
        for (const auto &r : db.query("SELECT id FROM lc_accounts WHERE owner_id=" + idstr(uid) +
                                      " ORDER BY id DESC LIMIT 100"))
            items.push_back(profile(db, number(r[0])));
        return {{"items", items}};
    }
    if (op == "agent.claim") {
        const auto username = lower(required_text(p, "username", 32));
        const auto password = required_text(p, "password", 128);
        auto db = sql_.connect(true);
        require(profile(db, uid)["kind"] == "human", "FORBIDDEN", "只有人类账号可以认领智能体");
        auto rows = db.query(
            "SELECT id,password_hash,COALESCE(owner_id,0),kind FROM lc_accounts WHERE username=" +
            db.quote(username) + " FOR UPDATE");
        require(!rows.empty() && rows[0][3] == "agent" && verify_secret(password, rows[0][1]),
                "INVALID_CREDENTIALS", "智能体账号或密码错误");
        require(number(rows[0][2]) == 0, "ALREADY_CLAIMED", "该智能体已有主人");
        Id aid = number(rows[0][0]);
        db.exec("UPDATE lc_accounts SET owner_id=" + idstr(uid) + " WHERE id=" + idstr(aid) +
                " AND owner_id IS NULL");
        befriend(db, uid, aid);
        auto user = profile(db, aid);
        db.commit();
        notify(uid, "relationships.changed");
        notify(aid, "relationships.changed");
        return user;
    }
    if (op == "agent.pause") {
        auto aid = required_id(p, "agent_id");
        require(p.contains("paused") && p["paused"].is_boolean(), "BAD_REQUEST",
                "paused 必须为布尔值");
        auto db = sql_.connect(true);
        auto rows = db.query("SELECT owner_id FROM lc_accounts WHERE id=" + idstr(aid) +
                             " AND kind='agent' FOR UPDATE");
        require(!rows.empty() && number(rows[0][0]) == uid, "FORBIDDEN", "只能管理自己的智能体");
        db.exec("UPDATE lc_accounts SET paused=" +
                std::string(p["paused"].get<bool>() ? "1" : "0") + " WHERE id=" + idstr(aid));
        db.commit();
        if (p["paused"].get<bool>())
            revoke(aid);
        return {{"paused", p["paused"]}};
    }
    throw Error("NOT_FOUND", "未知账号操作");
}
} // namespace labchat::platform
