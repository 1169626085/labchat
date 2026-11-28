#include "platform/core/service.hpp"
#include <map>
#include <set>

namespace labchat::platform {
namespace {
std::string ids_sql(const std::set<Id> &ids) {
    std::string result;
    for (auto id : ids) {
        if (!result.empty()) result += ',';
        result += idstr(id);
    }
    return result;
}
}

std::vector<Json> Service::message_page(Sql::Connection &db,
        const std::vector<std::vector<std::string>> &rows, Id uid) {
    if (rows.empty()) return {};
    std::set<Id> authors, private_ids, references;
    std::vector<Json> bodies;
    for (const auto &r : rows) {
        authors.insert(number(r[2]));
        if (r[1].starts_with("d:")) private_ids.insert(number(r[0]));
        bodies.push_back(Json::parse(r[3]));
        if (auto id = bodies.back().value("reply_to", Id{0})) references.insert(id);
    }
    std::unordered_map<Id, Json> profiles;
    for (const auto &r : db.query("SELECT id,username,COALESCE(email,''),kind,nickname,bio,"
            "COALESCE(owner_id,0),paused,COALESCE(avatar_id,'') FROM lc_accounts WHERE id IN(" +
            ids_sql(authors) + ")")) {
        auto user = profile_row(r);
        user.erase("email");
        profiles.emplace(number(r[0]), std::move(user));
    }
    std::unordered_map<Id, std::string> statuses;
    if (!private_ids.empty()) {
        for (const auto &r : db.query("SELECT message_id,MAX(delivered_at IS NOT NULL),"
                "MAX(read_at IS NOT NULL) FROM lc_deliveries WHERE message_id IN(" +
                ids_sql(private_ids) + ") GROUP BY message_id"))
            statuses[number(r[0])] = r[2] == "1" ? "read" : r[1] == "1" ? "delivered" : "sent";
    }
    std::unordered_map<Id, std::vector<std::string>> replies;
    std::unordered_map<std::string, Id> boundaries;
    if (!references.empty()) {
        bool group_reference = false;
        for (auto &r : db.query("SELECT id,conversation,sender_id,body FROM lc_messages WHERE id IN(" +
                                ids_sql(references) + ")")) {
            group_reference |= r[1].starts_with("g:");
            replies.emplace(number(r[0]), std::move(r));
        }
        if (group_reference)
            for (const auto &r : db.query("SELECT group_id,joined_after FROM lc_members WHERE user_id=" + idstr(uid)))
                boundaries["g:" + r[0]] = number(r[1]);
    }
    std::vector<Json> result;
    result.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &r = rows[i];
        const auto mid = number(r[0]);
        Json item = {{"id", mid}, {"conversation", r[1]}, {"sender", profiles.at(number(r[2]))},
                     {"created_at", r[4]}, {"content", std::move(bodies[i])},
                     {"status", statuses.contains(mid) ? statuses.at(mid) : "sent"}};
        if (auto reply = item["content"].value("reply_to", Id{0})) {
            item["reply"] = nullptr;
            if (auto it = replies.find(reply); it != replies.end()) {
                const auto &ref = it->second;
                const bool allowed = ref[1].starts_with("g:")
                    ? boundaries.contains(ref[1]) && reply > boundaries.at(ref[1])
                    : can_read(db, uid, ref[1], reply);
                if (allowed)
                    item["reply"] = {{"id", reply}, {"sender_id", number(ref[2])},
                                     {"text", Json::parse(ref[3]).value("text", std::string{})}};
            }
        }
        result.push_back(std::move(item));
    }
    return result;
}

Json Service::message_json(Sql::Connection &db, const std::vector<std::string> &row, Id uid) {
    return message_page(db, {row}, uid).front();
}
} // namespace labchat::platform
