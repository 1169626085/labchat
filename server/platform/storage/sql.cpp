#include "sql.hpp"
#include <cstdio>

namespace labchat::platform {
Sql::Sql(storage::DatabaseConfig config) : pool_(std::move(config)) { migrate(); }
Sql::Connection::Connection(storage::MySqlConnectionPool &pool, bool transaction)
    : lease_(pool.acquire()), transaction_(transaction) {
    require(bool(lease_), "DATABASE_UNAVAILABLE", "无法连接 MySQL，请检查数据库配置");
    if (transaction_) {
        exec("START TRANSACTION");
    }
}
Sql::Connection::~Connection() {
    if (transaction_ && mysql_query(lease_.get(), "ROLLBACK") != 0)
        lease_.invalidate();
}
std::uint64_t Sql::Connection::exec(const std::string &sql) {
    if (mysql_real_query(lease_.get(), sql.data(), sql.size()) != 0) {
        const auto code = mysql_errno(lease_.get());
        std::fprintf(stderr, "platform mysql error %u: %s\n", code, mysql_error(lease_.get()));
        if (code == 2006 || code == 2013)
            lease_.invalidate();
        throw SqlError(code);
    }
    return mysql_affected_rows(lease_.get());
}
std::vector<std::vector<std::string>> Sql::Connection::query(const std::string &sql) {
    exec(sql);
    MYSQL_RES *result = mysql_store_result(lease_.get());
    require(result != nullptr, "DATABASE_ERROR", "读取数据库结果失败");
    std::vector<std::vector<std::string>> rows;
    const auto count = mysql_num_fields(result);
    while (auto row = mysql_fetch_row(result)) {
        auto lengths = mysql_fetch_lengths(result);
        std::vector<std::string> cells;
        for (unsigned i = 0; i < count; ++i)
            cells.emplace_back(row[i] ? std::string(row[i], lengths[i]) : "");
        rows.push_back(std::move(cells));
    }
    mysql_free_result(result);
    return rows;
}
std::string Sql::Connection::quote(std::string_view value) {
    std::string escaped(value.size() * 2 + 1, '\0');
    const auto size =
        mysql_real_escape_string(lease_.get(), escaped.data(), value.data(), value.size());
    escaped.resize(size);
    return "'" + escaped + "'";
}
Id Sql::Connection::last_id() const { return mysql_insert_id(lease_.get()); }
void Sql::Connection::commit() {
    if (transaction_) {
        exec("COMMIT");
        transaction_ = false;
    }
}
void Sql::migrate() {
    auto db = connect();
    const std::string migration_lock = "CONCAT('labchat:',LEFT(SHA2(DATABASE(),256),40))";
    require(db.query("SELECT GET_LOCK(" + migration_lock + ",30)").at(0).at(0) == "1",
            "DATABASE_UNAVAILABLE", "等待数据库升级锁超时");
    struct Release {
        Connection &db;
        const std::string &name;
        ~Release() { try { db.query("SELECT RELEASE_LOCK(" + name + ")"); } catch (...) {} }
    } release{db, migration_lock};
    for (const auto &statement : platform_schema())
        db.exec(statement);
    auto migrated = db.query("SELECT version FROM lc_migrations WHERE version=2");
    if (migrated.empty()) {
        const auto legacy = db.query("SELECT TABLE_NAME FROM information_schema.TABLES WHERE "
                                     "TABLE_SCHEMA=DATABASE() AND TABLE_NAME='users'");
        if (!legacy.empty()) {
            require(number(db.query("SELECT COUNT(*) FROM lc_accounts")[0][0]) == 0,
                    "MIGRATION_CONFLICT", "旧账号和新账号同时存在，请先备份并处理编号映射，再迁移");
            db.exec("START TRANSACTION");
            try {
                db.exec("INSERT INTO "
                        "lc_accounts(id,username,password_hash,kind,nickname,created_at) SELECT "
                        "id,username,CONCAT('legacy$',password_hash),'human',username,created_at "
                        "FROM users");
                const auto table_exists = [&](const std::string &table) {
                    return !db.query("SELECT 1 FROM information_schema.TABLES WHERE "
                                     "TABLE_SCHEMA=DATABASE() AND TABLE_NAME=" +
                                     db.quote(table))
                                .empty();
                };
                if (table_exists("friend_requests")) {
                    db.exec("INSERT IGNORE INTO lc_friends(low_id,high_id) SELECT "
                            "LEAST(from_user_id,to_user_id),GREATEST(from_user_id,to_user_id) FROM "
                            "friend_requests WHERE status='accepted'");
                    db.exec("INSERT INTO lc_friend_requests(id,from_id,to_id,status,created_at) "
                            "SELECT f.id,f.from_user_id,f.to_user_id,f.status,f.created_at FROM "
                            "friend_requests f JOIN (SELECT MAX(id) id FROM friend_requests GROUP "
                            "BY from_user_id,to_user_id) latest ON f.id=latest.id");
                }
                if (table_exists("rooms"))
                    db.exec("INSERT INTO lc_groups(id,name,owner_id,created_at) SELECT "
                            "id,name,owner_id,created_at FROM rooms");
                if (table_exists("messages"))
                    db.exec("INSERT INTO "
                            "lc_messages(id,conversation,sender_id,client_id,body,created_at) "
                            "SELECT id,IF(room_id IS NOT "
                            "NULL,CONCAT('g:',room_id),CONCAT('d:',LEAST(sender_id,recipient_id),':"
                            "',GREATEST(sender_id,recipient_id))),sender_id,CONCAT('legacy:',id),"
                            "JSON_OBJECT('text',body,'attachments',JSON_ARRAY(),'mentions',JSON_"
                            "ARRAY(),'reply_to',0),created_at FROM messages WHERE room_id IS NOT "
                            "NULL OR recipient_id IS NOT NULL");
                if (table_exists("room_members")) {
                    db.exec(
                        "INSERT INTO lc_members(group_id,user_id,role,joined_after) SELECT "
                        "rm.room_id,rm.user_id,IF(g.owner_id=rm.user_id,'owner','member'),COALESCE("
                        "(SELECT MAX(m.id) FROM lc_messages m WHERE "
                        "m.conversation=CONCAT('g:',rm.room_id) AND m.created_at<=rm.joined_at),0) "
                        "FROM room_members rm JOIN lc_groups g ON g.id=rm.room_id");
                    db.exec("INSERT IGNORE INTO lc_members(group_id,user_id,role) SELECT "
                            "id,owner_id,'owner' FROM lc_groups");
                }
                if (table_exists("room_invites"))
                    db.exec("INSERT INTO "
                            "lc_group_requests(group_id,user_id,inviter_id,status,created_at) "
                            "SELECT room_id,invitee_id,inviter_id,'invited',created_at FROM "
                            "room_invites WHERE status='pending'");
                if (table_exists("offline_messages"))
                    db.exec("INSERT IGNORE INTO lc_deliveries(message_id,user_id,delivered_at) "
                            "SELECT o.message_id,o.user_id,o.delivered_at FROM offline_messages o "
                            "JOIN lc_messages m ON m.id=o.message_id");
                db.exec("INSERT INTO lc_migrations(version) VALUES(2)");
                db.exec("COMMIT");
            } catch (...) {
                db.exec("ROLLBACK");
                throw;
            }
        } else
            db.exec("INSERT INTO lc_migrations(version) VALUES(2)");
    }
    if (db.query("SELECT version FROM lc_migrations WHERE version=3").empty()) {
        const auto index = db.query(
            "SELECT NON_UNIQUE FROM information_schema.STATISTICS WHERE TABLE_SCHEMA=DATABASE() "
            "AND TABLE_NAME='lc_friend_requests' AND INDEX_NAME='pair' LIMIT 1");
        if (!index.empty() && index[0][0] == "0")
            db.exec(
                "ALTER TABLE lc_friend_requests DROP INDEX pair, ADD INDEX pair(from_id,to_id)");
        db.exec("INSERT INTO lc_migrations(version) VALUES(3)");
    }
    if (db.query("SELECT version FROM lc_migrations WHERE version=4").empty()) {
        const auto index = db.query(
            "SELECT NON_UNIQUE FROM information_schema.STATISTICS WHERE TABLE_SCHEMA=DATABASE() "
            "AND TABLE_NAME='lc_accounts' AND INDEX_NAME='email' LIMIT 1");
        if (index.empty())
            db.exec("ALTER TABLE lc_accounts ADD INDEX email(email)");
        else if (index[0][0] == "0")
            db.exec("ALTER TABLE lc_accounts DROP INDEX email, ADD INDEX email(email)");
        db.exec("INSERT INTO lc_migrations(version) VALUES(4)");
    }
    if (db.query("SELECT version FROM lc_migrations WHERE version=5").empty()) {
        if (db.query("SELECT 1 FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() "
                     "AND TABLE_NAME='lc_accounts' AND COLUMN_NAME='avatar_id'")
                .empty())
            db.exec("ALTER TABLE lc_accounts ADD COLUMN avatar_id VARCHAR(48) NULL");
        if (db.query("SELECT 1 FROM information_schema.STATISTICS WHERE TABLE_SCHEMA=DATABASE() "
                     "AND TABLE_NAME='lc_accounts' AND INDEX_NAME='avatar'")
                .empty())
            db.exec("ALTER TABLE lc_accounts ADD INDEX avatar(avatar_id)");
        if (db.query("SELECT 1 FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() "
                     "AND TABLE_NAME='lc_attachments' AND COLUMN_NAME='purpose'")
                .empty())
            db.exec("ALTER TABLE lc_attachments ADD COLUMN purpose ENUM('message','avatar') "
                    "NOT NULL DEFAULT 'message'");
        db.exec("INSERT INTO lc_migrations(version) VALUES(5)");
    }
    if (db.query("SELECT version FROM lc_migrations WHERE version=6").empty()) {
        db.exec("START TRANSACTION");
        try {
            db.exec(R"(INSERT INTO lc_conversation_state(user_id,conversation,last_message_id,unread)
SELECT k.user_id,k.conversation,COALESCE(MAX(m.id),0),COUNT(d.message_id)
FROM (
 SELECT low_id user_id,CONCAT('d:',low_id,':',high_id) conversation,0 boundary FROM lc_friends
 UNION ALL SELECT high_id,CONCAT('d:',low_id,':',high_id),0 FROM lc_friends
 UNION ALL SELECT user_id,CONCAT('g:',group_id),joined_after FROM lc_members
) k
LEFT JOIN lc_messages m ON m.conversation=k.conversation AND m.id>k.boundary
LEFT JOIN lc_deliveries d ON d.message_id=m.id AND d.user_id=k.user_id AND d.read_at IS NULL
GROUP BY k.user_id,k.conversation
ON DUPLICATE KEY UPDATE last_message_id=VALUES(last_message_id),unread=VALUES(unread))");
            db.exec("INSERT INTO lc_migrations(version) VALUES(6)");
            db.exec("COMMIT");
        } catch (...) {
            db.exec("ROLLBACK");
            throw;
        }
    }
}
} // namespace labchat::platform
