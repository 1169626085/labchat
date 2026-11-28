#include "platform/core/service.hpp"
#include "platform/security/password.hpp"

namespace labchat::platform {
Json Service::attachments(Id uid, const std::string &op, const Json &p) {
    auto db = sql_.connect(true);
    if (op == "attachment.gc") {
        Json ids = Json::array();
        auto expired =
            db.query("SELECT id FROM lc_attachments WHERE message_id IS NULL AND "
                     "NOT EXISTS(SELECT 1 FROM lc_accounts WHERE avatar_id=lc_attachments.id) AND "
                     "created_at<CURRENT_TIMESTAMP-INTERVAL 24 HOUR LIMIT 1000 FOR UPDATE");
        for (auto &row : expired) {
            db.exec("DELETE FROM lc_attachments WHERE id=" + db.quote(row[0]));
            ids.push_back(row[0]);
        }
        auto candidates = p.value("ids", Json::array());
        require(candidates.is_array() && candidates.size() <= 1000, "BAD_REQUEST", "候选文件过多");
        for (auto &item : candidates) {
            require(item.is_string(), "BAD_REQUEST", "无效文件编号");
            auto id = item.get<std::string>();
            if (id.size() == 48 &&
                db.query("SELECT id FROM lc_attachments WHERE id=" + db.quote(id)).empty())
                ids.push_back(id);
        }
        db.commit();
        return {{"ids", ids}};
    }
    if (op == "attachment.create") {
        auto name = required_text(p, "filename", 255), type = required_text(p, "content_type", 100);
        auto size = required_id(p, "size");
        auto purpose = p.value("purpose", std::string{"message"});
        require(purpose == "message" || purpose == "avatar", "BAD_REQUEST", "无效文件用途");
        if (purpose == "avatar")
            require(type == "image/webp" && size <= 1024 * 1024, "BAD_REQUEST", "头像图片无效");
        require(size <= 10 * 1024 * 1024, "TOO_LARGE", "单个附件不能超过 10 MiB");
        const auto aid = random_hex(24);
        db.exec(
            "INSERT INTO lc_attachments(id,owner_id,filename,content_type,size,purpose) VALUES(" +
            db.quote(aid) + "," + idstr(uid) + "," + db.quote(name) + "," + db.quote(type) + "," +
            idstr(size) + "," + db.quote(purpose) + ")");
        db.commit();
        return {{"id", aid}, {"filename", name}, {"content_type", type}, {"size", size}};
    }
    auto aid = required_text(p, "id", 64);
    if (op == "avatar.get") {
        const auto avatar =
            db.query("SELECT a.filename,a.content_type,a.size FROM lc_attachments a "
                     "JOIN lc_accounts u ON u.avatar_id=a.id WHERE a.id=" +
                     db.quote(aid) + " AND a.purpose='avatar'");
        require(!avatar.empty(), "NOT_FOUND", "头像不存在");
        return {{"id", aid},
                {"filename", avatar[0][0]},
                {"content_type", avatar[0][1]},
                {"size", number(avatar[0][2])}};
    }
    auto rows = db.query("SELECT owner_id,filename,content_type,size,COALESCE(message_id,0) FROM "
                         "lc_attachments WHERE id=" +
                         db.quote(aid) + " FOR UPDATE");
    require(!rows.empty(), "NOT_FOUND", "附件不存在");
    const auto &r = rows[0];
    Id mid = number(r[4]);
    if (op == "attachment.discard") {
        require(number(r[0]) == uid && !mid &&
                    db.query("SELECT id FROM lc_accounts WHERE avatar_id=" + db.quote(aid)).empty(),
                "FORBIDDEN", "只能移除自己尚未使用的附件");
        db.exec("DELETE FROM lc_attachments WHERE id=" + db.quote(aid));
        db.commit();
        return Json::object();
    }
    require(op == "attachment.get", "NOT_FOUND", "未知附件操作");
    bool allowed = number(r[0]) == uid && !mid;
    if (mid) {
        auto messages = db.query("SELECT conversation FROM lc_messages WHERE id=" + idstr(mid));
        allowed = !messages.empty() && can_read(db, uid, messages[0][0], mid);
    }
    require(allowed, "FORBIDDEN", "无权下载此附件");
    return {{"id", aid}, {"filename", r[1]}, {"content_type", r[2]}, {"size", number(r[3])}};
}
} // namespace labchat::platform
