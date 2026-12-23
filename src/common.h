#pragma once

#include <cstdint>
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
