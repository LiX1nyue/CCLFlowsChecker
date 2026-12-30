#pragma once

#include <string>
#include <vector>

#include "../common.h"

namespace mem_conflict {

// 执行内存冲突检查：返回 true 表示未发现冲突；发现冲突时返回 false 并将诊断追加到 details。
using MemConflictCheckFn = bool (*)(const std::vector<Flow>& flows,
                                    std::vector<std::string>& details);

// 依赖闭包策略：对每个候选重叠访问在依赖图上搜索前驱与后继。
bool CheckDependencyClosure(const std::vector<Flow>& flows,
                            std::vector<std::string>& details);

// bitset 传递闭包策略：先求 DAG 可达矩阵，再按矩阵判断两条流是否有序。
bool CheckBitsetClosure(const std::vector<Flow>& flows,
                        std::vector<std::string>& details);

// 自动选择内存冲突检查策略并执行：
// 节点数超过 4096 使用 bitset 策略，否则使用依赖闭包策略。
bool RunMemConflictCheck(const std::vector<Flow>& flows,
                         std::vector<std::string>& details);

}  // namespace mem_conflict
