# 6. 大图校验、跳过条件与运行输出

## 6.1 大图校验 `BigGraphCheckerV3`

实现：`framework/big_graph_check/big_graph_checker.cc`，由 manifest `enable_big_graph_checker` 开关控制，在单算子校验之前执行（`main.cc: RunCheckerImpl`）。

流程：

1. `LoadOpData(loader)`：加载全局 CCU channel / half RTT / 指令资源，读取全部算子的执行记录 `LoadAllOpExecutions`，每个 rank 的 task meta 解码并展开 `WRITE_WITH_NOTIFY` 组合任务（`DecodeAndExpandTaskMeta`），记录每个展开 meta 的来源 `(pid, id)`。
2. `TranslateTask()`：
   - 清空 storage，逐算子加载合成数据、`BeginOpGroup`/`Trans2CheckerParam`/`FinalizeOpGroup`、`MergeAll2AllVSendCountMatrix`、`SaveCheckerParam`；
   - 用 `TaskMetaTranslatorV3` 逐算子翻译，节点 ID 做全局偏移后拼到同一组 `translatedNodes_`/`translatedTaskQueues_`；
   - 对包含 `MODEL_EXEC` 或 SEND/RECEIVE 的设备按其原始提交顺序 `(pid, id)` 重排流内任务（只在同一进程内比较，不跨进程比较）。
3. `GenerateBigGraph()`：`CheckSlaveTaskQueue` → `GenGraph`（同样展开 AIV/CCU 子图、建同步边）→ `CompactSyncNodes()` 合并重复同步节点。
4. 可选导出大图 Graphviz `.dot`（受 `enable_dag_graphviz_dump` 控制）。
5. `SyncCheck()`：对整张跨算子大图执行 `CheckSyncResourceConflict`。
6. 当前大图路径的 `SingleTaskCheck()` / `MemConflictCheck()` / `SemanticCheck()` 返回 `HCCL_E_NOT_SUPPORT`（未实现）。

## 6.2 跳过/降级规则

| 情形 | 行为 |
|---|---|
| 所有 rank 均无 task，且满足 `rankSize == 1` 或 `inputSize==0 && outputSize==0` | `CanSkipNoTaskCheck`：跳过整轮校验并视为成功（打 WARN）；单算子记 `success`/`disable`，大图记成功 |
| 单算子 `enable_new_checker == false` | 不执行 V3 检查，算子状态 `disable`，打 SETTING_WARNING |
| 大图 `enable_big_graph_checker == false` | 不执行大图流程 |
| 任务元数据非法/过小、算子参数解析失败、图生成失败 | 返回错误，算子状态 `failed`（`CHECKER_RUNTIME_ERROR` / `GRAPH_*` 等错误码） |
| 64bit/PROD reduce 且无 AIV reduce 任务 | 语义校验跳过（其余检查照常） |
| 从流包含 `AIV_GRAPH` | 跳过从流结构检查 |
| `HCCLVM_TOPO_TYPE=HF` | 跳过从流首尾 WAIT/RECORD 校验 |
| 零长度切片 | 单任务越界检查放行（不占内存） |
| inplace alias（同物理区间 src==dst） | 仅 WARN 不报错 |
| CCU trace 同独立地址区间 src==dst | 仅 WARN 不报错 |

## 6.3 插件进程与结果输出

- `RunCheckerImpl` 初始化 `StorageManager`、`SettingManager`、`DumpManager`、`DumpV3Manager`、`DumpRunManifest`、CCU 资源统计收集器（`CcuResourceStats::Collector`）。
- 加载 `LoadOpTaskFile` 和全局资源（CCU channel / half RTT / instrRes；instrRes 解码入 storage 后立即释放原始大表）。
- 若开启大图：先 `ProcessBigGraph`，记录 `big graph checker` 结果。
- 若开启单算子：`LoadOpExecutionKeys` 遍历每个算子执行记录，`LoadOpExecutionByKey` → `CheckOneOp`，收集每个算子的状态。
- DFX：
  - 每个算子结束可 flush `ValidationIssueRecorder` 和 `DumpRunManifest`；
  - `enable_ccu_resource_stats_dump` 时 run 末尾生成 `ccu_resource_stats.csv`（per-op 统计，A6 无 GSA 列置 NA）；
  - `enable_dag_graphviz_dump` 时导出任务图 `.dot`（文件名 `TaskGraph_YYYYMMDDHHMMSS.dot`，日志 `[GraphvizDot]`）。
