-- 迁移：系统默认"发件箱"文件夹改名为"已发送"
-- 背景：webmail 按 box_type=2 显示与写副本（无名字依赖），但 MailMaster 等
-- 客户端按"已发送"惯例名 SELECT，导致发件夹同步失败。box_type 仍是权威判据。
-- 执行：mysql mail < config/sql/migration_rename_sent_mailbox.sql
-- 与 create_tables.sql / create_tables_mail2.sql 的新建逻辑保持一致。

-- 1) 存量系统文件夹改名（仅动 box_type=2 的系统箱；用户自建同名"发件箱"不受影响）
UPDATE mailboxes
SET name = '已发送'
WHERE box_type = 2 AND is_system = 1 AND name = '发件箱';

-- 2) 重建存储过程（老库过程体仍插入'发件箱'；触发器调用过程名，换体即可。
--    MySQL 不支持 ALTER PROCEDURE，DROP + CREATE 原子性足够：期间新注册用户
--    极少概率落空，register-service 有手动补建兜底。）
DROP PROCEDURE IF EXISTS create_default_mailboxes;
DELIMITER //
CREATE PROCEDURE create_default_mailboxes(IN p_user_id BIGINT)
BEGIN
    INSERT INTO mailboxes (user_id, name, is_system, box_type)
    VALUES (p_user_id, '收件箱', TRUE, 1);
    INSERT INTO mailboxes (user_id, name, is_system, box_type)
    VALUES (p_user_id, '已发送', TRUE, 2);
    INSERT INTO mailboxes (user_id, name, is_system, box_type)
    VALUES (p_user_id, '垃圾箱', TRUE, 3);
    INSERT INTO mailboxes (user_id, name, is_system, box_type)
    VALUES (p_user_id, '已删除', TRUE, 4);
    INSERT INTO mailboxes (user_id, name, is_system, box_type)
    VALUES (p_user_id, '草稿箱', TRUE, 5);
END //
DELIMITER ;

-- 3) 校验：应返回 0
SELECT COUNT(*) AS remaining_old_name
FROM mailboxes
WHERE box_type = 2 AND is_system = 1 AND name = '发件箱';
