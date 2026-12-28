#include "semantic_checker.h"

namespace {

class AllReduceContract final : public OutputContract {
public:
    void AddBoundaries(const OpSpec&, std::vector<uint64_t>&) const override {}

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
        // AllReduce 后，每段都应合并所有参与 rank 在同一偏移处的原始输入。
        std::set<uint64_t> expected;
        for (int source_rank : op.rank_ids) {
            expected.insert(SegmentAt(memory.at(source_rank), segment.start).uid);
        }
        return expected;
    }

    const char* ErrorCode() const override { return "E_ALLREDUCE_SOURCE"; }
};

[[maybe_unused]] const OutputContractRegistrar kRegister(
    {"allreduce"}, [] { return std::make_unique<AllReduceContract>(); });

}  // namespace
