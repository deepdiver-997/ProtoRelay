#pragma once
#include <cstdint>
#include <chrono>
#include <mutex>
#include <atomic>

namespace mail_system {
namespace algorithm {

/**
 * @brief 雪花算法ID生成器
 *
 * 结构：时间戳(41位) + 机器ID(10位) + 序列号(12位)
 * - 时间戳：从自定义epoch开始的毫秒数
 * - 机器ID：10位可支持1024台机器
 * - 序列号：12位每毫秒可生成4096个ID
 */
class SnowflakeGenerator {
    static constexpr int64_t NODE_PART_BITS = 5L;

public:
    /**
     * @brief 构造函数
     * @param worker_id 机器ID/工作ID (0-31)
     * @param datacenter_id 数据中心ID (0-31)
     */
    explicit SnowflakeGenerator(uint16_t worker_id = 0, uint16_t datacenter_id = 0);

    /**
     * @brief 生成下一个雪花ID
     * @return 64位雪花ID
     */
    int64_t next_id();

    /**
     * @brief 获取当前生成的ID数量
     */
    uint64_t get_generated_count() const { return m_generated_count; }
    uint16_t worker_id() const { return m_worker_id; }
    uint16_t datacenter_id() const { return m_datacenter_id; }

    static constexpr uint16_t MAX_ID = (1L << NODE_PART_BITS) - 1;

private:
    // 常量定义
    static constexpr int64_t TWEPOCH = 1288834974657L; // 起始时间戳
    static constexpr int64_t SEQUENCE_BITS = 12L;

    static constexpr int64_t WORKER_ID_SHIFT = SEQUENCE_BITS;
    static constexpr int64_t DATACENTER_ID_SHIFT = WORKER_ID_SHIFT + NODE_PART_BITS;
    static constexpr int64_t TIMESTAMP_LEFT_SHIFT = DATACENTER_ID_SHIFT + NODE_PART_BITS;
    static constexpr int64_t SEQUENCE_MASK = (1L << SEQUENCE_BITS) - 1;

    // 成员变量
    std::mutex m_mutex;
    int64_t m_last_timestamp = -1;
    int64_t m_sequence = 0;
    const uint16_t m_worker_id;
    const uint16_t m_datacenter_id;
    std::atomic<uint64_t> m_generated_count{0};

    /**
     * @brief 获取当前毫秒时间戳
     */
    int64_t current_millis() const;

    /**
     * @brief 等待下一毫秒
     */
    int64_t til_next_millis(int64_t last_timestamp) const;
};

// Set the process identity before starting workers. Repeating the same identity
// returns the same generator; a different identity is rejected for this process.
SnowflakeGenerator& initialize_snowflake_generator(int64_t worker_id, int64_t datacenter_id);

// Use the configured generator, or pin the legacy (0, 0) identity on first use.
SnowflakeGenerator& get_snowflake_generator();
// Compatibility for callers that pass an identity explicitly; never ignores a conflict.
SnowflakeGenerator& get_snowflake_generator(int64_t worker_id, int64_t datacenter_id = 0);

} // namespace algorithm
} // namespace mail_system