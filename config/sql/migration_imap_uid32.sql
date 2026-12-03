-- Durable 32-bit IMAP UIDs. MySQL 8.0.29+. Run per existing schema in a dedicated batch session:
--   mysql --database=<schema> < config/sql/migration_imap_uid32.sql
-- Stop all old/new writers and IMAP readers before running. Do not use --force or run from
-- initialize_script. Do not restart legacy IMAP after cutover: it would publish the old epoch.
-- DDL commits independently. ready=0 persists until both triggers are in place and the data
-- transaction commits. On interruption, rerun this script before resuming traffic.

SET @imap_uid32_lock = SHA2(CONCAT('protorelay:imap-uid32:', LOWER(DATABASE())), 256);
CREATE TEMPORARY TABLE imap_uid32_migration_guard (acquired TINYINT PRIMARY KEY) ENGINE=InnoDB;
-- Fail on duplicate 0 if another migration holds the lock or GET_LOCK returns an error.
INSERT INTO imap_uid32_migration_guard VALUES (0), (COALESCE(GET_LOCK(@imap_uid32_lock, 0), 0));
DROP TEMPORARY TABLE imap_uid32_migration_guard;
SELECT DATABASE() AS schema_name, 'IMAP UID32 migration started' AS migration_status;

-- BEGIN shared IMAP UID32 gate table (keep in sync with both create_tables*.sql files)
CREATE TABLE IF NOT EXISTS imap_uid_schema (
    id TINYINT PRIMARY KEY,
    ready BOOLEAN NOT NULL,
    next_uidvalidity BIGINT UNSIGNED NOT NULL,
    CHECK (id = 1 AND ready IN (0, 1) AND next_uidvalidity BETWEEN 1 AND 4294967296
           AND (ready = 0 OR next_uidvalidity > 1))
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
-- END shared IMAP UID32 gate table

-- Cursor 1 is reserved to distinguish an uninitialized schema from a previously published one.
-- A rerun validates the latter without ever assigning a replacement epoch or UID.
START TRANSACTION;
INSERT INTO imap_uid_schema (id, ready, next_uidvalidity) VALUES (1, 0, 1)
ON DUPLICATE KEY UPDATE ready = 0;
COMMIT;

-- BEGIN shared IMAP UID32 data tables (keep in sync with both create_tables*.sql files)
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

DROP TRIGGER IF EXISTS after_mailbox_insert_imap_uid32;
DROP TRIGGER IF EXISTS after_mail_mailbox_insert_imap_uid32;

-- BEGIN shared IMAP UID32 triggers (keep in sync with both create_tables*.sql files)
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

-- Use the engine's current AUTO_INCREMENT, not an INFORMATION_SCHEMA cached value.
/*!80000 SET SESSION information_schema_stats_expiry = 0 */;
DROP PROCEDURE IF EXISTS migrate_imap_uid32;
DELIMITER //
CREATE PROCEDURE migrate_imap_uid32()
BEGIN
    DECLARE v_cursor BIGINT UNSIGNED;
    DECLARE v_mailboxes BIGINT UNSIGNED;
    DECLARE v_links BIGINT UNSIGNED;
    DECLARE v_legacy_max DECIMAL(20,0);
    DECLARE v_legacy_auto DECIMAL(20,0);
    DECLARE v_first_epoch DECIMAL(20,0);
    DECLARE EXIT HANDLER FOR SQLEXCEPTION
    BEGIN
        ROLLBACK;
        RESIGNAL;
    END;

    START TRANSACTION;
    SELECT next_uidvalidity INTO v_cursor FROM imap_uid_schema WHERE id = 1 AND ready = 0 FOR UPDATE;
    IF v_cursor IS NULL OR v_cursor NOT BETWEEN 1 AND 4294967296 OR @@SESSION.foreign_key_checks <> 1 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: invalid gate, cursor or foreign key settings';
    END IF;

    IF v_cursor = 1 THEN
        IF EXISTS (SELECT 1 FROM imap_mailbox_state) OR EXISTS (SELECT 1 FROM imap_mailbox_uid) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: unexpected UID data in an uninitialized schema';
        END IF;
        SELECT COUNT(*), COALESCE(MAX(id), 0) INTO v_mailboxes, v_legacy_max FROM mailboxes;
        SELECT AUTO_INCREMENT INTO v_legacy_auto FROM information_schema.TABLES
            WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'mailboxes';
        -- The old wire UIDVALIDITY was mailbox_id + 1000000000. AUTO_INCREMENT - 1
        -- includes deleted mailbox IDs (do not reset AUTO_INCREMENT before cutover).
        SET v_first_epoch = v_legacy_auto + 1000000000;
        IF v_legacy_auto IS NULL OR v_legacy_auto < 1 OR v_legacy_auto <= v_legacy_max
            OR v_first_epoch > 4294967295 OR v_first_epoch + v_mailboxes > 4294967296 THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: legacy UIDVALIDITY high-water unavailable or exhausted';
        END IF;
        IF EXISTS (SELECT 1 FROM mailboxes WHERE id <= 0) OR EXISTS (SELECT 1 FROM mail_mailbox WHERE id <= 0) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: invalid legacy primary key';
        END IF;
        IF EXISTS (SELECT 1 FROM mail_mailbox GROUP BY mailbox_id HAVING COUNT(*) >= 4294967295) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: too many links in a mailbox';
        END IF;

        INSERT INTO imap_mailbox_state (mailbox_id, uidvalidity, uidnext)
        SELECT b.id, v_first_epoch + ROW_NUMBER() OVER (ORDER BY b.id) - 1, COALESCE(n.link_count, 0) + 1
        FROM mailboxes AS b
        LEFT JOIN (SELECT mailbox_id, COUNT(*) AS link_count FROM mail_mailbox GROUP BY mailbox_id) AS n
          ON n.mailbox_id = b.id;

        -- Within each new epoch, assign UIDs by ascending membership ID, including deleted-flag links.
        INSERT INTO imap_mailbox_uid (mail_mailbox_id, mailbox_id, uid)
        SELECT id, mailbox_id, ROW_NUMBER() OVER (PARTITION BY mailbox_id ORDER BY id) FROM mail_mailbox;
        SET v_cursor = v_first_epoch + v_mailboxes;
    END IF;

    IF EXISTS (SELECT 1 FROM mailboxes AS b LEFT JOIN imap_mailbox_state AS s ON s.mailbox_id = b.id
               WHERE s.mailbox_id IS NULL)
        OR EXISTS (SELECT 1 FROM imap_mailbox_state AS s LEFT JOIN mailboxes AS b ON b.id = s.mailbox_id
                   WHERE b.id IS NULL OR s.uidvalidity = 0 OR s.uidvalidity >= v_cursor OR s.uidnext = 0) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: invalid mailbox state or UIDVALIDITY cursor';
    END IF;
    IF EXISTS (SELECT 1 FROM mail_mailbox AS l LEFT JOIN imap_mailbox_uid AS u ON u.mail_mailbox_id = l.id
               WHERE u.mail_mailbox_id IS NULL OR u.mailbox_id <> l.mailbox_id)
        OR EXISTS (SELECT 1 FROM imap_mailbox_uid AS u
                   LEFT JOIN mail_mailbox AS l ON l.id = u.mail_mailbox_id
                   LEFT JOIN imap_mailbox_state AS s ON s.mailbox_id = u.mailbox_id
                   WHERE l.id IS NULL OR s.mailbox_id IS NULL OR u.uid = 0 OR u.uid >= s.uidnext) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: incomplete or invalid UID map';
    END IF;

    SELECT COUNT(*) INTO v_mailboxes FROM imap_mailbox_state;
    SELECT COUNT(*) INTO v_links FROM imap_mailbox_uid;
    UPDATE imap_uid_schema SET ready = 1, next_uidvalidity = v_cursor WHERE id = 1 AND ready = 0;
    IF ROW_COUNT() <> 1 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'IMAP UID32 migration: ready gate was not published';
    END IF;
    COMMIT;
    SELECT DATABASE() AS schema_name, 'IMAP UID32 ready' AS migration_status,
           v_mailboxes AS mailbox_count, v_links AS link_count, v_cursor AS next_uidvalidity;
END //
DELIMITER ;
CALL migrate_imap_uid32();
DROP PROCEDURE migrate_imap_uid32;
DO RELEASE_LOCK(@imap_uid32_lock);
