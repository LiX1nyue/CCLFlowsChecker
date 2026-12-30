#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../common.h"

// 语义模拟的离散化辅助：按流端点与算子边界划分原子段，返回各 rank 的内存语义。
SemanticMemory BuildMemorySegments(
    const std::vector<Flow>& flows,
    const std::vector<uint64_t>& expected_boundaries = {},
    const std::vector<int>& expected_ranks = {});

// 按流语义更新目标原子段的来源哈希。
void ExecuteDataFlow(const Flow& flow, SemanticMemory& memory);

// 输出契约诊断用的来源哈希格式化。
std::string FormatHash(const SegmentHash& hash);
