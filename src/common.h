#pragma once

#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

// 一条流（flows CSV 的一行）的全部信息。
struct Flow {
    std::string flow_id;
    std::string task_type;

    int src_rank = -1;
    int dst_rank = -1;
    uint64_t src_offset = 0;
    uint64_t dst_offset = 0;
    uint64_t datasize = 0;

    // 依赖与后继 flow_id（CSV 中以 ';' 分隔）
    std::vector<std::string> deps;
    std::vector<std::string> children;

    // 紧凑格式可选追加的两列全局 rank，缺省为 -1
    int src_global_rank = -1;
    int dst_global_rank = -1;
};

// 来源集合哈希：加法哈希保留汇总信息，异或哈希保留集合信息，计数记录元素个数。
struct SegmentHash {
    uint64_t sum_hash = 0;
    uint64_t xor_hash = 0;
    uint64_t count = 0;
};

inline bool operator==(const SegmentHash& lhs, const SegmentHash& rhs) {
    return lhs.sum_hash == rhs.sum_hash && lhs.xor_hash == rhs.xor_hash &&
           lhs.count == rhs.count;
}

// 进程级随机种子：优先取 random_device，不可用时回退到固定种子。
inline uint64_t HashSeed() {
    static const uint64_t seed = []() -> uint64_t {
        try {
            std::random_device device;
            return (static_cast<uint64_t>(device()) << 32) ^ device();
        } catch (...) {
            return 50066427;
        }
    }();
    return seed;
}

// 根据原子段 uid 和域标签生成确定的 64 位初始哈希值（mt19937_64）。
inline uint64_t InitialSegmentHash(uint64_t uid, uint64_t domain_tag) {
    const uint64_t seed = HashSeed();
    std::seed_seq seq{
        static_cast<uint32_t>(seed),
        static_cast<uint32_t>(seed >> 32),
        static_cast<uint32_t>(uid),
        static_cast<uint32_t>(uid >> 32),
        static_cast<uint32_t>(domain_tag),
        static_cast<uint32_t>(domain_tag >> 32),
    };
    std::mt19937_64 generator(seq);
    return generator();
}

inline SegmentHash MakeInitialSegmentHash(uint64_t uid) {
    // 使用不同域标签为加法哈希和异或哈希生成相互独立的初值。
    constexpr uint64_t kSumDomain = 0x243f6a8885a308d3ULL;
    constexpr uint64_t kXorDomain = 0x13198a2e03707344ULL;
    return {InitialSegmentHash(uid, kSumDomain), InitialSegmentHash(uid, kXorDomain), 1};
}

inline void CombineSegmentHash(SegmentHash& dst, const SegmentHash& src) {
    dst.sum_hash += src.sum_hash;
    dst.xor_hash ^= src.xor_hash;
    dst.count += src.count;
}

// 一段连续内存的语义（原子区间）
struct Segment {
    uint64_t uid = 0;    // 原子段唯一标识
    uint64_t start = 0;  // 段起点（字节）
    uint64_t size = 0;   // 段长度（字节）

    // 来源语义哈希：初始为自身输入的哈希；REDUCE 时分别做加法和异或合并。
    SegmentHash hash;
    // 该段作为原始输入时的固定哈希，供输出契约计算期望值时复用，
    // 避免对同一 uid 反复构造 mt19937_64。
    SegmentHash initial_hash;
};

using SemanticMemory = std::map<int, std::vector<Segment>>;

struct OpSpec {
    std::string op;
    std::string reduce_op;
    uint64_t data_size = 0;
    std::vector<int> rank_ids;
    std::string data_type;  // 由当前算子决定流的元素对齐要求

    // 逻辑缓冲区配置（不来自 input.json）：
    //   数据区 [0, data_size)，空洞 [data_size, data_size + 1)，
    //   缓冲区 [buffer_base, buffer_base + buffer_size)，buffer_base = data_size + 1。
    bool buffer_enabled = false;
    uint64_t buffer_base = 0;
    uint64_t buffer_size = 0;
};
