# 4. 并发内存冲突校验

实现：`task_graph_generator_v3/task_graph_mem_conflict_v3.cc`（可达性：`task_graph_reachability_v3.cc` / `task_graph_reachability_shard_v3.cc`），入口 `CheckDataMoveTaskMemConflict(start, queueEntryFlags, stats)`，错误码 `MEMCONFLICT_DAG_INVALID(301)` / `MEMCONFLICT_DETECTED(302)`。

## 4.1 冲突判定标准

两个内存访问类任务节点同时满足以下三点即判定内存冲突：

1. **可能并发执行**：任务图中两节点之间不存在任何方向的路径（互相不可达）。
2. **访问的内存地址区间重叠**（同一 `MemoryKey = {deviceId, memType, aivUbIdx}` 下）。
3. **至少一方是写操作**。

结果：并发读写或并发写写同一区间，内存值不确定，报 `MEMCONFLICT_DETECTED`。

## 4.2 数据访问收集

- 只处理数据搬运类节点（`TRANS_MEM` / `BATCH_TRANS_MEM` / `REDUCE` / `BATCH_REDUCE` 等，按其 src/dst 切片生成 `MemoryAccess{key, start, end, kind(READ/WRITE), nodeId}`）：
  - 源切片为 READ，目标切片为 WRITE。
- 访问按 `MemoryKey`（deviceId、memType、AIV UB 的 `aivUbIdx`）分桶，不同内存类型/设备互不干扰。
- 空子节点等结构问题报 `MEMCONFLICT_DAG_INVALID`；非法切片延续单任务校验的错误码 `SINGLETASK_SLICE_INVALID`。

## 4.3 扫描算法（不漏报、降复杂度）

按内存桶分别做扫描线：

1. 将桶内访问按 `start`（再按 end/nodeId/kind）排序。
2. 维护“当前仍活跃的访问集合”，用按 `end` 排序的 `multiset` 过期清理 `end <= current.start` 的访问。
3. 对每个当前访问，仅与活跃集合中**区间重叠且至少一方为写**的访问形成候选对：
   - 读写/写写重叠才可能是冲突；读读重叠忽略。
   - 候选对包含当前节点与历史节点、重叠区间等信息。
4. **同队列剪枝**：`queueEntryFlags` 标记任务队列原始节点（非 0 表示原始队列任务，展开内部节点为 0）。若候选对两端都是原始队列任务且位于同一 rank 同一 stream，构图时相邻任务已有顺序边（或由队列顺序保证有序），直接剪枝，免去可达性判定；内部节点不剪枝。
5. 候选去重：按无序节点对 `(minId, maxId)` 去重，同一对节点只判定一次可达性。
6. 仅当确实存在候选重叠对时，才懒构建可达性闭包（稠密矩阵或分片版本，视图规模）：
   - `CanRunInParallel(nodeA, nodeB)`：任一方向可达则有序、不算冲突；两向均不可达才是并发。
   - 首个并发且重叠（且至少一写）的候选对即报 `MEMCONFLICT_DETECTED`，日志给出冲突内存、重叠区间和两条任务详情。
- 统计项包括 nodeCount、dataTaskNodeCount、accessIntervalCount、memoryBucketCount、overlapCandidatePairCount、sameStreamPrunedPairCount、duplicatePairPrunedCount、orderedCandidatePairs、parallelCandidatePairs 等。
- 大规模场景可能按卡/分片并行执行可达性计算，线程数按主机空闲线程估算。

## 4.4 日志示例

```text
[ErrorCode: 302] Two tasks may access the same memory range in parallel, and at least one access is a write.
  Conflict memory : rank 0 OUTPUT
  Overlap range    : [0x0,0xc80)
  Conflict task 1:
    node 17, action=write
    ...
  Conflict task 2:
    node 23, action=write
    ...
```
