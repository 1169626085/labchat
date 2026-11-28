#include "platform/core/service.hpp"
#include "conversation_key.hpp"
#include <algorithm>

namespace labchat::platform {
Service::PreparedSend Service::prepare_send(Sql::Connection &db, const PendingSend &job,
        const Json &sender, SendContext &context) {
    const auto uid = job.uid;
    const auto &p = job.params;
    PreparedSend prepared;
    prepared.uid = uid;
    prepared.sender = sender;
    prepared.sender.erase("email");
    auto key = required_text(p, "conversation", 80), client_id = required_text(p, "client_id", 80);
    prepared.key = key;
    prepared.client = client_id;
    auto duplicate = db.query(
        "SELECT id,conversation,sender_id,body,DATE_FORMAT(created_at,'%Y-%m-%dT%H:%i:%s.%fZ') "
        "FROM lc_messages WHERE sender_id=" +
        idstr(uid) + " AND client_id=" + db.quote(client_id));
    if (!duplicate.empty()) {
        require(duplicate[0][1] == key, "CONFLICT", "客户端消息编号已用于另一会话");
        require(can_read(db, uid, key, number(duplicate[0][0])), "FORBIDDEN", "无权查看原消息");
        prepared.result = message_json(db, duplicate[0], uid);
        return prepared;
    }
    auto ids = parse_conversation(key);
    std::vector<Id> recipients;
    if (key.starts_with("g:") && ids.size() == 1) {
        auto it = context.members.find(key);
        if (it == context.members.end()) {
            require(!db.query("SELECT id FROM lc_groups WHERE id=" + idstr(ids[0])).empty(),
                    "NOT_FOUND", "群聊不存在");
            std::vector<std::pair<Id, Id>> members;
            for (const auto &r : db.query("SELECT user_id,joined_after FROM lc_members WHERE group_id=" + idstr(ids[0]) + " ORDER BY user_id"))
                members.emplace_back(number(r[0]), number(r[1]));
            it = context.members.emplace(key, std::move(members)).first;
        }
        bool member = false;
        for (const auto &[user, boundary] : it->second) {
            if (user == uid) member = true;
            else { recipients.push_back(user); prepared.recipients.emplace_back(user, boundary); }
        }
        require(member, "FORBIDDEN", "只有群成员可以发送消息");
    } else {
        require(key.starts_with("d:") && ids.size() == 2 && ids[0] < ids[1] &&
                    (uid == ids[0] || uid == ids[1]),
                "BAD_REQUEST", "会话编号不正确");
        Id target = uid == ids[0] ? ids[1] : ids[0];
        if (!context.friendships.contains(key)) {
            require(friends(db, uid, target), "NOT_FRIENDS", "需要先加好友才能私聊");
            context.friendships.insert(key);
        }
        prepared.recipients.emplace_back(target, 0);
        recipients.push_back(target);
    }
    Json content = p.value("content", Json::object());
    require(content.is_object(), "BAD_REQUEST", "消息内容格式不正确");
    auto text = content.value("text", std::string{});
    auto attachments = content.value("attachments", Json::array()),
         mentions = content.value("mentions", Json::array());
    require(text.size() <= 4096 && attachments.is_array() && attachments.size() <= 8 &&
                mentions.is_array() && mentions.size() <= 100 &&
                (!text.empty() || !attachments.empty()),
            "BAD_REQUEST", "消息为空、正文超过 4 KiB 或附件数量过多");
    // Normalize content; identity and delivery metadata can never be supplied by a caller.
    content = {{"text", text},
               {"attachments", attachments},
               {"mentions", mentions},
               {"reply_to", content.value("reply_to", Id{0})}};
    Id reply = content["reply_to"].get<Id>();
    if (reply) {
        auto rows = db.query("SELECT conversation,sender_id,body FROM lc_messages WHERE id=" + idstr(reply));
        require(!rows.empty() && rows[0][0] == key && can_read(db, uid, key, reply), "FORBIDDEN",
                "无权引用此消息");
        prepared.reply = {{"id", reply}, {"sender_id", number(rows[0][1])},
                          {"text", Json::parse(rows[0][2]).value("text", std::string{})}};
    }
    for (auto &mention : mentions) {
        require(mention.is_number_unsigned(), "BAD_REQUEST", "提及对象必须是账号编号");
        auto target = mention.get<Id>();
        require(std::find(recipients.begin(), recipients.end(), target) != recipients.end() ||
                    target == uid,
                "BAD_REQUEST", "提及对象不在会话中");
    }
    Json safe_attachments = Json::array();
    for (auto &value : attachments) {
        require(value.is_string(), "BAD_REQUEST", "附件必须使用上传后的编号");
        auto aid = value.get<std::string>();
        require(!context.attachments.contains(aid), "FORBIDDEN", "附件已用于同批次的其他消息");
        auto rows = db.query("SELECT id,filename,content_type,size,COALESCE(message_id,0) FROM "
                             "lc_attachments WHERE purpose='message' AND id=" +
                             db.quote(aid) + " AND owner_id=" + idstr(uid) + " FOR UPDATE");
        require(!rows.empty() && number(rows[0][4]) == 0, "FORBIDDEN",
                "附件不存在、已发送或不属于当前账号");
        safe_attachments.push_back({{"id", aid},
                                    {"filename", rows[0][1]},
                                    {"content_type", rows[0][2]},
                                    {"size", number(rows[0][3])}});
    }
    content["attachments"] = safe_attachments;
    prepared.content = std::move(content);
    for (const auto &attachment : prepared.content["attachments"])
        context.attachments.insert(attachment["id"].get<std::string>());
    return prepared;
}
} // namespace labchat::platform
