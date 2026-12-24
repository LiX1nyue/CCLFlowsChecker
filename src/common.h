#pragma once

#include <cstdint>
#include <map>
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

// 一段连续内存的语义（原子区间）
struct Segment {
    uint64_t uid = 0;    // 原子段唯一标识
    uint64_t start = 0;  // 段起点（字节）
    uint64_t size = 0;   // 段长度（字节）

    // 来源集合：直接保存来源原子段的 uid
    // 初始/纯搬运只有一个来源；多个来源即表示经历过 reduce 合并（默认 sum）
    std::set<uint64_t> sources;
};

using SemanticMemory = std::map<int, std::vector<Segment>>;

struct OpSpec {
    std::string op;
    std::string reduce_op;
    uint64_t data_size = 0;
    std::vector<int> rank_ids;
    std::string data_type;  // 由当前算子决定流的元素对齐要求
};
