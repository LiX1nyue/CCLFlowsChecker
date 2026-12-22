# 1. 总体流程与任务图规则

## 1.1 插件入口与触发

- `src/plugin/checker/main.cc`：常驻进程，从 stdin 读取 JSON 命令。
  - `action=status, payload.status=finish`：刷新配置，在 worker 线程执行一轮 `RunChecker(data_id)`。
  - `action=stop`：退出主循环并等待 worker 结束。
- 一轮校验结束（含正常/提前失败/异常）都会输出 `[HCCL_VM_PLUGIN_RUN_FINISHED] plugin=@checker`，由 RAII 对象兜底。
- 配置来自 `SettingManager`（manifest `setting`）：
  - `enable_new_checker`：单算子 V3 checker 开关。
  - `enable_big_graph_checker`：跨算子大图 checker 开关。
  - `enable_insight_dump` / `enable_memory_snapshot_dump` / `enable_dag_graphviz_dump` / `enable_ccu_resource_stats_dump`：各类 DFX 输出开关。

## 1.2 单算子校验流程

入口 `CheckOneOp(...)` → `GenAndCheckGraphV3()`：

```
加载全局资源(CCU channel / half RTT / 指令资源)
  → 逐 rank 加载算子数据与 task meta
  → 合成算子参数(Trans2CheckerParam / FinalizeOpGroup)
  → 成图 GenGraphV3FromTaskMeta
      1) TaskMetaTranslatorV3::Translate：task meta → V3 节点 + 各 rank/stream 任务队列
      2) CheckSlaveTaskQueue：从流结构校验
      3) TaskGraphGeneratorV3::GenGraph：生成 DAG（顺序边/同步边/子图展开）
  → DumpV3Dag（受开关控制）
  → CheckTaskMem（单任务校验）
  → CheckSyncResourceConflict（同步资源校验）
  → CheckDataMoveTaskMemConflict（内存冲突校验）
  → CheckSemantics（语义校验，含可选 reduce order 检查）
```

任一步失败即返回错误码，算子状态记为 `failed`；成功记 `success`；单算子 checker 关闭记 `disable`；未执行记 `not_executed`。

## 1.3 任务图（DAG）数据结构

- 节点即一条任务记录，常见类型：
  - `TRANS_MEM` / `BATCH_TRANS_MEM`：内存搬运（含多组 src→dst）。
  - `REDUCE` / `BATCH_REDUCE`：数据规约（多源→单目标）。
  - `RECORD` / `WAIT`：同步发信号/等信号（AICPU notify、CCU cke/mask）。
  - `AIV_*`：AIV 子图及其 set/wait flag、pipe barrier、sync all、send/recv flag 等。
  - `CCU_GRAPH` / `AIV_GRAPH`：待展开子图容器节点。
  - `START` / `END`：虚拟边界（boundaryType：`MAIN_GRAPH`、`CCU_SUB_GRAPH`、`AIV_SUB_GRAPH`、`LOOP`）。
  - `MODEL_EXEC_START/END/START_SUB/END_SUB`、`SYNC_STREAM` 等模型执行相关节点。
- 每个节点带 `TaskPosition`（deviceId、rankId、streamId、queueId、launchIdx、blockId、pipe、taskId、commId、commHash、opIter、mainStreamId 等）。
- 边分为：
  - **顺序边**：同一 stream（队列）内相邻任务按执行顺序相连。
  - **同步边**：`RECORD → WAIT`（按 notifyId / CCU cke+mask / AIV flag 匹配）建立的跨流、跨 rank 依赖。
  - `MODEL_EXEC` 边界相关的跨流依赖边。

## 1.4 成图规则

- 主流由 `opDetails.streamId` 指定（通过节点 `position.mainStreamId` 获取），不再假定为 stream0；无信息时回退 stream0。
- `MODEL_EXEC_START/START_SUB` 所在的流也视为主流（使用 MODEL_EXEC 边界而非本地 WAIT/RECORD 边界）。
- **从流（slave stream）结构校验** `CheckSlaveTaskQueue`：
  - 若从流包含 `AIV_GRAPH` 任务，跳过此检查。
  - 任务数 `< 2` 的流直接放行。
  - 跳过队尾的“空本地拷贝”（同 device、src/dst len 均为 0 的 `TRANS_MEM`）。
  - 除上述跳过情形外，从流首任务必须是**本地 AICPU WAIT**（`recordDeviceId == waitDeviceId`），末任务必须是**本地 AICPU RECORD**。
  - 若环境变量 `HCCLVM_TOPO_TYPE == "HF"`，跳过首尾校验（在提取首尾并跳过空拷贝之后）。
- 同步边建立：根据 `RECORD`/`WAIT` 的同步资源键配对（AICPU notifyId、CCU cke+mask、AIV event/flag）。
- 子图展开：
  - `ExpandAivSubGraphs()`：展开 `AIV_GRAPH`，生成内部数据搬运/同步节点并建立 set/wait flag、pipe barrier、sync all、send/recv flag 依赖。
  - `ExpandCcuSubGraphs()`：把 CCU 指令序列展开为内部任务节点（不同芯片指令转换见 `ccu_task_transform_instruct_a5/a6_v3.cc`），处理 loop 合并、同步字段等。
  - 注意：CCU/AIV 展开产生的内部节点**不在任务队列中**，队列顺序边只连接队列原始任务；内部节点间依赖由展开逻辑显式建立。
- 大图路径额外调用 `CompactSyncNodes()` 合并重复同步节点。
