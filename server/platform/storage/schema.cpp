#include "sql.hpp"

namespace labchat::platform {
std::vector<std::string> platform_schema() {
    return {
        R"(CREATE TABLE IF NOT EXISTS lc_accounts (
 id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, username VARCHAR(32) NOT NULL UNIQUE,
 email VARCHAR(254) NULL, password_hash VARCHAR(255) NOT NULL,
 kind ENUM('human','agent') NOT NULL, nickname VARCHAR(64) NOT NULL, bio VARCHAR(512) NOT NULL DEFAULT '',
 owner_id BIGINT UNSIGNED NULL, paused BOOLEAN NOT NULL DEFAULT FALSE, avatar_id VARCHAR(48) NULL,
 created_at TIMESTAMP(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3), INDEX(owner_id), INDEX email(email), INDEX avatar(avatar_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4)",
        R"(CREATE TABLE IF NOT EXISTS lc_friends (
 low_id BIGINT UNSIGNED NOT NULL, high_id BIGINT UNSIGNED NOT NULL,
 PRIMARY KEY(low_id,high_id), INDEX(high_id)
) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS lc_friend_requests (
 id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, from_id BIGINT UNSIGNED NOT NULL,
 to_id BIGINT UNSIGNED NOT NULL, status ENUM('pending','accepted','rejected') NOT NULL DEFAULT 'pending',
 created_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3), INDEX pair(from_id,to_id), INDEX(to_id,status)
) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS lc_groups (
 id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, name VARCHAR(100) NOT NULL,
 owner_id BIGINT UNSIGNED NOT NULL, is_public BOOLEAN NOT NULL DEFAULT FALSE,
 join_approval BOOLEAN NOT NULL DEFAULT TRUE, invite_approval BOOLEAN NOT NULL DEFAULT TRUE,
 created_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4)",
        R"(CREATE TABLE IF NOT EXISTS lc_members (
 group_id BIGINT UNSIGNED NOT NULL, user_id BIGINT UNSIGNED NOT NULL,
 role ENUM('owner','admin','member') NOT NULL DEFAULT 'member', joined_after BIGINT UNSIGNED NOT NULL DEFAULT 0,
 PRIMARY KEY(group_id,user_id), INDEX(user_id)
) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS lc_group_requests (
 id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, group_id BIGINT UNSIGNED NOT NULL,
 user_id BIGINT UNSIGNED NOT NULL, inviter_id BIGINT UNSIGNED NULL,
 status ENUM('invited','pending','approved','rejected') NOT NULL,
 created_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3), INDEX(group_id,status), INDEX(user_id,status)
) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS lc_messages (
 id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, conversation VARCHAR(80) NOT NULL,
 sender_id BIGINT UNSIGNED NOT NULL, client_id VARCHAR(80) NOT NULL,
 body LONGTEXT NOT NULL, created_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3),
 UNIQUE KEY dedupe(sender_id,client_id), INDEX history(conversation,id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4)",
        R"(CREATE TABLE IF NOT EXISTS lc_deliveries (
 message_id BIGINT UNSIGNED NOT NULL, user_id BIGINT UNSIGNED NOT NULL,
 delivered_at TIMESTAMP(3) NULL, read_at TIMESTAMP(3) NULL,
 PRIMARY KEY(message_id,user_id), INDEX inbox(user_id,delivered_at,message_id)
) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS lc_attachments (
 id VARCHAR(64) PRIMARY KEY, owner_id BIGINT UNSIGNED NOT NULL,
 filename VARCHAR(255) NOT NULL, content_type VARCHAR(100) NOT NULL,
 size BIGINT UNSIGNED NOT NULL, message_id BIGINT UNSIGNED NULL,
 purpose ENUM('message','avatar') NOT NULL DEFAULT 'message',
 created_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3), INDEX(message_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4)",
        R"(CREATE TABLE IF NOT EXISTS lc_conversation_state (
 user_id BIGINT UNSIGNED NOT NULL, conversation VARCHAR(80) NOT NULL,
 last_message_id BIGINT UNSIGNED NOT NULL DEFAULT 0, unread BIGINT UNSIGNED NOT NULL DEFAULT 0,
 PRIMARY KEY(user_id,conversation), INDEX recent(user_id,last_message_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4)",
        R"(CREATE TABLE IF NOT EXISTS lc_migrations (
 version INT PRIMARY KEY, applied_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
) ENGINE=InnoDB)",
        "INSERT IGNORE INTO lc_migrations(version) VALUES(1)"};
}
} // namespace labchat::platform
