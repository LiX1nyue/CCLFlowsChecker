#include "checker.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace {

using Memory = std::map<int, std::vector<Segment>>;

bool IsDataFlow(const Flow& flow) {
    return flow.task_type == "TRANS_MEM" || flow.task_type == "REDUCE";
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
    auto segment = std::lower_bound(segments.begin(), segments.end(), offset,
                                    [](const Segment& item, uint64_t value) {
                                        return item.start < value;
                                    });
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

bool CheckInputAndCsv(const std::vector<Flow>&) {
    return true;
}

bool CheckTaskGraph(const std::vector<Flow>&) {
    return true;
}

bool CheckSingleFlow(const std::vector<Flow>&) {
    return true;
}

bool CheckMemConflict(const std::vector<Flow>&) {
    return true;
}

bool SimulateSemantics(const std::vector<Flow>& flows,
                       const OpSpec& op,
                       SemanticMemory& memory) {
    // 将期望输出边界和参与 rank 一并纳入离散化，供最终契约比较。
    const std::vector<uint64_t> boundaries = {0, op.data_size};
    memory = BuildMemorySegments(flows, boundaries, op.rank_ids);

    // 2. 按照流依次执行内存拷贝与 reduce 的语义传播
    for (const Flow& flow : flows) {
        if (IsDataFlow(flow)) ExecuteDataFlow(flow, memory);
    }
    return true;
}

// 阶段 6：将语义模拟后的内存与 AllReduce 期望结果逐段比对。
// 对每个参与 rank 的 [0, data_size) 区间，其每个原子段 [start, start+size)
// 的来源集合必须恰好是：所有参与 rank 在相同偏移 start 处的原始输入来源。
// memory 为模拟后的内存语义，op 提供参与 rank 和数据长度，
// details 收集所有不匹配区间的诊断信息；全部匹配返回 true。
bool CheckOutputContract(const SemanticMemory& memory,
                         const OpSpec& op,
                         std::vector<std::string>& details) {
    if (op.op != "allreduce") {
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
    for (int rank : op.rank_ids) {
        const auto& segments = memory.at(rank);
        for (const Segment& segment : segments) {
            // 只比较期望输出窗口 [0, data_size) 内的原子段。
            if (segment.start >= op.data_size || segment.start + segment.size > op.data_size) continue;

            // AllReduce 后，每段都应合并所有参与 rank 在同一偏移处的原始输入。
            std::set<uint64_t> expected;
            for (int source_rank : op.rank_ids) {
                expected.insert(SegmentAt(memory.at(source_rank), segment.start).uid);
            }

            if (segment.sources != expected) {
                std::ostringstream detail;
                detail << "E_ALLREDUCE_SOURCE rank=" << rank << " interval=[" << segment.start << ','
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