- 最终向日志与终端输出结果表：
  - 单算子表：`commName | commHash | opIter | checker`，状态 `success/failed/disable/not_executed`；
  - 大图表：`big graph checker | success/failed/...`；
  - 汇总行：`[CHECKER_RUN_SUMMARY] All Success (Total Op: N, Big Graph: M)` 或 `Failed (...)`。
- 任何退出路径都保证打印 `[HCCL_VM_PLUGIN_RUN_FINISHED] plugin=@checker`，交互终端空闲时补回 `(hvm)$>` 提示符。

## 6.4 错误码总表

| 范围 | 错误码 | 含义 |
|---|---|---|
| 1xx 图结构 | 101 `GRAPH_TRANSLATE_FAILED` | task meta 翻译成图节点失败 |
| | 102 `GRAPH_DEADLOCK` | 图死锁/拓扑排序失败 |
| | 103 `GRAPH_UNMATCHED` | 同步配对失败 |
| | 104 `GRAPH_MEMBER_MISSING` | 通信成员缺失 |
| | 105 `GRAPH_STRUCTURE_INVALID` | 图结构非法（如节点/边缺失、compact 失败） |
| | 106 `GRAPH_SNAPSHOT_MISMATCH` | 快照不匹配 |
| | 107 `GRAPH_RESOURCE_NOT_FOUND` | 资源未找到 |
| | 108 `GRAPH_REGISTER_UNINITIALIZED` | 寄存器状态未初始化 |
| | 109 `GRAPH_OUT_OF_RANGE` | 越界 |
| | 110 `GRAPH_ADDRESS_INVALID` | 地址非法 |
| | 111 `GRAPH_UNSUPPORTED` | 不支持 |
| | 112 `GRAPH_REMOTE_RANK_MISMATCH` | 跨 rank 不匹配 |
| | 113 `GRAPH_LOOP_MERGE_ERROR` | CCU loop 合并失败 |
| 2xx 单任务 | 201 `SINGLETASK_SLICE_INVALID` | 切片非法 |
| | 202 `SINGLETASK_SLICE_CONFLICT` | 任务内切片重叠 |
| | 203 `SINGLETASK_SLAVE_STREAM_INVALID` | 从流结构非法 |
| 3xx 内存冲突 | 301 `MEMCONFLICT_DAG_INVALID` | DAG 节点/边非法 |
| | 302 `MEMCONFLICT_DETECTED` | 并发内存访问冲突 |
| 4xx 语义 | 401 `SEMANTIC_BUFFER_EMPTY` | 目标无语义信息 |
| | 402 `SEMANTIC_GAP` | 输出覆盖缺头/断裂/缺尾 |
| | 403 `SEMANTIC_REDUCE_ERROR` | reduce 目标未预填或非法 |
| | 404 `SEMANTIC_SIMULATE_FAILED` | 模拟执行失败 |
| | 405 `SEMANTIC_FINAL_CHECK_FAILED` | 最终校验失败 |
| | 406 `SEMANTIC_FINAL_MISSING` | 输出缺失 |
| | 407 `SEMANTIC_FINAL_SRC_ERROR` | 输出来源错误 |
| | 408 `SEMANTIC_FINAL_SIZE_ERROR` | 输出大小错误 |
| | 409 `SEMANTIC_FINAL_REDUCE_ERROR` | 输出 reduce 属性错误 |
| 5xx DFX | 501 `DUMP_FAILED` | dump 失败 |
| 6xx 同步 | 601 `SYNC_DAG_INVALID` | 同步 DAG 非法 |
| | 602 `SYNC_RESOURCE_CONFLICT` | 同步资源冲突 |
| 9xx 运行时 | 901 `CHECKER_RUNTIME_ERROR` | 运行时错误 |
| | 902 `SETTING_WARNING` | 配置告警（如单算子 checker 关闭） |
