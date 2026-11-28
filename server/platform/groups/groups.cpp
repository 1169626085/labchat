#include "platform/core/service.hpp"

namespace labchat::platform {
Json Service::group_info(Sql::Connection &db, Id gid) {
    auto rows = db.query(
        "SELECT g.id,g.name,g.owner_id,g.is_public,g.join_approval,g.invite_approval,(SELECT "
        "COUNT(*) FROM lc_members m WHERE m.group_id=g.id) FROM lc_groups g WHERE g.id=" +
        idstr(gid));
    require(!rows.empty(), "NOT_FOUND", "群聊不存在");
    const auto &r = rows[0];
    return {{"id", number(r[0])},           {"name", r[1]},
            {"owner_id", number(r[2])},     {"is_public", r[3] == "1"},
            {"join_approval", r[4] == "1"}, {"invite_approval", r[5] == "1"},
            {"member_count", number(r[6])}};
}
std::string Service::member_role(Sql::Connection &db, Id gid, Id uid) {
    auto rows = db.query("SELECT role FROM lc_members WHERE group_id=" + idstr(gid) +
                         " AND user_id=" + idstr(uid));
    return rows.empty() ? "" : rows[0][0];
}
void Service::add_member(Sql::Connection &db, Id gid, Id uid) {
    // Callers lock the group row before membership or message mutations.
    auto last = db.query("SELECT COALESCE(MAX(id),0) FROM lc_messages WHERE conversation=" +
                         db.quote("g:" + idstr(gid)));
    if (db.exec("INSERT IGNORE INTO lc_members(group_id,user_id,joined_after) VALUES(" + idstr(gid) +
                "," + idstr(uid) + "," + last[0][0] + ")"))
        db.exec("DELETE FROM lc_conversation_state WHERE user_id=" + idstr(uid) +
                " AND conversation=" + db.quote("g:" + idstr(gid)));
}
Json Service::groups(Id uid, const std::string &op, const Json &p) {
    auto db = sql_.connect(op != "group.list" && op != "group.search" && op != "group.requests");
    if (op == "group.create") {
        auto name = required_text(p, "name", 300);
        db.exec("INSERT INTO lc_groups(name,owner_id) VALUES(" + db.quote(name) + "," + idstr(uid) +
                ")");
        Id gid = db.last_id();
        db.exec("INSERT INTO lc_members(group_id,user_id,role) VALUES(" + idstr(gid) + "," +
                idstr(uid) + ",'owner')");
        auto result = group_info(db, gid);
        db.commit();
        notify(uid, "groups.changed");
        return result;
    }
    if (op == "group.list") {
        Json items = Json::array();
        for (const auto &r : db.query("SELECT group_id,role FROM lc_members WHERE user_id=" +
                                      idstr(uid) + " ORDER BY group_id DESC")) {
            auto group = group_info(db, number(r[0]));
            group["role"] = r[1];
            items.push_back(group);
        }
        return {{"items", items}};
    }
    if (op == "group.search") {
        auto query = required_text(p, "query", 300);
        Json items = Json::array();
        for (const auto &r :
             db.query("SELECT id FROM lc_groups WHERE is_public=1 AND (LOCATE(" + db.quote(query) +
                      ",name)>0 OR CAST(id AS CHAR)=" + db.quote(query) + ") ORDER BY id LIMIT " +
                      idstr(page_limit(p)) + " OFFSET " +
                      idstr(std::min(p.value("offset", 0u), 100000u)))) {
            auto group = group_info(db, number(r[0]));
            group["joined"] = !member_role(db, number(r[0]), uid).empty();
            items.push_back(group);
        }
        return {{"items", items}};
    }
    if (op == "group.requests") {
        Json items = Json::array();
        auto rows = db.query(
            "SELECT r.id,r.group_id,r.user_id,COALESCE(r.inviter_id,0),r.status FROM "
            "lc_group_requests r LEFT JOIN lc_members m ON m.group_id=r.group_id AND m.user_id=" +
            idstr(uid) + " JOIN lc_groups g ON g.id=r.group_id WHERE (r.user_id=" + idstr(uid) +
            " AND r.status='invited') OR (m.role IN('owner','admin') AND r.status='pending') ORDER "
            "BY r.id DESC LIMIT 100");
        for (const auto &r : rows) {
            auto user = profile(db, number(r[2]));
            user.erase("email");
            items.push_back({{"id", number(r[0])},
                             {"group", group_info(db, number(r[1]))},
                             {"user", user},
                             {"inviter_id", number(r[3])},
                             {"status", r[4]}});
        }
        return {{"items", items}};
    }
    Id gid = p.value("group_id", Id{0});
    Id rid = p.value("request_id", Id{0});
    if (op == "group.respond") {
        require(rid > 0, "BAD_REQUEST", "缺少申请编号");
        auto rows = db.query("SELECT group_id FROM lc_group_requests WHERE id=" + idstr(rid));
        require(!rows.empty(), "NOT_FOUND", "申请不存在");
        gid = number(rows[0][0]);
    }
    require(gid > 0, "BAD_REQUEST", "缺少群编号");
    auto locked = db.query("SELECT id FROM lc_groups WHERE id=" + idstr(gid) + " FOR UPDATE");
    require(!locked.empty(), "NOT_FOUND", "群聊不存在");
    auto group = group_info(db, gid);
    const auto role = member_role(db, gid, uid);
    auto announce = [&] {
        auto members = db.query("SELECT user_id FROM lc_members WHERE group_id=" + idstr(gid));
        db.commit();
        for (const auto &r : members)
            notify(number(r[0]), "groups.changed");
    };
    if (op == "group.details") {
        require(!role.empty(), "FORBIDDEN", "只有群成员可以查看群资料");
        Json members = Json::array();
        for (const auto &r : db.query("SELECT user_id,role FROM lc_members WHERE group_id=" +
                                      idstr(gid) + " ORDER BY user_id")) {
            auto user = profile(db, number(r[0]));
            user.erase("email");
            user["role"] = r[1];
            members.push_back(user);
        }
        group["role"] = role;
        group["members"] = members;
        return group;
    }
    if (op == "group.join") {
        require(group["is_public"].get<bool>(), "FORBIDDEN", "不公开群需要通过邀请加入");
        if (!role.empty())
            return {{"status", "joined"}};
        require(db.query("SELECT id FROM lc_group_requests WHERE group_id=" + idstr(gid) +
                         " AND user_id=" + idstr(uid) + " AND status IN('pending','invited')")
                    .empty(),
                "CONFLICT", "已有待处理的入群申请或邀请");
        if (group["join_approval"].get<bool>()) {
            db.exec("INSERT INTO lc_group_requests(group_id,user_id,status) VALUES(" + idstr(gid) +
                    "," + idstr(uid) + ",'pending')");
            announce();
            return {{"status", "pending"}};
        }
        add_member(db, gid, uid);
        announce();
        return {{"status", "joined"}};
    }
    if (op == "group.invite") {
        require(!role.empty(), "FORBIDDEN", "只有群成员可以邀请");
        Id target = required_id(p, "user_id");
        require(friends(db, uid, target), "NOT_FRIENDS", "只能邀请自己的好友");
        require(member_role(db, gid, target).empty(), "CONFLICT", "对方已在群内");
        require(db.query("SELECT id FROM lc_group_requests WHERE group_id=" + idstr(gid) +
                         " AND user_id=" + idstr(target) + " AND status IN('pending','invited')")
                    .empty(),
                "CONFLICT", "对方已有待处理的入群申请或邀请");
        db.exec("INSERT INTO lc_group_requests(group_id,user_id,inviter_id,status) VALUES(" +
                idstr(gid) + "," + idstr(target) + "," + idstr(uid) + ",'invited')");
        Id request_id = db.last_id();
        db.commit();
        notify(target, "groups.changed");
        return {{"id", request_id}, {"status", "invited"}};
    }
    if (op == "group.respond") {
        require(p.contains("accept") && p["accept"].is_boolean(), "BAD_REQUEST",
                "accept 必须为布尔值");
        auto rows = db.query(
            "SELECT user_id,COALESCE(inviter_id,0),status FROM lc_group_requests WHERE id=" +
            idstr(rid) + " FOR UPDATE");
        Id target = number(rows[0][0]);
        auto status = rows[0][2];
        bool accept = p["accept"];
        require((status == "invited" && target == uid) ||
                    (status != "invited" && (role == "owner" || role == "admin")),
                "FORBIDDEN", "没有权限处理此入群申请");
        if (status != "invited" && status != "pending")
            return {{"status", status}};
        if (!accept)
            status = "rejected";
        else if (status == "invited") {
            require(!member_role(db, gid, number(rows[0][1])).empty(), "FORBIDDEN",
                    "邀请人已不在群内，请重新申请");
            status = group["invite_approval"].get<bool>() ? "pending" : "approved";
        } else
            status = "approved";
        if (status == "approved")
            add_member(db, gid, target);
        db.exec("UPDATE lc_group_requests SET status=" + db.quote(status) +
                " WHERE id=" + idstr(rid));
        announce();
        notify(target, "groups.changed");
        return {{"status", status}};
    }
    if (op == "group.update") {
        require(role == "owner", "FORBIDDEN", "只有群主可以修改群设置");
        for (const auto *field : {"is_public", "join_approval", "invite_approval"}) {
            if (p.contains(field)) {
                require(p[field].is_boolean(), "BAD_REQUEST", "群设置必须为布尔值");
                db.exec("UPDATE lc_groups SET " + std::string(field) + "=" +
                        (p[field].get<bool>() ? "1" : "0") + " WHERE id=" + idstr(gid));
            }
        }
        if (p.contains("name"))
            db.exec("UPDATE lc_groups SET name=" + db.quote(required_text(p, "name", 300)) +
                    " WHERE id=" + idstr(gid));
        group = group_info(db, gid);
        announce();
        return group;
    }
    if (op == "group.role") {
        require(role == "owner", "FORBIDDEN", "只有群主可以设置管理员");
        auto target = required_id(p, "user_id");
        auto next = required_text(p, "role", 10);
        require(target != uid && !member_role(db, gid, target).empty() &&
                    (next == "admin" || next == "member"),
                "BAD_REQUEST", "无效成员或角色");
        db.exec("UPDATE lc_members SET role=" + db.quote(next) + " WHERE group_id=" + idstr(gid) +
                " AND user_id=" + idstr(target));
        announce();
        return Json::object();
    }
    if (op == "group.leave" || op == "group.kick") {
        auto target = op == "group.leave" ? uid : required_id(p, "user_id");
        auto target_role = member_role(db, gid, target);
        require(!target_role.empty() && target_role != "owner", "FORBIDDEN",
                "群主需要解散群，其他成员才能退群或被移除");
        require(target == uid || role == "owner" || (role == "admin" && target_role == "member"),
                "FORBIDDEN", "没有移除此成员的权限");
        db.exec("DELETE FROM lc_members WHERE group_id=" + idstr(gid) +
                " AND user_id=" + idstr(target));
        db.exec("DELETE FROM lc_conversation_state WHERE user_id=" + idstr(target) +
                " AND conversation=" + db.quote("g:" + idstr(gid)));
        announce();
        notify(target, "groups.changed");
        return Json::object();
    }
    if (op == "group.delete") {
        require(role == "owner", "FORBIDDEN", "只有群主可以解散群");
        auto members = db.query("SELECT user_id FROM lc_members WHERE group_id=" + idstr(gid));
        db.exec("DELETE FROM lc_group_requests WHERE group_id=" + idstr(gid));
        db.exec("DELETE FROM lc_members WHERE group_id=" + idstr(gid));
        db.exec("DELETE FROM lc_groups WHERE id=" + idstr(gid));
        db.exec("DELETE FROM lc_conversation_state WHERE conversation=" + db.quote("g:" + idstr(gid)));
        db.commit();
        for (const auto &r : members)
            notify(number(r[0]), "groups.changed");
        return Json::object();
    }
    throw Error("NOT_FOUND", "未知群操作");
}
} // namespace labchat::platform
