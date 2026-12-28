#include "semantic_checker.h"

#include <limits>

namespace {

uint64_t SliceSize(const OpSpec& op) {
    return op.rank_ids.empty() ? 0 : op.data_size / op.rank_ids.size();
}

class AllToAllContract final : public OutputContract {
public:
    void AddBoundaries(const OpSpec& op, std::vector<uint64_t>& boundaries) const override {
        const uint64_t slice_size = SliceSize(op);
        const uint64_t output_base = op.data_size;
        // 输入 [0, D) 与独立输出缓冲区 [D, 2D) 都按分片边界离散化。
        for (size_t i = 0; i <= op.rank_ids.size(); ++i) {
            const uint64_t offset = slice_size * i;
            boundaries.push_back(offset);
            boundaries.push_back(output_base + offset);
        }
        boundaries.push_back(output_base + op.data_size);
    }

    uint64_t MemorySize(const OpSpec& op) const override {
        const uint64_t max = std::numeric_limits<uint64_t>::max();
        return op.data_size > max / 2 ? max : op.data_size * 2;
    }

    uint64_t OutputWindowBegin(const OpSpec& op, size_t) const override {
        return op.data_size;
    }

    uint64_t OutputWindowEnd(const OpSpec& op, size_t) const override {
        const uint64_t max = std::numeric_limits<uint64_t>::max();
        return op.data_size > max / 2 ? max : op.data_size * 2;
    }

    std::set<uint64_t> ExpectedSources(const SemanticMemory& memory,
                                       const OpSpec& op,
                                       size_t rank_index,
                                       const Segment& segment) const override {
        // 输入 [0, D) 按 rankIds 分成 n 块；输出 [D, 2D) 是输入块矩阵的转置：
        // rank r_i 的输出第 k 块来自 rank r_k 输入的第 i 块。
        const uint64_t slice_size = SliceSize(op);
        if (slice_size == 0) return {};
        const uint64_t output_offset = segment.start - op.data_size;
        const size_t source_index = output_offset / slice_size;
        if (source_index >= op.rank_ids.size()) return {};
        const uint64_t input_offset = rank_index * slice_size + output_offset % slice_size;
        if (input_offset >= op.data_size) return {};
        std::set<uint64_t> expected;
        expected.insert(SegmentAt(memory.at(op.rank_ids[source_index]), input_offset).uid);
        return expected;
    }

    const char* ErrorCode() const override { return "E_ALLTOALL_SOURCE"; }
};

[[maybe_unused]] const OutputContractRegistrar kRegister(
    {"alltoall", "all_to_all"}, [] { return std::make_unique<AllToAllContract>(); });

}  // namespace
