-- Apply to the single writer database before enabling SMTP inbound spool replay.
-- Receipts survive mail expunge, account deletion, and mailbox/UIDVALIDITY changes.
-- Never tie their lifetime to live mail, recipient, or mailbox rows.
CREATE TABLE IF NOT EXISTS smtp_inbound_spool_receipts (
    journal_uuid CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    sequence BIGINT UNSIGNED NOT NULL,
    mail_id BIGINT UNSIGNED NOT NULL,
    record_digest CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    outcome SMALLINT UNSIGNED NOT NULL COMMENT '1=committed, 2=business deduplication',
    created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    PRIMARY KEY (journal_uuid, sequence),
    CHECK (sequence > 0 AND mail_id > 0 AND outcome IN (1, 2))
) ENGINE=InnoDB;
