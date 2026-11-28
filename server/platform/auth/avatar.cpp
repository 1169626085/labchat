#include "platform/core/service.hpp"
#include <cstdio>
#include <regex>

namespace labchat::platform {
void Service::publish_profile(Sql::Connection &db, Id uid, Json user) {
    // Profile writes are already committed. A failed notification must not turn a
    // successful avatar replacement into an apparent upload failure.
    try {
        user.erase("email");
        const auto id = idstr(uid);
        auto recipients =
            db.query("SELECT " + id + " UNION SELECT IF(low_id=" + id +
                     ",high_id,low_id) FROM lc_friends WHERE low_id=" + id + " OR high_id=" + id +
                     " UNION SELECT peer.user_id FROM lc_members self JOIN lc_members peer ON "
                     "self.group_id=peer.group_id WHERE self.user_id=" +
                     id);
        for (const auto &row : recipients)
            notify(number(row[0]), "profile.changed", {{"user", user}});
    } catch (const std::exception &) {
        std::fprintf(stderr, "profile notification failed for account %llu\n",
                     static_cast<unsigned long long>(uid));
    }
}

Json Service::update_avatar(Id uid, const Json &p) {
    require(p.contains("id") && p["id"].is_string(), "BAD_REQUEST", "缺少头像编号");
    const auto next = p["id"].get<std::string>();
    require(next.empty() || std::regex_match(next, std::regex("[a-f0-9]{48}")), "BAD_REQUEST",
            "头像编号不正确");
    auto db = sql_.connect(true);
    const auto rows = db.query(
        "SELECT COALESCE(avatar_id,'') FROM lc_accounts WHERE id=" + idstr(uid) + " FOR UPDATE");
    const auto previous = rows.at(0).at(0);
    if (!next.empty()) {
        const auto image = db.query("SELECT owner_id,purpose,content_type,size,message_id IS NULL "
                                    "FROM lc_attachments WHERE id=" +
                                    db.quote(next) + " FOR UPDATE");
        require(!image.empty() && number(image[0][0]) == uid && image[0][1] == "avatar" &&
                    image[0][2] == "image/webp" && number(image[0][3]) <= 1024 * 1024 &&
                    image[0][4] == "1",
                "FORBIDDEN", "只能使用自己上传的头像图片");
    }
    db.exec("UPDATE lc_accounts SET avatar_id=" + (next.empty() ? "NULL" : db.quote(next)) +
            " WHERE id=" + idstr(uid));
    const auto retired = previous != next ? previous : std::string{};
    if (!retired.empty())
        db.exec("DELETE FROM lc_attachments WHERE id=" + db.quote(retired) +
                " AND owner_id=" + idstr(uid) + " AND purpose='avatar' AND message_id IS NULL");
    auto user = profile(db, uid);
    db.commit();
    publish_profile(db, uid, user);
    return {{"user", user}, {"retired_id", retired}};
}
} // namespace labchat::platform
