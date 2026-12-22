# CCLFlowsChecker

**面向集合通信流的轻量级离线语义校验器。**

输入 PureCCL 生成的 flows CSV 与对应的 input JSON，判断该算子的通信流语义是否正确，输出 `PASS` / `FAIL` / `UNSUPPORTED` 以及可定位的失败原因。校验器只做静态分析，不介入算子运行，也不涉及真实硬件、CCU/AIV 子图、物理地址布局等细节。

## 当前状态

本仓目前只有设计文档与示例数据，**校验器尚未实现**。实现目标、规则与接口以 [`docs/07_flows_csv_semantic_checker_design.md`](docs/07_flows_csv_semantic_checker_design.md) 为准；`docs/01`～`06` 是对商用 `hccl_vm` checker 的笔记，仅作背景参考，其 CCU/AIV、同步资源冲突、多物理缓冲、大图校验等内容不在本轻量校验器范围内。

推荐实现方式：Python 3 标准库，无第三方依赖。

## 校验流水线（目标）

```
读取 input JSON / flows CSV
  → 输入与 CSV 结构校验
  → 任务图（DAG）与依赖一致性校验
  → 单流合法性校验（rank / 偏移 / 长度 / 对齐 / 自重叠）
  → 并发访问冲突校验（同 rank 地址空间上无先后约束的读写）
  → 语义模拟（区间分段 + overwrite/reduce 传播）
  → 算子 OUTPUT 契约校验
  → 输出报告（PASS / FAIL / UNSUPPORTED + 诊断明细）
```

v1 目标支持 `allreduce`、`reducescatter`、`allgather`；`BATCH_*`、缺 `root` 字段的 broadcast/reduce/scatter、需要 counts/displs 的变长/全交换算子及 send/recv 返回 `UNSUPPORTED`。

## 输入格式与示例

- flows CSV 固定九列：`flow_id, task_type, src_rank, dst_rank, src_offset, dst_offset, datasize, deps, children`；可选末尾两列 `src_global_rank, dst_global_rank`。一个 CSV 对应 input JSON `ops[]` 中的一个算子。
- 示例 flows 位于 `example/`：
  - `example/op_000_allreduce.csv`
  - `example/op_001_reducescatter.csv`
- 对应 input JSON 参考兄弟仓 `../PureCCL/examples/input/input1.json`。

设计草案中的命令行接口为 `ccflows-check --input <input.json> --flows <flows.csv> ...`（尚未实现，详见 `docs/07`）。

## 文档索引

| 文件 | 内容 |
|---|---|
| [`docs/07_flows_csv_semantic_checker_design.md`](docs/07_flows_csv_semantic_checker_design.md) | **本项目目标设计**：输入绑定、六阶段校验流水线、语义模拟、各算子 OUTPUT 契约、报告接口、错误码与边界 |
| `docs/01_pipeline_and_graph.md` | 背景参考：hccl_vm checker 插件入口、单算子校验流程、任务图结构与成图规则 |
| `docs/02_single_task_check.md` | 背景参考：单任务内存合法性校验规则 |
| `docs/03_sync_conflict_check.md` | 背景参考：同步资源冲突校验规则 |
| `docs/04_mem_conflict_check.md` | 背景参考：并发内存冲突校验规则 |
| `docs/05_semantic_check.md` | 背景参考：语义校验规则（区间分段模型、overwrite/reduce 传播、OUTPUT 期望） |
| `docs/06_big_graph_and_runtime.md` | 背景参考：大图校验、跳过/降级条件、结果与错误码 |

`docs/01`～`06` 对应源码位于外部 `hcomm/test/hccl_vm`：

- 插件入口：`src/plugin/checker/main.cc`
- 流程编排：`src/plugin/checker/src/checker/checker.cc`
- 任务图与各项检查：`src/plugin/checker/src/framework/task_graph_generator_v3/`
- 各算子语义期望：`src/plugin/checker/src/framework/semantics_check/`
- 大图校验：`src/plugin/checker/src/framework/big_graph_check/`
- 错误码：`src/plugin/checker/src/utils/error_codes.h`
- 官方上手文档：`docs/checker_quick_intro.md`
