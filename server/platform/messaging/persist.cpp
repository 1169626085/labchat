#include "platform/core/service.hpp"
#include <map>

namespace labchat::platform {
void Service::persist_sends(Sql::Connection &db, const std::vector<PreparedSend *> &messages,
                            std::vector<std::pair<Id, Json>> &outgoing) {
    if (messages.empty()) return;
    std::string inserts = "INSERT INTO lc_messages(conversation,sender_id,client_id,body) VALUES ";
    std::string keys;
    std::map<std::pair<Id, std::string>, PreparedSend *> lookup;
    for (auto *m : messages) {
        if (!keys.empty()) { keys += ','; inserts += ','; }
        inserts += "(" + db.quote(m->key) + "," + idstr(m->uid) + "," + db.quote(m->client) +
                   "," + db.quote(m->content.dump()) + ")";
        keys += "(" + idstr(m->uid) + "," + db.quote(m->client) + ")";
        lookup[{m->uid, m->client}] = m;
    }
    db.exec(inserts);
    // Resolve generated ids by unique business keys; never assume auto-increment
    // is contiguous (server offsets, triggers and concurrent inserts may differ).
    for (const auto &r : db.query("SELECT id,sender_id,client_id,DATE_FORMAT(created_at,'%Y-%m-%dT%H:%i:%s.%fZ') "
                                  "FROM lc_messages WHERE (sender_id,client_id) IN(" + keys + ")")) {
        auto *m = lookup.at({number(r[1]), r[2]});
        m->mid = number(r[0]);
        m->result = {{"id", m->mid}, {"conversation", m->key}, {"sender", m->sender},
                     {"created_at", r[3]}, {"content", m->content}, {"status", "sent"}};
        if (!m->reply.is_null()) m->result["reply"] = m->reply;
    }
    std::string deliveries;
    std::map<std::pair<Id, std::string>, std::pair<Id, Id>> summaries;
    auto flush_deliveries = [&] {
        if (!deliveries.empty()) db.exec("INSERT INTO lc_deliveries(message_id,user_id) VALUES " + deliveries);
        deliveries.clear();
    };
    for (auto *m : messages) {
        require(m->mid != 0, "DATABASE_ERROR", "消息编号读取失败");
        summaries[{m->uid, m->key}].first = std::max(summaries[{m->uid, m->key}].first, m->mid);
        for (const auto &[uid, boundary] : m->recipients) {
            if (!deliveries.empty()) deliveries += ',';
            deliveries += "(" + idstr(m->mid) + "," + idstr(uid) + ")";
            if (deliveries.size() >= 32768) flush_deliveries();
            auto &state = summaries[{uid, m->key}];
            state.first = std::max(state.first, m->mid);
            ++state.second;
            auto event = m->result;
            if (m->key.starts_with("g:") && !m->reply.is_null() && m->reply["id"].get<Id>() <= boundary)
                event["reply"] = nullptr;
            outgoing.emplace_back(uid, std::move(event));
        }
        for (const auto &attachment : m->content["attachments"])
            db.exec("UPDATE lc_attachments SET message_id=" + idstr(m->mid) +
                    " WHERE id=" + db.quote(attachment["id"].get<std::string>()));
    }
    flush_deliveries();
    std::string states;
    auto flush_states = [&] {
        if (!states.empty())
            db.exec("INSERT INTO lc_conversation_state(user_id,conversation,last_message_id,unread) VALUES " + states +
                    " ON DUPLICATE KEY UPDATE last_message_id=GREATEST(last_message_id,VALUES(last_message_id)),"
                    "unread=unread+VALUES(unread)");
        states.clear();
    };
    // Stable lock order for updates shared with acknowledgements.
    for (const auto &[key, state] : summaries) {
        if (!states.empty()) states += ',';
        states += "(" + idstr(key.first) + "," + db.quote(key.second) + "," + idstr(state.first) + "," + idstr(state.second) + ")";
        if (states.size() >= 32768) flush_states();
    }
    flush_states();
}
} // namespace labchat::platform
