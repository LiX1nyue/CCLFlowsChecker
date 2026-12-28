#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../common.h"

// 集合通信算子语义的解耦接口：每个算子在自己的文件中实现终态契约，
// 并通过 OutputContractRegistry 自注册。checker.cpp 只依赖该抽象，
// 不再识别具体算子名或其分片规则。
class OutputContract {
public:
    virtual ~OutputContract() = default;

    // 语义模拟前追加该算子需要的额外离散化边界（例如 ReduceScatter/AllGather
    // 的分片边界）。边界会与流端点、0 和 data_size 一起排序去重。
    virtual void AddBoundaries(const OpSpec& op, std::vector<uint64_t>& boundaries) const = 0;

    // 单块逻辑内存中允许流访问的总范围 [0, MemorySize(op))。
    // 大多数算子与 data_size 相同；out-of-place 算子可声明更大的区间。
    virtual uint64_t MemorySize(const OpSpec& op) const = 0;

    // 当前算子对 rank_index（rankIds 下标）的输出窗口为 [begin, end)。
    virtual uint64_t OutputWindowBegin(const OpSpec& op, size_t rank_index) const = 0;
    virtual uint64_t OutputWindowEnd(const OpSpec& op, size_t rank_index) const = 0;

    // 计算 rank_index 对应输出段 segment 的期望来源 uid 集合。
    virtual std::set<uint64_t> ExpectedSources(const SemanticMemory& memory,
                                               const OpSpec& op,
                                               size_t rank_index,
                                               const Segment& segment) const = 0;

    // 来源集合不匹配时使用的诊断错误码。
    virtual const char* ErrorCode() const = 0;
};

class OutputContractRegistry {
public:
    using Factory = std::function<std::unique_ptr<OutputContract>()>;

    static OutputContractRegistry& Instance();

    void Register(const std::string& op, Factory factory);
    const OutputContract* Find(const std::string& op) const;

private:
    OutputContractRegistry() = default;

    std::map<std::string, Factory> factories_;
    mutable std::map<std::string, std::unique_ptr<OutputContract>> instances_;
};

// 在各算子实现文件内定义静态对象完成自注册，支持为一个实现绑定多个别名。
class OutputContractRegistrar {
public:
    OutputContractRegistrar(std::initializer_list<const char*> names,
                            OutputContractRegistry::Factory factory);
};

// 在包含 offset 的原子段中定位（期望偏移可能落在段内部）。
const Segment& SegmentAt(const std::vector<Segment>& segments, uint64_t offset);
