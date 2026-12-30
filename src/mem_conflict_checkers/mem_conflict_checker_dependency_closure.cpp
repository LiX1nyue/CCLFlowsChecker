#include "mem_conflict_checker.h"

#include <algorithm>
#include <map>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace {

bool IsDataFlow(const Flow& flow) {
    return flow.task_type == "TRANS_MEM" || flow.task_type == "REDUCE";
}

using FlowIndex = std::unordered_map<std::string_view, size_t>;

FlowIndex IndexFlows(const std::vector<Flow>& flows) {
    FlowIndex index;
    for (size_t i = 0; i < flows.size(); ++i) index.emplace(flows[i].flow_id, i);
    return index;
}

struct MemoryAccess {
    uint64_t begin;
    uint64_t end;
    size_t flow;
    bool write;
};

// 从起点只沿一个方向查找。分别搜索祖先和后代，不会把有共同前驱的兄弟节点误判为有序。
void CollectRelatedFlows(size_t origin, bool predecessors, const std::vector<Flow>& flows,
                         const FlowIndex& index, std::unordered_set<size_t>& ordered) {
    std::vector<size_t> pending{origin};
    while (!pending.empty()) {
        const size_t current = pending.back();
        pending.pop_back();
        const auto& edges = predecessors ? flows[current].deps : flows[current].children;
        for (const auto& id : edges) {
            const size_t next = index.at(id);
            if (ordered.insert(next).second) pending.push_back(next);
        }
    }
}

using RankAccesses = std::map<int, std::vector<MemoryAccess>>;

RankAccesses CollectRankAccesses(const std::vector<Flow>& flows) {
    // 1. 收集访问。每个 rank 有独立的逻辑内存，相同偏移在不同 rank 上不冲突。
    // TRANS_MEM 和 REDUCE 均登记源 READ、目标 WRITE。归约会修改目标，因此即使两条流
    // 都执行 sum，也要检查目标写写冲突。阶段 3 已确认长度非零且区间终点不会溢出。
    RankAccesses by_rank;
    for (size_t i = 0; i < flows.size(); ++i) {
        const Flow& flow = flows[i];
        if (!IsDataFlow(flow)) continue;
        by_rank[flow.src_rank].push_back({flow.src_offset, flow.src_offset + flow.datasize, i, false});
        by_rank[flow.dst_rank].push_back({flow.dst_offset, flow.dst_offset + flow.datasize, i, true});
    }
    return by_rank;
}

using AccessesByEnd = std::multimap<uint64_t, const MemoryAccess*>;

// 历史访问的起点都不晚于 current；按终点找到第一条 end > current.begin 的访问，
// 从它开始的每条都与 current 重叠。end 相等时只是首尾相接，不会进入候选。
const MemoryAccess* FindUnorderedOverlap(const AccessesByEnd& history, const MemoryAccess& current,
                                         const std::vector<Flow>& flows, const FlowIndex& index,
                                         std::unordered_set<size_t>& ordered) {
    for (auto it = history.upper_bound(current.begin); it != history.end(); ++it) {
        const MemoryAccess& other = *it->second;
        if (other.flow == current.flow) continue;

        // 首次遇到其他流才遍历依赖图。同一次访问的读、写候选共用搜索结果。
        if (ordered.empty()) {
            ordered.insert(current.flow);
            CollectRelatedFlows(current.flow, true, flows, index, ordered);   // 全部前驱
            CollectRelatedFlows(current.flow, false, flows, index, ordered);  // 全部后继
        }
        if (!ordered.count(other.flow)) return &other;
    }
    return nullptr;
}

// 当前实现：按 rank 收集区间访问，按起点排序后维护终点索引扫描历史访问；
// 遇到重叠候选时沿依赖图检查两条流是否存在先后依赖。
class DependencyClosureMemConflictChecker final : public MemConflictChecker {
public:
    bool Check(const std::vector<Flow>& flows,
               std::vector<std::string>& details) const override {
        auto by_rank = CollectRankAccesses(flows);
        // 控制流没有读写区间，但索引必须覆盖全部流，否则 A → WAIT → B 会丢失先后关系。
        const FlowIndex index = IndexFlows(flows);
        for (auto& [rank, accesses] : by_rank) {
            std::stable_sort(accesses.begin(), accesses.end(), [](const MemoryAccess& a, const MemoryAccess& b) {
                return a.begin < b.begin;
            });
            AccessesByEnd reads, writes;
            for (const MemoryAccess& current : accesses) {
                // 读只可能与之前的写冲突；写既可能与之前的写冲突，也可能与之前的读冲突。
                std::unordered_set<size_t> ordered;
                const MemoryAccess* other = FindUnorderedOverlap(writes, current, flows, index, ordered);
                if (!other && current.write) other = FindUnorderedOverlap(reads, current, flows, index, ordered);
                if (other) {
                    std::ostringstream error;
                    error << "E_MEM_CONFLICT rank=" << rank << " interval=[" << current.begin << ','
                          << std::min(current.end, other->end) << ") flow_id=" << flows[other->flow].flow_id
                          << " access=" << (other->write ? "WRITE" : "READ")
                          << " flow_id=" << flows[current.flow].flow_id
                          << " access=" << (current.write ? "WRITE" : "READ");
                    details.push_back(error.str());
                    return false;
                }
                if (current.write) writes.emplace(current.end, &current);
                else reads.emplace(current.end, &current);
            }
        }
        return true;
    }
};

[[maybe_unused]] const MemConflictCheckerRegistrar kRegister(
    {"default", "dependency_closure"},
    [] { return std::make_unique<DependencyClosureMemConflictChecker>(); });

}  // namespace
