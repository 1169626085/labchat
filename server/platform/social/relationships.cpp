#include "platform/core/service.hpp"
#include <algorithm>

namespace labchat::platform {
bool Service::friends(Sql::Connection &db, Id a, Id b) {
    return !db.query("SELECT 1 FROM lc_friends WHERE low_id=" + idstr(std::min(a, b)) +
                     " AND high_id=" + idstr(std::max(a, b)))
                .empty();
}
void Service::befriend(Sql::Connection &db, Id a, Id b) {
    require(a != b, "BAD_REQUEST", "不能添加自己为好友");
    db.exec("INSERT IGNORE INTO lc_friends(low_id,high_id) VALUES(" + idstr(std::min(a, b)) + "," +
            idstr(std::max(a, b)) + ")");
}
Id Service::managed_actor(Sql::Connection &db, Id uid, const Json &p) {
    Id actor = p.value("agent_id", Id{0});
    if (!actor || actor == uid)
        return uid;
    const auto user = profile(db, actor);
    require(user["kind"] == "agent" && user["owner_id"].get<Id>() == uid, "FORBIDDEN",
            "只能代自己的智能体处理申请");
    return actor;
}
Json Service::social(Id uid, const std::string &op, const Json &p) {
    auto db = sql_.connect(op != "user.search" && op != "friend.list" && op != "friend.requests");
    if (op == "user.search") {
        const auto query = required_text(p, "query", 192);
        const auto quoted = db.quote(query);
        std::string condition = "(username=" + quoted + " OR LOCATE(" + quoted + ",nickname)>0";
        if (std::all_of(query.begin(), query.end(),
                        [](unsigned char c) { return c >= '0' && c <= '9'; }) &&
            query.size() <= 18)
            condition += " OR id=" + query;
        condition += ")";
        const auto kind = p.value("kind", std::string{});
        if (!kind.empty()) {
            require(kind == "human" || kind == "agent", "BAD_REQUEST", "无效身份类型");
            condition += " AND kind=" + db.quote(kind);
        }
        Json items = Json::array();
        auto offset = std::min(p.value("offset", 0u), 100000u);
        for (auto &r :
             db.query("SELECT id FROM lc_accounts WHERE " + condition + " ORDER BY id LIMIT " +
                      idstr(page_limit(p)) + " OFFSET " + idstr(offset))) {
            auto user = profile(db, number(r[0]));
            user.erase("email");
            user["is_friend"] = friends(db, uid, number(r[0]));
            items.push_back(user);
        }
        return {{"items", items}};
    }
    if (op == "friend.list") {
        Json items = Json::array();
        for (auto &r : db.query("SELECT IF(low_id=" + idstr(uid) +
                                ",high_id,low_id) FROM lc_friends WHERE low_id=" + idstr(uid) +
                                " OR high_id=" + idstr(uid))) {
            auto user = profile(db, number(r[0]));
            user.erase("email");
            items.push_back(user);
        }
        return {{"items", items}};
    }
    if (op == "friend.requests") {
        Id actor = managed_actor(db, uid, p);
        Json items = Json::array();
        for (auto &r :
             db.query("SELECT id,from_id FROM lc_friend_requests WHERE to_id=" + idstr(actor) +
                      " AND status='pending' ORDER BY id DESC LIMIT 100")) {
            auto from = profile(db, number(r[1]));
            from.erase("email");
            items.push_back(
                {{"id", number(r[0])}, {"from", from}, {"to_id", actor}, {"status", "pending"}});
        }
        return {{"items", items}};
    }
    if (op == "friend.request") {
        Id target = required_id(p, "user_id");
        require(target != uid, "BAD_REQUEST", "不能添加自己为好友");
        auto locked = db.query("SELECT id FROM lc_accounts WHERE id IN(" + idstr(uid) + "," +
                               idstr(target) + ") ORDER BY id FOR UPDATE");
        require(locked.size() == 2, "NOT_FOUND", "对方账号不存在");
        require(!friends(db, uid, target), "CONFLICT", "已经是好友");
        auto pending = db.query(
            "SELECT id FROM lc_friend_requests WHERE status='pending' AND ((from_id=" + idstr(uid) +
            " AND to_id=" + idstr(target) + ") OR (from_id=" + idstr(target) +
            " AND to_id=" + idstr(uid) + "))");
        require(pending.empty(), "CONFLICT", "双方已有待处理的好友申请");
        db.exec("INSERT INTO lc_friend_requests(from_id,to_id,status) VALUES(" + idstr(uid) + "," +
                idstr(target) + ",'pending')");
        Id request_id = db.last_id();
        db.commit();
        notify(target, "relationships.changed");
        return {{"id", request_id}, {"status", "pending"}};
    }
    if (op == "friend.respond") {
        Id actor = managed_actor(db, uid, p), request_id = required_id(p, "request_id");
        require(p.contains("accept") && p["accept"].is_boolean(), "BAD_REQUEST",
                "accept 必须为布尔值");
        auto rows = db.query("SELECT from_id,to_id,status FROM lc_friend_requests WHERE id=" +
                             idstr(request_id) + " FOR UPDATE");
        require(!rows.empty() && number(rows[0][1]) == actor, "FORBIDDEN", "没有权限处理此申请");
        if (rows[0][2] != "pending")
            return {{"status", rows[0][2]}};
        bool accept = p["accept"];
        if (accept)
            befriend(db, actor, number(rows[0][0]));
        db.exec("UPDATE lc_friend_requests SET status='" +
                std::string(accept ? "accepted" : "rejected") + "' WHERE id=" + idstr(request_id));
        db.commit();
        notify(actor, "relationships.changed");
        notify(number(rows[0][0]), "relationships.changed");
        if (uid != actor)
            notify(uid, "relationships.changed");
        return {{"status", accept ? "accepted" : "rejected"}};
    }
    if (op == "friend.delete") {
        auto target = required_id(p, "user_id");
        db.exec("DELETE FROM lc_friends WHERE low_id=" + idstr(std::min(uid, target)) +
                " AND high_id=" + idstr(std::max(uid, target)));
        db.commit();
        notify(uid, "relationships.changed");
        notify(target, "relationships.changed");
        return Json::object();
    }
    throw Error("NOT_FOUND", "未知好友操作");
}
} // namespace labchat::platform
