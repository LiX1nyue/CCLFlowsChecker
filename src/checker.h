#pragma once

#include <vector>

#include "common.h"

// 六道预留闸门，对应 docs/07_flows_csv_semantic_checker_design.md 的六阶段校验流水线。
// 返回 true 表示通过，false 表示失败；前一道闸门失败则终止后续检查。

// 阶段 1：输入与 CSV 结构校验（7.3）
bool CheckInputAndCsv(const std::vector<Flow>& flows);

// 阶段 2：任务图（DAG）与依赖一致性校验（7.4）
bool CheckTaskGraph(const std::vector<Flow>& flows);

// 阶段 3：单流合法性校验（7.5）
bool CheckSingleFlow(const std::vector<Flow>& flows);

// 阶段 4：并发访问冲突校验（7.6）
bool CheckMemConflict(const std::vector<Flow>& flows);

// 阶段 5：语义模拟（7.7）
bool SimulateSemantics(const std::vector<Flow>& flows);

// 阶段 6：算子 OUTPUT 契约校验（7.8）
bool CheckOutputContract(const std::vector<Flow>& flows);
