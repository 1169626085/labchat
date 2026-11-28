#include "platform/core/service.hpp"
#include <algorithm>
#include "conversation_key.hpp"

namespace labchat::platform {
bool Service::can_read(Sql::Connection &db, Id uid, const std::string &key, Id mid) {
    auto ids = parse_conversation(key);
    if (key.starts_with("d:") && ids.size() == 2 && ids[0] < ids[1])
        return uid == ids[0] || uid == ids[1];
    if (key.starts_with("g:") && ids.size() == 1) {
        auto rows = db.query("SELECT joined_after FROM lc_members WHERE group_id=" + idstr(ids[0]) +
                             " AND user_id=" + idstr(uid));
        return !rows.empty() && (!mid || mid > number(rows[0][0]));
    }
    return false;
}
Json Service::messaging(Id uid, const std::string &op, const Json &p) {
    if (op == "message.ack") {
        for (unsigned attempt = 0; ; ++attempt) {
            try {
                auto db = sql_.connect(true);
                return acknowledge(db, uid, p);
            } catch (const SqlError &e) {
                if (attempt >= 2 || (e.mysql_code != 1213 && e.mysql_code != 1205)) throw;
            }
        }
    }
    auto db = sql_.connect();
    if (op == "message.conversations") return conversations(db, uid, p);
    if (op == "message.history") {
        auto key = required_text(p, "conversation", 80);
        require(can_read(db, uid, key), "FORBIDDEN", "无权查看此会话");
        Id before = p.value("before", Id{0}), after = p.value("after", Id{0});
        std::string condition = "conversation=" + db.quote(key);
        if (key.starts_with("g:")) {
            auto ids = parse_conversation(key);
            auto member =
                db.query("SELECT joined_after FROM lc_members WHERE group_id=" + idstr(ids[0]) +
                         " AND user_id=" + idstr(uid));
            condition += " AND id>" + member[0][0];
        }
        if (before)
            condition += " AND id<" + idstr(before);
        if (after)
            condition += " AND id>" + idstr(after);
        auto rows = db.query(
            "SELECT id,conversation,sender_id,body,DATE_FORMAT(created_at,'%Y-%m-%dT%H:%i:%s.%fZ') "
            "FROM lc_messages WHERE " +
            condition + " ORDER BY id DESC LIMIT " + idstr(page_limit(p)));
        Json items = Json::array();
        std::size_t bytes = 0;
        for (auto &message : message_page(db, rows, uid)) {
            const auto size = message.dump().size() + 1;
            if (bytes + size > 56000 && !items.empty())
                break;
            bytes += size;
            items.push_back(std::move(message));
        }
        const bool more = items.size() < rows.size() || rows.size() == page_limit(p);
        std::reverse(items.begin(), items.end());
        return {{"items", items}, {"has_more", more}};
    }
    if (op == "message.inbox") {
        Json items = Json::array();
        Id next = p.value("after", Id{0});
        auto rows = db.query(
            "SELECT "
            "m.id,m.conversation,m.sender_id,m.body,DATE_FORMAT(m.created_at,'%Y-%m-%dT%H:%i:%s.%"
            "fZ') FROM lc_deliveries d JOIN lc_messages m ON m.id=d.message_id WHERE d.user_id=" +
            idstr(uid) + " AND d.delivered_at IS NULL AND m.id>" + idstr(next) +
            " ORDER BY m.id LIMIT " + idstr(page_limit(p)));
        std::size_t bytes = 0, consumed = 0;
        auto rendered = message_page(db, rows, uid);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto &r = rows[i];
            if (can_read(db, uid, r[1], number(r[0]))) {
                auto &message = rendered[i];
                const auto size = message.dump().size() + 1;
                if (bytes + size > 56000 && !items.empty())
                    break;
                bytes += size;
                items.push_back(std::move(message));
            }
            next = number(r[0]);
            ++consumed;
        }
        return {{"items", items},
                {"next", next},
                {"has_more", consumed < rows.size() || rows.size() == page_limit(p)}};
    }
    throw Error("NOT_FOUND", "未知消息操作");
}
} // namespace labchat::platform
