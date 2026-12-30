#include "mem_conflict_checker.h"
#include "mem_conflict_helpers.h"

#include <algorithm>
#include <bitset>
#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace mem_conflict {

namespace {

// 每次只计算一个源点分块到所有节点的可达性，将可达矩阵从 O(n^2) 位
// 降为 O(n * kReachBlockBits) 位。分块之间独立计算，时间仍为
// O(m * n / word_bits)。
constexpr size_t kReachBlockBits = 1024;

using BlockBits = std::bitset<kReachBlockBits>;

struct AccessRef {
    size_t rank_index;
    size_t access_pos;
};

// 单个 rank 上按起点排序的访问数组，配合线段树枚举与查询区间重叠的访问。
struct RankAccessIndex {
    int rank = 0;
    std::vector<MemoryAccess> accesses;
    size_t tree_base = 1;
    std::vector<uint64_t> max_end;

    void BuildTree() {
        tree_base = 1;
        while (tree_base < accesses.size()) tree_base <<= 1;
        max_end.assign(tree_base * 2, 0);
        for (size_t i = 0; i < accesses.size(); ++i) {
            max_end[tree_base + i] = accesses[i].end;
        }
        for (size_t node = tree_base; node > 1;) {
            --node;
            max_end[node] = std::max(max_end[node * 2], max_end[node * 2 + 1]);
        }
    }

    template <typename Fn>
    void CollectOverlaps(size_t node, size_t left, size_t right, size_t hi,
                         uint64_t min_end, Fn& fn) const {
        if (left >= hi || max_end[node] <= min_end) return;
        if (right - left == 1) {
            fn(left, accesses[left]);
            return;
        }
        const size_t mid = left + (right - left) / 2;
        CollectOverlaps(node * 2, left, mid, hi, min_end, fn);
        if (mid < hi) {
            CollectOverlaps(node * 2 + 1, mid, right, hi, min_end, fn);
        }
    }

    template <typename Fn>
    void ForEachOverlap(const MemoryAccess& query, Fn fn) const {
        if (accesses.empty()) return;
        const auto it = std::lower_bound(
            accesses.begin(), accesses.end(), query.end,
            [](const MemoryAccess& access, uint64_t end) {
                return access.begin < end;
            });
        const size_t hi = static_cast<size_t>(it - accesses.begin());
        if (hi == 0) return;
        CollectOverlaps(1, 0, tree_base, hi, query.begin, fn);
    }
};

struct ConflictCandidate {
    bool found = false;
    // 与依赖闭包策略保持相同的扫描顺序：
    // (rank, current 在排序后访问数组中的位置, 写历史/读历史, other.end, other 位置)。
    std::tuple<int, size_t, int, uint64_t, size_t> order_key;
    int rank = 0;
    MemoryAccess current{};
    MemoryAccess other{};
};

}  // namespace

