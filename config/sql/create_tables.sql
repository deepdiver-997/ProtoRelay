-- 本脚本不选择数据库：目标库由 db_config.json 的 "database" 决定。
-- 服务启动执行 initialize_script 时会先对该库做 CREATE DATABASE IF NOT EXISTS + USE，
-- 脚本里若再写 USE / CREATE DATABASE 会被忽略并告警（见 MySQLPool::execute_sql_script）。
-- 手工执行请显式带库名：mysql -u <user> -p <database> < config/sql/create_tables.sql

-- 创建用户表
CREATE TABLE IF NOT EXISTS users (
    id BIGINT PRIMARY KEY AUTO_INCREMENT,
    mail_address VARCHAR(255) NOT NULL UNIQUE COMMENT '邮箱地址，必须唯一',
    password VARCHAR(255) NOT NULL COMMENT '加密存储的密码',
    name VARCHAR(100) NOT NULL COMMENT '用户名称',
    telephone VARCHAR(20) COMMENT '电话号码',
    status TINYINT NOT NULL DEFAULT 1 COMMENT '账户状态: 1=正常, 0=禁用',
    last_login_time TIMESTAMP NULL DEFAULT NULL COMMENT '最后登录时间',
    sent_today INT NOT NULL DEFAULT 0 COMMENT '今日已发信数（每日配额计数，配置 smtp_daily_send_limit=0 则不限）',
    sent_date DATE NULL COMMENT '计数所属日期，跨天自动归零',
    register_time TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '注册时间',
    INDEX idx_mail_address (mail_address)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='用户信息表';

-- 创建邮件表（只存储邮件元数据，不存储收发件人）
CREATE TABLE IF NOT EXISTS mails (
    id BIGINT PRIMARY KEY NOT NULL COMMENT '邮件ID（由服务器生成的Snowflake ID）',
    subject VARCHAR(998) NOT NULL COMMENT '邮件主题（超长截断，≤998 字符）',
    body_path VARCHAR(512) COMMENT '邮件正文文件路径',
    send_time TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '发送时间',
    spam_status TINYINT NOT NULL DEFAULT 0 COMMENT '0=未检测 1=正常 2=垃圾 3=检测中',
    spam_score FLOAT DEFAULT NULL COMMENT '垃圾概率分数（LLM 模式）',
    INDEX idx_send_time (send_time),
    INDEX idx_spam_status (spam_status)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='邮件元数据表';

-- 创建邮件收发件人关系表（一份邮件可能有多个收件人）
CREATE TABLE IF NOT EXISTS mail_recipients (
    id BIGINT PRIMARY KEY NOT NULL COMMENT '关系记录ID（由服务器生成的Snowflake ID）',
    mail_id BIGINT NOT NULL COMMENT '邮件ID',
    sender VARCHAR(255) NOT NULL COMMENT '发件人邮箱地址',
    recipient VARCHAR(255) NOT NULL COMMENT '收件人邮箱地址',
    source_message_id VARCHAR(255) NULL COMMENT '上游 Message-ID，用于入站去重',
    status INT NOT NULL DEFAULT 0 COMMENT '邮件状态：0已读，1未读，2未送达，3草稿，4垃圾邮件，5已删除',
    send_time TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '记录创建时间',
    FOREIGN KEY (mail_id) REFERENCES mails(id) ON DELETE CASCADE,
    UNIQUE KEY uk_mail_sender_recipient (mail_id, sender, recipient) COMMENT '同一份邮件同一对收发件人只记录一次',
    INDEX idx_mail_id (mail_id),
    INDEX idx_sender (sender),
    INDEX idx_recipient (recipient),
    INDEX idx_sender_recipient_msgid (sender, recipient, source_message_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='邮件收发件人关系表';

-- 创建出站投递队列表
CREATE TABLE IF NOT EXISTS mail_outbox (
    id BIGINT PRIMARY KEY AUTO_INCREMENT,
    mail_id BIGINT NOT NULL COMMENT '邮件ID',
    sender VARCHAR(255) NOT NULL COMMENT '发件人邮箱地址',
    recipient VARCHAR(255) NOT NULL COMMENT '外部收件人邮箱地址',
    status TINYINT NOT NULL DEFAULT 0 COMMENT '0-PENDING 1-SENDING 2-SENT 3-RETRY 4-DEAD',
    priority TINYINT NOT NULL DEFAULT 0 COMMENT '优先级',
    attempt_count INT NOT NULL DEFAULT 0 COMMENT '尝试次数',
    max_attempts INT NOT NULL DEFAULT 8 COMMENT '最大重试次数',
    next_attempt_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '下次可投递时间',
    lease_owner VARCHAR(128) NULL COMMENT '租约持有者',
    lease_until TIMESTAMP NULL COMMENT '租约过期时间',
    last_error_code VARCHAR(64) NULL COMMENT '最近错误码',
    last_error_message TEXT NULL COMMENT '最近错误信息',
    smtp_response TEXT NULL COMMENT '远端 SMTP 响应',
    sent_at TIMESTAMP NULL COMMENT '成功投递时间',
    created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
    INDEX idx_status_attempt (status, next_attempt_at, priority),
    INDEX idx_lease_until (lease_until),
    INDEX idx_mail_id (mail_id),
    CONSTRAINT fk_outbox_mail FOREIGN KEY (mail_id) REFERENCES mails(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='SMTP 出站投递状态表';

-- 创建附件表
CREATE TABLE IF NOT EXISTS attachments (
    id BIGINT PRIMARY KEY AUTO_INCREMENT,
    mail_id BIGINT NOT NULL COMMENT '所属邮件ID',
    filename VARCHAR(255) NOT NULL COMMENT '文件名',
    filepath VARCHAR(255) NOT NULL COMMENT '文件存储路径',
    file_size BIGINT NOT NULL COMMENT '文件大小（字节）',
    mime_type VARCHAR(100) COMMENT '文件MIME类型',
    upload_time TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '上传时间',
    FOREIGN KEY (mail_id) REFERENCES mails(id) ON DELETE CASCADE,
    INDEX idx_mail_id (mail_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='邮件附件表';

-- 创建邮箱表
CREATE TABLE IF NOT EXISTS mailboxes (
    id BIGINT PRIMARY KEY AUTO_INCREMENT,
    user_id BIGINT NOT NULL COMMENT '所属用户ID',
    name VARCHAR(100) NOT NULL COMMENT '邮箱名称',
    is_system BOOLEAN NOT NULL DEFAULT FALSE COMMENT '是否为系统默认邮箱',
    box_type INT COMMENT '系统邮箱类型：1收件箱，2发件箱，3垃圾箱，4草稿箱，5已删除',
    create_time TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '创建时间',
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,
    UNIQUE KEY uk_user_box (user_id, name),
    INDEX idx_user_id (user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='用户邮箱表';

-- 创建邮件-邮箱关联表
CREATE TABLE IF NOT EXISTS mail_mailbox (
    id BIGINT PRIMARY KEY AUTO_INCREMENT,
    mail_id BIGINT NOT NULL COMMENT '邮件ID',
    mailbox_id BIGINT NOT NULL COMMENT '邮箱ID',
    user_id BIGINT NOT NULL COMMENT '用户ID',
    is_starred BOOLEAN NOT NULL DEFAULT FALSE COMMENT '是否标星',
    is_important BOOLEAN NOT NULL DEFAULT FALSE COMMENT '是否重要',
    is_deleted BOOLEAN NOT NULL DEFAULT FALSE COMMENT '是否已删除',
    add_time TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP COMMENT '添加时间',
    FOREIGN KEY (mail_id) REFERENCES mails(id) ON DELETE CASCADE,
    FOREIGN KEY (mailbox_id) REFERENCES mailboxes(id) ON DELETE CASCADE,
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,
    UNIQUE KEY uk_mail_box_user (mail_id, mailbox_id, user_id),
    INDEX idx_mail_id (mail_id),
    INDEX idx_mailbox_id (mailbox_id),
    INDEX idx_user_id (user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='邮件-邮箱关联表';

-- BEGIN shared IMAP UID32 gate table (keep in sync with migration_imap_uid32.sql and the other create_tables script)
CREATE TABLE IF NOT EXISTS imap_uid_schema (
    id TINYINT PRIMARY KEY,
    ready BOOLEAN NOT NULL,
    next_uidvalidity BIGINT UNSIGNED NOT NULL,
    CHECK (id = 1 AND ready IN (0, 1) AND next_uidvalidity BETWEEN 1 AND 4294967296
           AND (ready = 0 OR next_uidvalidity > 1))
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
-- END shared IMAP UID32 gate table

-- BEGIN shared IMAP UID32 data tables (keep in sync with migration_imap_uid32.sql and the other create_tables script)
CREATE TABLE IF NOT EXISTS imap_mailbox_state (
    mailbox_id BIGINT PRIMARY KEY,
    uidvalidity INT UNSIGNED NOT NULL,
    uidnext INT UNSIGNED NOT NULL,
    UNIQUE KEY uk_imap_uidvalidity (uidvalidity),
    FOREIGN KEY (mailbox_id) REFERENCES mailboxes(id) ON DELETE CASCADE,
    CHECK (uidvalidity > 0 AND uidnext > 0)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS imap_mailbox_uid (
    mail_mailbox_id BIGINT PRIMARY KEY,
    mailbox_id BIGINT NOT NULL,
    uid INT UNSIGNED NOT NULL,
    UNIQUE KEY uk_imap_mailbox_uid (mailbox_id, uid),
    FOREIGN KEY (mail_mailbox_id) REFERENCES mail_mailbox(id) ON DELETE CASCADE,
    FOREIGN KEY (mailbox_id) REFERENCES imap_mailbox_state(mailbox_id) ON DELETE CASCADE,
    CHECK (uid BETWEEN 1 AND 4294967294)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
-- END shared IMAP UID32 data tables

-- BEGIN shared IMAP UID32 triggers (keep in sync with migration_imap_uid32.sql and the other create_tables script)
DELIMITER //
CREATE TRIGGER IF NOT EXISTS after_mailbox_insert_imap_uid32
AFTER INSERT ON mailboxes FOR EACH ROW
BEGIN
    DECLARE v_ready BOOLEAN DEFAULT NULL;
    DECLARE v_epoch BIGINT UNSIGNED DEFAULT NULL;
    DECLARE CONTINUE HANDLER FOR NOT FOUND SET v_ready = NULL;
    DECLARE EXIT HANDLER FOR 1062
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UIDVALIDITY allocation collision';

    SELECT ready, next_uidvalidity INTO v_ready, v_epoch
        FROM imap_uid_schema WHERE id = 1 FOR UPDATE;
    IF NOT (v_ready <=> 1) OR v_epoch IS NULL OR v_epoch <= 1 OR v_epoch > 4294967295 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UIDVALIDITY allocator unavailable or exhausted';
    END IF;
    IF EXISTS (SELECT 1 FROM imap_mailbox_state WHERE uidvalidity >= v_epoch) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UIDVALIDITY cursor is not ahead of live epochs';
    END IF;

    INSERT INTO imap_mailbox_state (mailbox_id, uidvalidity, uidnext) VALUES (NEW.id, v_epoch, 1);
    IF ROW_COUNT() <> 1 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP mailbox state was not inserted';
    END IF;
    UPDATE imap_uid_schema SET next_uidvalidity = v_epoch + 1 WHERE id = 1;
    IF ROW_COUNT() <> 1 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UIDVALIDITY cursor was not advanced';
    END IF;
END //

CREATE TRIGGER IF NOT EXISTS after_mail_mailbox_insert_imap_uid32
AFTER INSERT ON mail_mailbox FOR EACH ROW
BEGIN
    DECLARE v_epoch INT UNSIGNED DEFAULT NULL;
    DECLARE v_uid INT UNSIGNED DEFAULT NULL;
    DECLARE CONTINUE HANDLER FOR NOT FOUND SET v_uid = NULL;
    -- A duplicate in the UID map is corruption, not an ignorable duplicate base link.
    DECLARE EXIT HANDLER FOR 1062
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID allocation collision';

    IF NOT EXISTS (SELECT 1 FROM imap_uid_schema WHERE id = 1 AND ready = 1) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID schema is not ready';
    END IF;
    SELECT uidvalidity, uidnext INTO v_epoch, v_uid
        FROM imap_mailbox_state WHERE mailbox_id = NEW.mailbox_id FOR UPDATE;
    -- UINT32_MAX stays representable on the wire as UIDNEXT when the mailbox is exhausted.
    IF v_epoch IS NULL OR v_epoch = 0 OR v_uid IS NULL OR v_uid = 0 OR v_uid >= 4294967295 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP mailbox UID allocator unavailable or exhausted';
    END IF;
    IF EXISTS (SELECT 1 FROM imap_mailbox_uid WHERE mailbox_id = NEW.mailbox_id AND uid >= v_uid) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UIDNEXT is not ahead of live UIDs';
    END IF;

    INSERT INTO imap_mailbox_uid (mail_mailbox_id, mailbox_id, uid) VALUES (NEW.id, NEW.mailbox_id, v_uid);
    IF ROW_COUNT() <> 1 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID mapping was not inserted';
    END IF;
    UPDATE imap_mailbox_state SET uidnext = v_uid + 1 WHERE mailbox_id = NEW.mailbox_id;
    IF ROW_COUNT() <> 1 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UIDNEXT was not advanced';
    END IF;
END //
DELIMITER ;
-- END shared IMAP UID32 triggers

-- Publish the gate only for a fresh schema with no legacy mailbox IDs. Existing databases
-- must use migration_imap_uid32.sql while quiesced. Never replace an existing gate here.
/*!80000 SET @imap_uid32_saved_stats_expiry = @@SESSION.information_schema_stats_expiry */;
/*!80000 SET SESSION information_schema_stats_expiry = 0 */;
INSERT INTO imap_uid_schema (id, ready, next_uidvalidity)
SELECT 1, 1, 1000000001
FROM information_schema.TABLES
WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'mailboxes' AND AUTO_INCREMENT = 1
  AND NOT EXISTS (SELECT 1 FROM mailboxes)
  AND NOT EXISTS (SELECT 1 FROM mail_mailbox)
  AND NOT EXISTS (SELECT 1 FROM imap_mailbox_state)
  AND NOT EXISTS (SELECT 1 FROM imap_mailbox_uid)
  AND 2 = (SELECT COUNT(*) FROM information_schema.TRIGGERS
           WHERE TRIGGER_SCHEMA = DATABASE() AND ACTION_TIMING = 'AFTER' AND EVENT_MANIPULATION = 'INSERT'
             AND ((TRIGGER_NAME = 'after_mailbox_insert_imap_uid32' AND EVENT_OBJECT_TABLE = 'mailboxes')
               OR (TRIGGER_NAME = 'after_mail_mailbox_insert_imap_uid32' AND EVENT_OBJECT_TABLE = 'mail_mailbox')))
ON DUPLICATE KEY UPDATE next_uidvalidity = imap_uid_schema.next_uidvalidity;
/*!80000 SET SESSION information_schema_stats_expiry = @imap_uid32_saved_stats_expiry */;

-- per-mailbox UIDNEXT 高水位（RFC 3501 §2.3.1.1 原子推进，防并发撞值/expunge 回落）
-- mailbox_id 主键支撑 INSERT ... ON DUPLICATE KEY UPDATE 的冲突键
CREATE TABLE IF NOT EXISTS mailbox_uidnext (
    mailbox_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    uidnext BIGINT UNSIGNED NOT NULL DEFAULT 1
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='per-mailbox UIDNEXT 高水位';

-- 创建分片映射表（table 模式分片路由使用）
CREATE TABLE IF NOT EXISTS user_shards (
    id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
    email VARCHAR(320) NOT NULL UNIQUE COMMENT '用户邮箱',
    shard_id INT UNSIGNED NOT NULL COMMENT '分片索引',
    created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    INDEX idx_email (email)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='用户-分片映射表';

-- POP3 单会话锁（每用户一把锁，防多客户端同时收同一邮箱）
-- user_id 主键即 ON DUPLICATE KEY UPDATE 的冲突键；异 session 尝试获取时保持旧锁。
CREATE TABLE IF NOT EXISTS pop3_session_lock (
    user_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
    session_id VARCHAR(64) NOT NULL,
    acquired_at DATETIME NOT NULL,
    last_heartbeat DATETIME NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='POP3 会话锁';

-- 邮件别名/组表（2026-10-18 webmail 开工）
-- alias→target 多行 = 免费邮件组（一份邮件投递给全部在用目标）。
-- 红线：target 必须是 users 表已存在的在用账号——写入侧（管理后台）负责校验，
-- 读取侧（RCPT 展开 build_alias_targets_query）再 JOIN users 兜底；别名不是
-- users 行，alias→alias 链在两侧都不成立（JOIN 直接排除），天然无环。
CREATE TABLE IF NOT EXISTS mail_aliases (
    id BIGINT PRIMARY KEY AUTO_INCREMENT,
    alias_address VARCHAR(255) NOT NULL COMMENT '别名/组地址（完整地址，本地域名）',
    target_address VARCHAR(255) NOT NULL COMMENT '投递目标（必须是 users.mail_address 且 status=1）',
    is_active TINYINT(1) NOT NULL DEFAULT 1 COMMENT '0=停用（RCPT 展开跳过）',
    created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
    UNIQUE KEY uk_alias_target (alias_address, target_address),
    INDEX idx_alias_address (alias_address)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='邮件别名/组表：alias→target 多行=邮件组';

-- 创建系统默认邮箱的存储过程
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS create_default_mailboxes(IN p_user_id BIGINT)
BEGIN
    -- 创建收件箱
    INSERT INTO mailboxes (user_id, name, is_system, box_type) 
    VALUES (p_user_id, '收件箱', TRUE, 1);
    
    -- 创建已发送（box_type=2 是权威判据；名字用"已发送"以匹配客户端惯例）
    INSERT INTO mailboxes (user_id, name, is_system, box_type) 
    VALUES (p_user_id, '已发送', TRUE, 2);
    
    -- 创建垃圾箱
    INSERT INTO mailboxes (user_id, name, is_system, box_type) 
    VALUES (p_user_id, '垃圾箱', TRUE, 3);
    
    -- 创建已删除
    INSERT INTO mailboxes (user_id, name, is_system, box_type) 
    VALUES (p_user_id, '已删除', TRUE, 4);
    
    -- 创建草稿箱
    INSERT INTO mailboxes (user_id, name, is_system, box_type) 
    VALUES (p_user_id, '草稿箱', TRUE, 5);
END //
DELIMITER ;

-- 创建用户注册后自动创建默认邮箱的触发器
DELIMITER //
CREATE TRIGGER IF NOT EXISTS after_user_insert
AFTER INSERT ON users
FOR EACH ROW
BEGIN
    CALL create_default_mailboxes(NEW.id);
END //
DELIMITER ;

-- ============================================================
-- 迁移：已有数据库加垃圾检测字段
-- ============================================================
-- 新版本 mails 表增加了 spam_status 和 spam_score 列。
-- 对已有数据库执行：
--   ALTER TABLE mails ADD COLUMN spam_status TINYINT NOT NULL DEFAULT 0;
--   ALTER TABLE mails ADD COLUMN spam_score FLOAT DEFAULT NULL;
--   ALTER TABLE mails ADD INDEX idx_spam_status (spam_status);
-- Shared Webmail session registry (authoritative shard 0). No raw tokens/passwords.
CREATE TABLE IF NOT EXISTS web_sessions (
    token_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL PRIMARY KEY,
    user_id BIGINT UNSIGNED NOT NULL,
    account_address VARCHAR(255) NOT NULL,
    account_shard INT UNSIGNED NOT NULL,
    credential_stamp CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
    expires_at DATETIME NOT NULL,
    UNIQUE KEY uk_web_sessions_account (account_shard,user_id),
    KEY idx_web_sessions_expiry (expires_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
