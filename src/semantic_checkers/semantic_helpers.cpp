#include "semantic_helpers.h"

#include <algorithm>
#include <sstream>

namespace {

bool IsDataFlow(const Flow& flow) {
    return flow.task_type == "TRANS_MEM" || flow.task_type == "REDUCE";
}

// 流的起止偏移都已参与划分，可直接按段起点二分定位。
auto FindSegment(std::vector<Segment>& segments, uint64_t offset) {
    return std::lower_bound(segments.begin(), segments.end(), offset,
                            [](const Segment& segment, uint64_t value) {
                                return segment.start < value;
                            });
}

}  // namespace

// 语义检查第一步：根据数据面流的偏移端点划分内存原子段。
// 返回每个 rank 的原子区间数组，并初始化各自输入的来源语义。
SemanticMemory BuildMemorySegments(const std::vector<Flow>& flows,
                                   const std::vector<uint64_t>& expected_boundaries,
                                   const std::vector<int>& expected_ranks) {
    SemanticMemory memory;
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

    // 3. 为每个 rank 的每个原子区间创建 Segment，分配全局 uid 并初始化来源哈希
    uint64_t next_uid = 0;
    for (auto& [rank, segments] : memory) {
        segments.resize(boundaries.size() - 1);
        for (size_t i = 0; i < segments.size(); ++i) {
            Segment& segment = segments[i];
            segment.uid = next_uid++;
            segment.start = boundaries[i];
            segment.size = boundaries[i + 1] - boundaries[i];
            // 初始状态下，每段数据都来自自身（即本 rank 的输入）
            segment.hash = MakeInitialSegmentHash(segment.uid);
            segment.initial_hash = segment.hash;
        }
    }
    return memory;
}

void ExecuteDataFlow(const Flow& flow, SemanticMemory& memory) {
    const bool same_rank = flow.src_rank == flow.dst_rank;
    // 完全相同的区间自拷贝或自归约都不会改变来源哈希。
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
        // 一个目标段可能对应多个源段，覆盖写仅在首次进入目标段时替换哈希。
        if (overwrite && dst->start == flow.dst_offset + pos) {
            dst->hash = src->hash;
        } else {
            CombineSegmentHash(dst->hash, src->hash);
        }

        const uint64_t src_end = src->start + src->size - flow.src_offset;
        const uint64_t dst_end = dst->start + dst->size - flow.dst_offset;
        pos = std::min(src_end, dst_end);
        if (pos == src_end) ++src;
        if (pos == dst_end) ++dst;
    }
}

std::string FormatHash(const SegmentHash& hash) {
    std::ostringstream text;
    text << "{sum=" << hash.sum_hash << ",xor=" << hash.xor_hash
         << ",count=" << hash.count << '}';
    return text.str();
}
