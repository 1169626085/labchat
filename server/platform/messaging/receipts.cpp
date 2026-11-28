#include "platform/core/service.hpp"
#include "conversation_key.hpp"
#include <map>
#include <set>

namespace labchat::platform {
Json Service::acknowledge(Sql::Connection &db, Id uid, const Json &p) {
    require(p.contains("ids") && p["ids"].is_array() && p["ids"].size() <= 100,
            "BAD_REQUEST", "每次最多确认 100 条消息");
    std::set<Id> ids;
    for (const auto &value : p["ids"]) {
        require(value.is_number_unsigned(), "BAD_REQUEST", "消息编号不正确");
        ids.insert(value.get<Id>());
    }
    if (ids.empty()) { db.commit(); return Json::object(); }
    const bool read = p.value("read", false);
    std::string list;
    for (auto id : ids) {
        if (!list.empty()) list += ',';
        list += idstr(id);
    }
    auto messages = db.query("SELECT id,conversation,sender_id FROM lc_messages WHERE id IN(" + list + ") ORDER BY id");
    require(messages.size() == ids.size(), "FORBIDDEN", "无权确认此消息");
    std::unordered_map<std::string, Id> boundaries;
    std::set<Id> groups;
    for (const auto &r : messages)
        if (r[1].starts_with("g:")) groups.insert(parse_conversation(r[1]).at(0));
    if (!groups.empty()) {
        std::string group_ids;
        for (auto group : groups) { if (!group_ids.empty()) group_ids += ','; group_ids += idstr(group); }
        // A shared lock pins this user's membership through commit. It protects
        // leave/rejoin boundaries without serializing every ACK on the group row.
        for (const auto &r : db.query("SELECT group_id,joined_after FROM lc_members WHERE user_id=" +
                idstr(uid) + " AND group_id IN(" + group_ids + ") ORDER BY group_id LOCK IN SHARE MODE"))
            boundaries["g:" + r[0]] = number(r[1]);
    }
    auto deliveries = db.query("SELECT message_id,read_at IS NOT NULL FROM lc_deliveries FORCE INDEX(PRIMARY) WHERE user_id=" +
                               idstr(uid) + " AND message_id IN(" + list + ") ORDER BY message_id FOR UPDATE");
    require(deliveries.size() == ids.size(), "FORBIDDEN", "无权确认此消息");
    Json changed = Json::array();
    std::map<std::string, Id> decrements;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto &r = messages[i];
        const auto mid = number(r[0]);
        const bool allowed = r[1].starts_with("g:")
            ? boundaries.contains(r[1]) && mid > boundaries.at(r[1])
            : can_read(db, uid, r[1], mid);
        require(allowed, "FORBIDDEN", "无权确认此消息");
        if (read && deliveries[i][1] != "1") ++decrements[r[1]];
        if (r[1].starts_with("d:"))
            changed.push_back({{"sender_id", number(r[2])}, {"id", mid},
                               {"status", read || deliveries[i][1] == "1" ? "read" : "delivered"}});
    }
    db.exec("UPDATE lc_deliveries FORCE INDEX(PRIMARY) SET delivered_at=COALESCE(delivered_at,CURRENT_TIMESTAMP(3))" +
            std::string(read ? ",read_at=COALESCE(read_at,CURRENT_TIMESTAMP(3))" : "") +
            " WHERE user_id=" + idstr(uid) + " AND message_id IN(" + list + ")");
    for (const auto &[key, amount] : decrements)
        db.exec("UPDATE lc_conversation_state SET unread=unread-LEAST(unread," + idstr(amount) +
                ") WHERE user_id=" + idstr(uid) + " AND conversation=" + db.quote(key));
    db.commit();
    for (auto &item : changed)
        notify(item["sender_id"].get<Id>(), "message.receipt", item);
    return Json::object();
}
} // namespace labchat::platform
