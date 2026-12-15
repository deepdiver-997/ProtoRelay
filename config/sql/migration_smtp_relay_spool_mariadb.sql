-- MariaDB trusted relay only. Apply to the selected writer schema along with
-- migration_smtp_inbound_spool_receipts.sql and the standard InnoDB mails,
-- mail_recipients, attachments and mail_outbox tables. No IMAP tables required.
--
-- Intentionally empty after migration. The operator must explicitly provision
-- (id=1, writer_uuid=<32 lowercase hexadecimal characters>) in this schema. Use an independent UUID
-- for each writer generation; do not reuse a copied marker on a different or
-- restored writer. Changing the marker fences the existing spool deployment.
CREATE TABLE IF NOT EXISTS smtp_relay_spool_writer_identity (
    id TINYINT UNSIGNED NOT NULL,
    writer_uuid CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    PRIMARY KEY (id),
    CONSTRAINT ck_smtp_relay_spool_writer_singleton CHECK (id = 1)
) ENGINE=InnoDB;
