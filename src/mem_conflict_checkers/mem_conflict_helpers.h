#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../common.h"

namespace mem_conflict {

using FlowIndex = std::unordered_map<std::string_view, size_t>;

FlowIndex IndexFlows(const std::vector<Flow>& flows);

struct MemoryAccess {
    uint64_t begin;
    uint64_t end;
    size_t flow;
    bool write;
};

using RankAccesses = std::map<int, std::vector<MemoryAccess>>;

// 每个 rank 有独立的逻辑内存，相同偏移在不同 rank 上不冲突。
// TRANS_MEM 和 REDUCE 均登记源 READ、目标 WRITE。
RankAccesses CollectRankAccesses(const std::vector<Flow>& flows);

// 统一格式化内存冲突诊断文本，保证不同检查策略输出格式一致。
std::string FormatConflictDetail(int rank, const MemoryAccess& current,
                                 const MemoryAccess& other,
                                 const std::vector<Flow>& flows);

}  // namespace mem_conflict
