#include "semantic_checker.h"

namespace {

uint64_t SliceSize(const OpSpec& op) {
    return op.rank_ids.empty() ? 0 : op.data_size / op.rank_ids.size();
}

class ReduceScatterContract final : public OutputContract {
public:
    void AddBoundaries(const OpSpec& op, std::vector<uint64_t>& boundaries) const override {
        const uint64_t slice_size = SliceSize(op);
        for (size_t i = 0; i <= op.rank_ids.size(); ++i) {
            boundaries.push_back(slice_size * i);
        }
    }

    uint64_t MemorySize(const OpSpec& op) const override {
        return op.data_size;
    }

    uint64_t OutputWindowBegin(const OpSpec& op, size_t rank_index) const override {
        return rank_index * SliceSize(op);
    }

    uint64_t OutputWindowEnd(const OpSpec& op, size_t rank_index) const override {
        const uint64_t slice_size = SliceSize(op);
        return (rank_index + 1) * slice_size;
    }

    std::set<uint64_t> ExpectedSources(const SemanticMemory& memory,
                                       const OpSpec& op,
                                       size_t,
                                       const Segment& segment) const override {
        // in-place 分片布局：rank r_i 的输出窗口为 [i*c, (i+1)*c)，
        // 其中偏移 o 保存所有 rank 输入同一偏移 o 的规约结果（全局第 i 片）。
        std::set<uint64_t> expected;
        for (int source_rank : op.rank_ids) {
            expected.insert(SegmentAt(memory.at(source_rank), segment.start).uid);
        }
        return expected;
    }

    const char* ErrorCode() const override { return "E_REDUCESCATTER_SOURCE"; }
};

[[maybe_unused]] const OutputContractRegistrar kRegister(
    {"reducescatter", "reduce_scatter"},
    [] { return std::make_unique<ReduceScatterContract>(); });

}  // namespace
