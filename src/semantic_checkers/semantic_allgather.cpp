#include "semantic_checker.h"

namespace {

uint64_t SliceSize(const OpSpec& op) {
    return op.rank_ids.empty() ? 0 : op.data_size / op.rank_ids.size();
}

class AllGatherContract final : public OutputContract {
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

    uint64_t OutputWindowBegin(const OpSpec&, size_t) const override {
        return 0;
    }

    uint64_t OutputWindowEnd(const OpSpec& op, size_t) const override {
        return op.data_size;
    }

    std::set<uint64_t> ExpectedSources(const SemanticMemory& memory,
                                       const OpSpec& op,
                                       size_t,
                                       const Segment& segment) const override {
        // AllGather 的输出第 k 段来自 rank r_k 的输入 [0, c)。
        const uint64_t slice_size = SliceSize(op);
        if (slice_size == 0) return {};
        const size_t source_index = segment.start / slice_size;
        if (source_index >= op.rank_ids.size()) return {};
        const uint64_t input_offset = segment.start % slice_size;
        std::set<uint64_t> expected;
        expected.insert(SegmentAt(memory.at(op.rank_ids[source_index]), input_offset).uid);
        return expected;
    }

    const char* ErrorCode() const override { return "E_ALLGATHER_SOURCE"; }
};

[[maybe_unused]] const OutputContractRegistrar kRegister(
    {"allgather", "all_gather"}, [] { return std::make_unique<AllGatherContract>(); });

}  // namespace
