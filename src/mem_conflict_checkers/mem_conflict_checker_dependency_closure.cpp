#include "mem_conflict_checker.h"
#include "mem_conflict_helpers.h"

#include <algorithm>
#include <map>
#include <unordered_set>
#include <utility>

namespace {

using mem_conflict::FlowIndex;
using mem_conflict::MemoryAccess;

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

}  // namespace

namespace mem_conflict {

// 按 rank 收集区间访问，按起点排序后维护终点索引扫描历史访问；
// 遇到重叠候选时沿依赖图检查两条流是否存在先后依赖。
bool CheckDependencyClosure(const std::vector<Flow>& flows,
                            std::vector<std::string>& details) {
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
                details.push_back(FormatConflictDetail(rank, current, *other, flows));
                return false;
            }
            if (current.write) writes.emplace(current.end, &current);
            else reads.emplace(current.end, &current);
        }
    }
    return true;
}

}  // namespace mem_conflict
