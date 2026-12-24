#include "checker.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace {

using Memory = std::map<int, std::vector<Segment>>;

bool IsDataFlow(const Flow& flow) {
    return flow.task_type == "TRANS_MEM" || flow.task_type == "REDUCE";
}

bool IsControlFlow(const Flow& flow) {
    return flow.task_type == "RECORD" || flow.task_type == "WAIT" ||
           flow.task_type == "SYNC_STREAM";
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

// 检查流的一端（源或目标）。解析后的 -1 表示未填写；只有控制面任务
// 可以省略 rank，且此时对应的 global rank 也必须省略。
// 九列格式没有 global rank；十一列格式若填写了它，当前按相同编号比较。
bool ValidCsvRank(int rank, int global_rank, bool optional) {
    if (rank == -1) return optional && global_rank == -1;
    return rank >= 0 && (global_rank == -1 || global_rank == rank);
}

// 语义检查第一步：根据数据面流的偏移端点划分内存原子段。
// 返回每个 rank 的原子区间数组，并初始化各自输入的来源语义。
Memory BuildMemorySegments(const std::vector<Flow>& flows,
                           const std::vector<uint64_t>& expected_boundaries = {},
                           const std::vector<int>& expected_ranks = {}) {
    Memory memory;
    std::vector<uint64_t> boundaries = {0};
    boundaries.insert(boundaries.end(), expected_boundaries.begin(), expected_boundaries.end());

    // 1. 收集参与数据搬运/归约的 rank，以及每条流的源/目标起止偏移
    for (const Flow& flow : flows) {
        if (!IsDataFlow(flow)) continue;

        memory.try_emplace(flow.src_rank);
        memory.try_emplace(flow.dst_rank);

        boundaries.push_back(flow.src_offset);
        boundaries.push_back(flow.src_offset + flow.datasize);
        boundaries.push_back(flow.dst_offset);
        boundaries.push_back(flow.dst_offset + flow.datasize);
    }
    for (int rank : expected_ranks) memory.try_emplace(rank);

    // 2. 边界去重排序，得到所有 rank 共用的原子区间划分
    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());

    // 3. 为每个 rank 的每个原子区间创建 Segment，分配全局 uid 并初始化来源
    uint64_t next_uid = 0;
    for (auto& [rank, segments] : memory) {
        segments.resize(boundaries.size() - 1);
        for (size_t i = 0; i < segments.size(); ++i) {
            Segment& segment = segments[i];
            segment.uid = next_uid++;
            segment.start = boundaries[i];
            segment.size = boundaries[i + 1] - boundaries[i];
            // 初始状态下，每段数据都来自自身（即本 rank 的输入）
            segment.sources.insert(segment.uid);
        }
    }
    return memory;
}

void MergeSources(std::set<uint64_t>& dst, const std::set<uint64_t>& src) {
    // 少量新增来源直接插入，避免扫描较大的目标集合。
    if (src.size() < dst.size()) {
        dst.insert(src.begin(), src.end());
        return;
    }

    // 否则按 uid 归并，直接在已定位的位置插入缺失来源。
    auto pos = dst.begin();
    for (uint64_t uid : src) {
        while (pos != dst.end() && *pos < uid) ++pos;
        if (pos == dst.end() || *pos != uid) dst.insert(pos, uid);
    }
}

// 流的起止偏移都已参与划分，可直接按段起点二分定位。
auto FindSegment(std::vector<Segment>& segments, uint64_t offset) {
    return std::lower_bound(segments.begin(), segments.end(), offset,
                            [](const Segment& segment, uint64_t value) {
                                return segment.start < value;
                            });
}

const Segment& SegmentAt(const std::vector<Segment>& segments, uint64_t offset) {
    // 期望来源偏移可能落在原子段内部（例如 ReduceScatter 的
    // 输出偏移映射到 rank 输入的 i*c+x），因此要找包含 offset 的段，
    // 而不是只找 start 恰好等于 offset 的段。
    auto segment = std::upper_bound(
        segments.begin(), segments.end(), offset,
        [](uint64_t value, const Segment& item) { return value < item.start; });
    --segment;
    return *segment;
}