// 用分块 bitset 计算 DAG 传递闭包并检查内存冲突。
// 对任意两个流 u、v，若 topo[u] < topo[v]，则 v 不可能可达 u；
// 因此只需检查较早拓扑序的流能否到达较晚拓扑序的流。
bool CheckBitsetClosure(const std::vector<Flow>& flows,
                        std::vector<std::string>& details) {
    const size_t flow_count = flows.size();
    if (flow_count == 0) return true;

    const auto index = IndexFlows(flows);
    std::vector<std::vector<size_t>> children(flow_count);
    std::vector<size_t> indegrees(flow_count, 0);
    for (size_t i = 0; i < flow_count; ++i) {
        children[i].reserve(flows[i].children.size());
        for (const auto& child : flows[i].children) {
            const size_t successor = index.at(child);
            children[i].push_back(successor);
            ++indegrees[successor];
        }
    }

    // 拓扑排序：CheckTaskGraph 已保证流程无环；按拓扑序正向传播可达源点。
    std::vector<size_t> order;
    order.reserve(flow_count);
    for (size_t i = 0; i < flow_count; ++i) {
        if (indegrees[i] == 0) order.push_back(i);
    }
    for (size_t pos = 0; pos < order.size(); ++pos) {
        for (size_t child : children[order[pos]]) {
            if (--indegrees[child] == 0) order.push_back(child);
        }
    }
    if (order.size() != flow_count) {
        details.push_back("E_MEM_CONFLICT_CHECKER_INPUT_CYCLE");
        return false;
    }

    std::vector<size_t> topo_pos(flow_count);
    for (size_t pos = 0; pos < flow_count; ++pos) topo_pos[order[pos]] = pos;

    auto by_rank = CollectRankAccesses(flows);
    std::vector<RankAccessIndex> ranks;
    ranks.reserve(by_rank.size());
    for (auto& [rank, accesses] : by_rank) {
        RankAccessIndex rank_index;
        rank_index.rank = rank;
        rank_index.accesses = std::move(accesses);
        std::stable_sort(rank_index.accesses.begin(), rank_index.accesses.end(),
                         [](const MemoryAccess& a, const MemoryAccess& b) {
                             return a.begin < b.begin;
                         });
        rank_index.BuildTree();
        ranks.push_back(std::move(rank_index));
    }

    std::vector<std::vector<AccessRef>> flow_accesses(flow_count);
    for (size_t r = 0; r < ranks.size(); ++r) {
        const auto& accesses = ranks[r].accesses;
        for (size_t pos = 0; pos < accesses.size(); ++pos) {
            flow_accesses[accesses[pos].flow].push_back({r, pos});
        }
    }

    ConflictCandidate best;
    std::vector<BlockBits> incoming(flow_count);
    for (size_t block_begin = 0; block_begin < flow_count;
         block_begin += kReachBlockBits) {
        const size_t block_end = std::min(flow_count, block_begin + kReachBlockBits);

        // 只重置本块及之后拓扑序的节点，之前的节点不会被本块源点到达。
        for (size_t pos = block_begin; pos < flow_count; ++pos) {
            incoming[order[pos]].reset();
        }
        for (size_t pos = block_begin; pos < block_end; ++pos) {
            incoming[order[pos]].set(pos - block_begin);
        }

        // incoming[v] 的第 i 位表示 order[block_begin + i] 可达 v。
        for (size_t pos = block_begin; pos < flow_count; ++pos) {
            const size_t u = order[pos];
            const BlockBits& row_u = incoming[u];
            if (row_u.none()) continue;
            for (size_t v : children[u]) incoming[v] |= row_u;
        }

        // 枚举以本块节点为较早拓扑序端点的重叠访问对。
        for (size_t pos = block_begin; pos < block_end; ++pos) {
            const size_t early_flow = order[pos];
            const size_t bit = pos - block_begin;
            for (const AccessRef& ref : flow_accesses[early_flow]) {
                const RankAccessIndex& rank_index = ranks[ref.rank_index];
                const MemoryAccess& early_access =
                    rank_index.accesses[ref.access_pos];
                rank_index.ForEachOverlap(
                    early_access,
                    [&](size_t other_access_pos, const MemoryAccess& late_access) {
                        if (late_access.flow == early_flow) return;
                        if (topo_pos[late_access.flow] <= pos) return;
                        if (!early_access.write && !late_access.write) return;

                        // 较早拓扑序的流可达较晚拓扑序的流即有序。
                        if (incoming[late_access.flow].test(bit)) return;

                        const bool early_is_current =
                            ref.access_pos > other_access_pos;
                        const MemoryAccess& current =
                            early_is_current ? early_access : late_access;
                        const MemoryAccess& other =
                            early_is_current ? late_access : early_access;
                        const size_t current_pos =
                            early_is_current ? ref.access_pos : other_access_pos;
                        const size_t other_pos =
                            early_is_current ? other_access_pos : ref.access_pos;
                        const int history_priority = other.write ? 0 : 1;
                        const auto key = std::make_tuple(
                            rank_index.rank, current_pos, history_priority,
                            other.end, other_pos);
                        if (!best.found || key < best.order_key) {
                            best.found = true;
                            best.order_key = key;
                            best.rank = rank_index.rank;
                            best.current = current;
                            best.other = other;
                        }
                    });
            }
        }
    }

    if (best.found) {
        details.push_back(
            FormatConflictDetail(best.rank, best.current, best.other, flows));
        return false;
    }
    return true;
}

}  // namespace mem_conflict
