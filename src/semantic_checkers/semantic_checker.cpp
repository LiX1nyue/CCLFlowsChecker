#include "semantic_checker.h"

#include <algorithm>
#include <utility>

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

OutputContractRegistry& OutputContractRegistry::Instance() {
    static OutputContractRegistry registry;
    return registry;
}

void OutputContractRegistry::Register(const std::string& op, Factory factory) {
    factories_.emplace(op, std::move(factory));
}

const OutputContract* OutputContractRegistry::Find(const std::string& op) const {
    const auto factory = factories_.find(op);
    if (factory == factories_.end()) return nullptr;
    auto instance = instances_.find(op);
    if (instance == instances_.end()) {
        instance = instances_.emplace(op, factory->second()).first;
    }
    return instance->second.get();
}

OutputContractRegistrar::OutputContractRegistrar(std::initializer_list<const char*> names,
                                                 OutputContractRegistry::Factory factory) {
    for (const char* name : names) {
        OutputContractRegistry::Instance().Register(name, factory);
    }
}