void ExecuteDataFlow(const Flow& flow, Memory& memory) {
    const bool same_rank = flow.src_rank == flow.dst_rank;
    // 完全相同的区间自拷贝或自归约都不会改变来源集合。
    if (same_rank && flow.src_offset == flow.dst_offset) return;

    auto& src_segments = memory[flow.src_rank];
    auto src = FindSegment(src_segments, flow.src_offset);
    auto dst = FindSegment(memory[flow.dst_rank], flow.dst_offset);

    // 只有同 rank 的读写区间重叠时，才需要保存源快照。
    std::vector<Segment> snapshot;
    if (same_rank && flow.src_offset < flow.dst_offset + flow.datasize &&
        flow.dst_offset < flow.src_offset + flow.datasize) {
        snapshot.assign(src, FindSegment(src_segments, flow.src_offset + flow.datasize));
        src = snapshot.begin();
    }

    // 按流内相对偏移同步扫描两侧，谁先到段尾就推进谁。
    const bool overwrite = flow.task_type == "TRANS_MEM";
    uint64_t pos = 0;
    while (pos < flow.datasize) {
        // 一个目标段可能对应多个源段，覆盖写仅在首次进入目标段时替换来源。
        if (overwrite && dst->start == flow.dst_offset + pos) {
            dst->sources = src->sources;
        } else {
            MergeSources(dst->sources, src->sources);
        }

        const uint64_t src_end = src->start + src->size - flow.src_offset;
        const uint64_t dst_end = dst->start + dst->size - flow.dst_offset;
        pos = std::min(src_end, dst_end);
        if (pos == src_end) ++src;
        if (pos == dst_end) ++dst;
    }
}

std::string FormatSources(const std::set<uint64_t>& sources,
                          const std::map<uint64_t, std::pair<int, uint64_t>>& origins) {
    std::ostringstream text;
    text << '{';
    bool first = true;
    for (uint64_t uid : sources) {
        if (!first) text << ',';
        const auto& [rank, offset] = origins.at(uid);
        text << rank << '@' << offset;
        first = false;
    }
    text << '}';
    return text.str();
}

}  // namespace

bool CheckInputAndCsv(const std::vector<Flow>& flows) {
    // ID 和边只在本次检查中使用。flows 在遍历期间不变，string_view 可直接
    // 引用记录中的字符串，无需为同一个 ID 在每条依赖边上再复制一份。
    std::set<std::string_view> ids;
    using Edge = std::pair<std::string_view, std::string_view>;
    std::set<Edge> edges_from_deps;
    std::set<Edge> edges_from_children;

    for (const Flow& flow : flows) {
        // 依赖以完整 flow_id 标识端点（包括拆片后缀）；重复 ID 会让引用产生歧义。
        if (flow.flow_id.empty() || !ids.insert(flow.flow_id).second) return false;

        // 控制面任务也可以作为依赖的端点，但不搬运数据，因此可省略 rank。
        // 未展开的批量任务与未知类型不能直接交给后续模拟，否则会被跳过。
        if (!IsDataFlow(flow) && !IsControlFlow(flow)) return false;
        if (!ValidCsvRank(flow.src_rank, flow.src_global_rank, IsControlFlow(flow)) ||
            !ValidCsvRank(flow.dst_rank, flow.dst_global_rank, IsControlFlow(flow))) return false;

        // 例如 A → B：B 行的 deps 中写 A，A 行的 children 中写 B。
        // 两处都存成 (A, B)，但分别收集，以便最后核对两端的声明。
        // 遇到自引用直接失败；同一列重复声明同一条边时，emplace 的 second 为 false。
        for (const auto& dep : flow.deps) {
            if (dep == flow.flow_id || !edges_from_deps.emplace(dep, flow.flow_id).second) {
                return false;
            }
        }
        for (const auto& child : flow.children) {
            if (child == flow.flow_id || !edges_from_children.emplace(flow.flow_id, child).second) {
                return false;
            }
        }
    }
    // 等所有行都读过再比较，所以 A、B 在 CSV 中的先后顺序不影响结果。
    // 若 A 声明了后继 B，而 B 不存在或未声明前驱 A，(A, B) 就只会出现在
    // children 边集中；反向漏填同理。集合相等即可同时验证引用存在且双向一致。
    return edges_from_deps == edges_from_children;
}

