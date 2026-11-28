#include "platform/core/service.hpp"

namespace labchat::platform {
Json Service::conversations(Sql::Connection &db, Id uid, const Json &p) {
    const auto id = idstr(uid);
    const auto limit = page_limit(p);
    std::string cursor;
    if (p.contains("before_key")) {
        const auto key = required_text(p, "before_key", 80);
        const auto before = idstr(p.value("before_id", Id{0}));
        cursor = " AND (COALESCE(s.last_message_id,0)<" + before +
                 " OR (COALESCE(s.last_message_id,0)=" + before +
                 " AND k.conversation>" + db.quote(key) + "))";
    }
    auto rows = db.query(
        "SELECT k.conversation,COALESCE(s.unread,0),COALESCE(s.last_message_id,0),"
        "m.id,m.conversation,m.sender_id,m.body,DATE_FORMAT(m.created_at,'%Y-%m-%dT%H:%i:%s.%fZ') "
        "FROM (SELECT CONCAT('d:',low_id,':',high_id) conversation,0 boundary FROM lc_friends "
        "WHERE low_id=" + id + " OR high_id=" + id +
        " UNION ALL SELECT CONCAT('g:',group_id),joined_after FROM lc_members WHERE user_id=" + id +
        ") k LEFT JOIN lc_conversation_state s ON s.user_id=" + id +
        " AND s.conversation=k.conversation LEFT JOIN lc_messages m ON m.id=s.last_message_id "
        "AND m.id>k.boundary WHERE 1=1" + cursor +
        " ORDER BY COALESCE(s.last_message_id,0) DESC,k.conversation LIMIT " + idstr(limit + 1));
    bool more = rows.size() > limit;
    if (more) rows.resize(limit);
    std::vector<std::vector<std::string>> messages;
    for (const auto &r : rows)
        if (!r[3].empty()) messages.emplace_back(r.begin() + 3, r.end());
    auto rendered = message_page(db, messages, uid);
    Json items = Json::array();
    std::size_t index = 0, bytes = 0, consumed = 0;
    for (const auto &r : rows) {
        Json item = {{"conversation", r[0]}, {"unread", number(r[1])},
                     {"last", r[3].empty() ? Json(nullptr) : std::move(rendered[index++])}};
        const auto size = item.dump().size() + 1;
        if (bytes + size > 56000 && !items.empty()) { more = true; break; }
        bytes += size;
        items.push_back(std::move(item));
        ++consumed;
    }
    Json next = nullptr;
    if (more && !rows.empty())
        next = {{"before_id", number(rows[consumed - 1][2])}, {"before_key", rows[consumed - 1][0]}};
    return {{"items", items}, {"has_more", more}, {"next", next}};
}
} // namespace labchat::platform
