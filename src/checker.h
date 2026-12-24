#pragma once

#include <vector>

#include "common.h"

// 六道预留闸门，对应 docs/07_flows_csv_semantic_checker_design.md 的六阶段校验流水线。
// 返回 true 表示通过，false 表示失败；前一道闸门失败则终止后续检查。

// 阶段 1：检查同一份 CSV 解析出的 Flow 记录（设计文档 7.3.2）。
// 每条流须有唯一且非空的 ID、支持的任务类型，以及符合该类型要求的 rank 字段。
// 每条依赖须在前驱的 children 和后继的 deps 中各出现一次；允许引用后续行。
// 返回 true 只表示这些结构规则成立，不保证依赖图无环或 rank 属于当前算子。
// 本接口不接收 JSON、CSV 表头或原始字段文本，因此不检查这些内容。
bool CheckInputAndCsv(const std::vector<Flow>& flows);

// 阶段 2：在阶段 1 确认依赖一致后，检查整张任务图是否无环（7.4）。
// 数据面和控制面节点均参与拓扑遍历；不改变 flows 的顺序。
bool CheckTaskGraph(const std::vector<Flow>& flows);

// 阶段 3：按当前算子的 rank、缓冲区大小与元素类型检查每条数据面流（7.5）。
// 首个错误使检查失败；同 rank 原位操作只追加警告，不影响通过状态。
bool CheckSingleFlow(const std::vector<Flow>& flows, const OpSpec& op,
                     std::vector<std::string>& details);

// 阶段 4：并发内存冲突检查（7.6）。调用前已通过依赖一致性、无环和单流区间检查。
// 两条不同流在同一 rank 上访问重叠字节，至少一方写入，且图上两个方向都没有路径时，
// 返回 false。先后关系来自依赖路径（可经过控制节点），不由 CSV 行号或地址顺序决定。
// 两个重载的判定相同。带 details 的版本追加首个冲突的 rank、两条流、读写类型和交集；
// 不清空前面阶段的诊断。只需要通过/失败时可调用单参数版本。
bool CheckMemConflict(const std::vector<Flow>& flows);
bool CheckMemConflict(const std::vector<Flow>& flows, std::vector<std::string>& details);

// 阶段 5：语义模拟（7.7）
bool SimulateSemantics(const std::vector<Flow>& flows,
                       const OpSpec& op,
                       SemanticMemory& memory);

// 阶段 6：将模拟结果与算子 OUTPUT 契约逐段比对（7.8）。
// 按 op 生成期望来源语义，检查 memory 中每个输出区间是否完全匹配；
// 不匹配的详情追加到 details，并返回 false。
bool CheckOutputContract(const SemanticMemory& memory,
                         const OpSpec& op,
                         std::vector<std::string>& details);