bool CheckTaskGraph(const std::vector<Flow>& flows) {
    // CheckInputAndCsv 已检查 ID 唯一、依赖引用存在且 deps/children 双向一致。
    // deps 的长度就是初始入度，children 已经是后继表，无需再复制依赖边。
    const FlowIndex flow_indices = IndexFlows(flows);
    std::vector<size_t> indegrees(flows.size());
    std::vector<size_t> ready;
    for (size_t i = 0; i < flows.size(); ++i) {
        indegrees[i] = flows[i].deps.size();
        if (indegrees[i] == 0) ready.push_back(i);
    }

    // Kahn 拓扑排序：没有未处理前驱的节点可以先执行。
    // 移除该节点后，它的每个后继都少一个未处理前驱；若入度归零，便可继续处理。
    for (size_t next = 0; next < ready.size(); ++next) {
        for (const auto& child : flows[ready[next]].children) {
            const size_t successor = flow_indices.at(child);
            --indegrees[successor];
            if (indegrees[successor] == 0) ready.push_back(successor);
        }
    }

    // 有环时，环上的节点始终至少有一个未处理前驱，无法进入 ready 队列。
    return ready.size() == flows.size();
}

bool CheckSingleFlow(const std::vector<Flow>& flows, const OpSpec& op,
                     std::vector<std::string>& details) {
    // CSV 中的偏移和长度以字节为单位。元素宽度与 PureCCL 的 GetElementSize 一致。
    static const std::map<std::string_view, uint64_t> element_sizes = {
        {"int8", 1}, {"uint8", 1}, {"fp8e4m3", 1}, {"fp8e5m2", 1}, {"fp8e8m0", 1}, {"hif8", 1},
        {"int16", 2}, {"uint16", 2}, {"fp16", 2}, {"bf16", 2}, {"bfloat16", 2},
        {"int32", 4}, {"uint32", 4}, {"fp32", 4}, {"float", 4},
        {"int64", 8}, {"uint64", 8}, {"fp64", 8}, {"double", 8},
    };
    const auto type = element_sizes.find(op.data_type);
    if (type == element_sizes.end()) {
        details.push_back("E_INPUT_JSON op=" + op.op + " data_type=" + op.data_type);
        return false;
    }
    const uint64_t elem_size = type->second;

    // reduce_op 是算子属性。只有归约算子或实际含 REDUCE 的任务图需要它。
    if (op.reduce_op != "sum" && op.reduce_op != "prod" &&
        op.reduce_op != "min" && op.reduce_op != "max") {
        const bool reduction = op.op == "reduce" || op.op == "allreduce" ||
                               op.op == "reducescatter" || op.op == "reduce_scatter";
        const auto is_reduce = [](const Flow& flow) { return flow.task_type == "REDUCE"; };
        if (reduction || std::any_of(flows.begin(), flows.end(), is_reduce)) {
            details.push_back("E_INPUT_JSON op=" + op.op + " reduce_op=" + op.reduce_op);
            return false;
        }
    }

    const std::set<int> ranks(op.rank_ids.begin(), op.rank_ids.end());
    for (const Flow& flow : flows) {
        if (!IsDataFlow(flow)) continue;
        if (!ranks.count(flow.src_rank) || !ranks.count(flow.dst_rank)) {
            details.push_back("E_RANK_INVALID flow_id=" + flow.flow_id + " src_rank=" +
                              std::to_string(flow.src_rank) + " dst_rank=" + std::to_string(flow.dst_rank));
            return false;
        }

        // 先验证长度，再用减法比较最大合法起点，避免 offset + datasize 回绕。
        if (flow.datasize == 0 || flow.datasize > op.data_size ||
            flow.src_offset > op.data_size - flow.datasize ||
            flow.dst_offset > op.data_size - flow.datasize) {
            details.push_back("E_RANGE flow_id=" + flow.flow_id);
            return false;
        }
        if (flow.src_offset % elem_size || flow.dst_offset % elem_size || flow.datasize % elem_size) {
            details.push_back("E_ALIGNMENT flow_id=" + flow.flow_id + " data_type=" + op.data_type);
            return false;
        }

        // 不同 rank 的地址空间独立。同 rank 的半开区间首尾相接不算重叠。
        if (flow.src_rank != flow.dst_rank) continue;
        if (flow.src_offset == flow.dst_offset) {
            details.push_back("WARN in-place flow_id=" + flow.flow_id);
        } else if (flow.src_offset < flow.dst_offset + flow.datasize &&
                   flow.dst_offset < flow.src_offset + flow.datasize) {
            details.push_back("E_FLOW_OVERLAP flow_id=" + flow.flow_id);
            return false;
        }
    }
    return true;
}

namespace {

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

}  // namespace

