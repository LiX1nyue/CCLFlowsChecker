# CCLFlowsChecker——hccl_vm Checker 校验规则笔记

本文档记录 `hcomm/test/hccl_vm` 中 checker 插件（`src/plugin/checker/`）的校验流程与规则。
Checker 是一个**离线静态验证工具**：不介入算子运行，只读取算子执行后落库的算子参数、各 rank 任务 meta、CCU 指令序列，重建任务图（DAG）并做静态分析。

## 文档索引

| 文件 | 内容 |
|---|---|
| `01_pipeline_and_graph.md` | 插件入口、单算子校验总流程、任务图结构、成图规则（流内顺序边、同步边、子图展开、从流结构） |
| `02_single_task_check.md` | 单任务内存合法性校验规则 |
| `03_sync_conflict_check.md` | 同步资源冲突校验规则 |
| `04_mem_conflict_check.md` | 并发内存冲突校验规则 |
| `05_semantic_check.md` | 语义校验规则（区间分段模型、overwrite/reduce 传播、各算子 OUTPUT 期望） |
| `06_big_graph_and_runtime.md` | 大图校验、跳过/降级条件、结果与错误码 |
| `07_flows_csv_semantic_checker_design.md` | 面向 PureCCL flows CSV + input JSON 的语义校验器设计方案（输入绑定、结构/DAG/冲突校验、语义模拟、各算子期望、报告接口与边界） |

## 一句话概括

把录制下来的任务记录翻译成带依赖边的任务图，然后依次做四层静态校验：
**单任务内存合法性 → 同步资源冲突 → 并发内存冲突 → 输出数据流语义**。

## 对应源码位置（相对 `hcomm/test/hccl_vm`）

- 插件入口：`src/plugin/checker/main.cc`
- 流程编排：`src/plugin/checker/src/checker/checker.cc`
- 任务图与各项检查：`src/plugin/checker/src/framework/task_graph_generator_v3/`
- 各算子语义期望：`src/plugin/checker/src/framework/semantics_check/`
- 大图校验：`src/plugin/checker/src/framework/big_graph_check/`
- 错误码：`src/plugin/checker/src/utils/error_codes.h`
- 官方上手文档：`docs/checker_quick_intro.md`
