#include "checker.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "mem_conflict_checkers/mem_conflict_checker.h"
#include "semantic_checkers/semantic_checker.h"
#include "semantic_checkers/semantic_helpers.h"

namespace {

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

// 检查流的一端（源或目标）。解析后的 -1 表示未填写；只有控制面任务
// 可以省略 rank，且此时对应的 global rank 也必须省略。
// 九列格式没有 global rank；十一列格式若填写了它，当前按相同编号比较。
bool ValidCsvRank(int rank, int global_rank, bool optional) {
    if (rank == -1) return optional && global_rank == -1;
    return rank >= 0 && (global_rank == -1 || global_rank == rank);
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

        // 一条流的每个地址区间必须完整落在单一区域内：数据区 [0, D) 或
        // （开启缓冲区时）缓冲区 [D + 1, D + 1 + B)。区间不能跨区，也不能包含
        // 空洞地址 D。先用减法比较最大合法起点，避免 offset + datasize 回绕。
        const auto valid_range = [&op](uint64_t offset, uint64_t len, bool& in_buffer) {
            in_buffer = false;
            if (offset <= op.data_size && len <= op.data_size - offset) return true;
            const uint64_t max = std::numeric_limits<uint64_t>::max();
            if (!op.buffer_enabled || op.buffer_size == 0 || op.data_size == max ||
                op.buffer_base != op.data_size + 1 ||
                op.buffer_size > max - op.buffer_base) {
                return false;
            }
            const uint64_t buffer_end = op.buffer_base + op.buffer_size;
            if (offset >= op.buffer_base && offset <= buffer_end &&
                len <= buffer_end - offset) {
                in_buffer = true;
                return true;
            }
            return false;
        };
        bool src_in_buffer = false;
        bool dst_in_buffer = false;
        if (flow.datasize == 0 ||
            !valid_range(flow.src_offset, flow.datasize, src_in_buffer) ||
            !valid_range(flow.dst_offset, flow.datasize, dst_in_buffer)) {
            details.push_back("E_RANGE flow_id=" + flow.flow_id);
            return false;
        }
        // 元素对齐按所在区域的相对偏移判断；缓冲区基址 D + 1 本身不一定按元素对齐。
        const uint64_t src_base = src_in_buffer ? op.buffer_base : 0;
        const uint64_t dst_base = dst_in_buffer ? op.buffer_base : 0;
        if ((flow.src_offset - src_base) % elem_size ||
            (flow.dst_offset - dst_base) % elem_size ||
            flow.datasize % elem_size) {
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

bool CheckMemConflict(const std::vector<Flow>& flows, std::vector<std::string>& details) {
    return mem_conflict::RunMemConflictCheck(flows, details);
}

bool CheckMemConflict(const std::vector<Flow>& flows) {
    std::vector<std::string> details;
    return CheckMemConflict(flows, details);
}

bool SimulateSemantics(const std::vector<Flow>& flows,
                       const OpSpec& op,
                       SemanticMemory& memory) {
    // 将期望输出边界、算子分片边界和参与 rank 一并纳入离散化，供最终契约比较。
    std::vector<uint64_t> boundaries = {0, op.data_size};
    if (const OutputContract* contract = OutputContractRegistry::Instance().Find(op.op)) {
        contract->AddBoundaries(op, boundaries);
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
    const OutputContract* contract = OutputContractRegistry::Instance().Find(op.op);
    if (contract == nullptr) {
        details.push_back("E_UNSUPPORTED_OP op=" + op.op);
        return false;
    }

    bool passed = true;
    const bool cache_expected = contract->ExpectedHashIsRankIndependent();
    std::map<std::pair<uint64_t, uint64_t>, SegmentHash> expected_cache;
    for (size_t rank_index = 0; rank_index < op.rank_ids.size(); ++rank_index) {
        const int rank = op.rank_ids[rank_index];
        const uint64_t output_begin = contract->OutputWindowBegin(op, rank_index);
        const uint64_t output_end = contract->OutputWindowEnd(op, rank_index);
        const auto& segments = memory.at(rank);
        // 只遍历输出窗口内的原子段，避免每个 rank 扫描全部段后再过滤。
        const auto first = std::lower_bound(
            segments.begin(), segments.end(), output_begin,
            [](const Segment& segment, uint64_t value) {
                return segment.start < value;
            });
        for (auto it = first; it != segments.end() && it->start < output_end; ++it) {
            const Segment& segment = *it;
            if (segment.start + segment.size > output_end) continue;

            SegmentHash expected;
            if (cache_expected) {
                const auto key = std::make_pair(segment.start, segment.size);
                const auto cached = expected_cache.find(key);
                if (cached == expected_cache.end()) {
                    expected = contract->ExpectedHash(memory, op, rank_index, segment);
                    expected_cache.emplace(key, expected);
                } else {
                    expected = cached->second;
                }
            } else {
                expected = contract->ExpectedHash(memory, op, rank_index, segment);
            }
            if (!(segment.hash == expected)) {
                std::ostringstream detail;
                detail << contract->ErrorCode() << " rank=" << rank << " interval=["
                       << segment.start << ',' << segment.start + segment.size
                       << ") expected=" << FormatHash(expected)
                       << " actual=" << FormatHash(segment.hash);
                details.push_back(detail.str());
                passed = false;
            }
        }
    }
    return passed;
}
