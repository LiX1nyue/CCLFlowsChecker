#include "semantic_checker.h"

namespace {

uint64_t SliceSize(const OpSpec& op) {
    return op.rank_ids.empty() ? 0 : op.data_size / op.rank_ids.size();
}

class AllToAllContract final : public OutputContract {
public:
    void AddBoundaries(const OpSpec& op, std::vector<uint64_t>& boundaries) const override {
        const uint64_t slice_size = SliceSize(op);
        for (size_t i = 0; i <= op.rank_ids.size(); ++i) {
            boundaries.push_back(slice_size * i);
        }
    }

    uint64_t OutputWindowBegin(const OpSpec&, size_t) const override {
        return 0;
    }

    uint64_t OutputWindowEnd(const OpSpec& op, size_t) const override {
        return op.data_size;
    }

    std::set<uint64_t> ExpectedSources(const SemanticMemory& memory,
                                       const OpSpec& op,
                                       size_t rank_index,
                                       const Segment& segment) const override {
        // AllToAll：rank r_i 的输出第 k 块来自 rank r_k 输入的第 i 块。
        const uint64_t slice_size = SliceSize(op);
        if (slice_size == 0) return {};
        const size_t source_index = segment.start / slice_size;
        if (source_index >= op.rank_ids.size()) return {};
        const uint64_t input_offset = rank_index * slice_size + segment.start % slice_size;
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