bool CheckMemConflict(const std::vector<Flow>& flows, std::vector<std::string>& details) {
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

bool CheckMemConflict(const std::vector<Flow>& flows) {
    std::vector<std::string> details;
    return CheckMemConflict(flows, details);
}

bool SimulateSemantics(const std::vector<Flow>& flows,
                       const OpSpec& op,
                       SemanticMemory& memory) {
    const bool is_reduce_scatter =
        op.op == "reducescatter" || op.op == "reduce_scatter";
    const bool is_allgather = op.op == "allgather" || op.op == "all_gather";

    // 将期望输出边界、算子分片边界和参与 rank 一并纳入离散化，供最终契约比较。
    std::vector<uint64_t> boundaries = {0, op.data_size};
    if (is_reduce_scatter || is_allgather) {
        const uint64_t slice_size = op.data_size / op.rank_ids.size();
        for (size_t i = 0; i <= op.rank_ids.size(); ++i) {
            boundaries.push_back(slice_size * i);
        }
    }
    memory = BuildMemorySegments(flows, boundaries, op.rank_ids);

    // 2. 按照流依次执行内存拷贝与 reduce 的语义传播
    for (const Flow& flow : flows) {
        if (IsDataFlow(flow)) ExecuteDataFlow(flow, memory);
    }
    return true;
}

// 阶段 6：将语义模拟后的内存与集合通信算子的期望结果逐段比对。
// memory 为模拟后的内存语义，op 提供参与 rank 和数据长度，
// details 收集所有不匹配区间的诊断信息；全部匹配返回 true。
bool CheckOutputContract(const SemanticMemory& memory,
                         const OpSpec& op,
                         std::vector<std::string>& details) {
    const bool is_allreduce = op.op == "allreduce";
    const bool is_reduce_scatter =
        op.op == "reducescatter" || op.op == "reduce_scatter";
    const bool is_allgather = op.op == "allgather" || op.op == "all_gather";
    if (!is_allreduce && !is_reduce_scatter && !is_allgather) {
        details.push_back("E_UNSUPPORTED_OP op=" + op.op);
        return false;
    }

    // 记录每个原子段 uid 对应的输入坐标，用于失败时打印可读的来源集合。
    std::map<uint64_t, std::pair<int, uint64_t>> origins;
    for (const auto& [rank, segments] : memory) {
        for (const Segment& segment : segments) {
            origins.emplace(segment.uid, std::pair<int, uint64_t>{rank, segment.start});
        }
    }

    bool passed = true;
    const uint64_t slice_size =
        (is_reduce_scatter || is_allgather) ? op.data_size / op.rank_ids.size() : 0;
    const uint64_t output_end = is_reduce_scatter ? slice_size : op.data_size;

    for (size_t rank_index = 0; rank_index < op.rank_ids.size(); ++rank_index) {
        const int rank = op.rank_ids[rank_index];
        const auto& segments = memory.at(rank);
        for (const Segment& segment : segments) {
            // 只比较当前算子输出窗口内的原子段。
            if (segment.start >= output_end || segment.start + segment.size > output_end) continue;

            std::set<uint64_t> expected;
            if (is_allreduce) {
                // AllReduce 后，每段都应合并所有参与 rank 在同一偏移处的原始输入。
                for (int source_rank : op.rank_ids) {
                    expected.insert(SegmentAt(memory.at(source_rank), segment.start).uid);
                }
            } else if (is_reduce_scatter) {
                // rank r_i 的输出 [0, c) 是所有 rank 输入第 i 段的规约结果。
                const uint64_t input_offset = rank_index * slice_size + segment.start;
                for (int source_rank : op.rank_ids) {
                    expected.insert(SegmentAt(memory.at(source_rank), input_offset).uid);
                }
            } else {
                // AllGather 的输出第 k 段来自 rank r_k 的输入 [0, c)。
                const size_t source_index = segment.start / slice_size;
                const uint64_t input_offset = segment.start % slice_size;
                expected.insert(
                    SegmentAt(memory.at(op.rank_ids[source_index]), input_offset).uid);
            }

            if (segment.sources != expected) {
                std::ostringstream detail;
                if (is_allreduce) {
                    detail << "E_ALLREDUCE_SOURCE";
                } else if (is_reduce_scatter) {
                    detail << "E_REDUCESCATTER_SOURCE";
                } else {
                    detail << "E_ALLGATHER_SOURCE";
                }
                detail << " rank=" << rank << " interval=[" << segment.start << ','
                       << segment.start + segment.size << ") expected="
                       << FormatSources(expected, origins) << " actual="
                       << FormatSources(segment.sources, origins);
                details.push_back(detail.str());
                passed = false;
            }
        }
    }
    return passed;
}
