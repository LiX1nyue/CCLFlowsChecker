# 3. 同步资源冲突校验

实现：`task_graph_generator_v3/task_graph_sync_conflict_v3.cc`，入口 `CheckSyncResourceConflict(start, stats)`，错误码 `SYNC_DAG_INVALID(601)` / `SYNC_RESOURCE_CONFLICT(602)`。

## 3.1 同步资源分类

`SyncResourceKind` 及资源键字段：

| 类型 | Post/发信号节点 | Wait/等信号节点 | 资源键 |
|---|---|---|---|
| `AICPU_NOTIFY` | `RECORD` | `WAIT` | notifyId（跨 rank 场景含 deviceId 等） |
| `CCU_CKE` | `RECORD` | `WAIT` | deviceId + dieId + ckeId + ckeBit 等 |
| `AIV_EVENT` | `AIV_SET_FLAG` | `AIV_WAIT_FLAG` | launchIdx + blockId + srcPipe + dstPipe + eventId 等 |
| `AIV_FLAG` | `AIV_SEND_FLAG` | `AIV_RECV_FLAG` | flagCell（ownerDevice、isSendRecv、commHash/opIter 或 launchIdx、commInfoOffset）+ flagValue |

## 3.2 基本建模步骤

1. `CollectOriginalNodes`：从 start BFS 收集所有可达节点（空子节点报 `SYNC_DAG_INVALID`）。
2. `BuildSyncPairs`：
   - 收集每个 Post 节点对应的所有资源；
   - 收集每个 Wait 节点消费的所有资源；
   - 对每个 Wait，如果它的父节点是投递相同资源的 Post，则记录配对 `(post, wait)`。
   - 一个 Post 可合法对应多个 Wait（如 AIV SendFlag 扇出），合法性/顺序留到后续校验。
3. `BuildCopiedGraph`：为同步配对分析构造“拷贝图”，Wait 节点拆成 `StartWait` 与 `ReceiveWait` 两个语义点（Wait 可以开始执行的时刻 / 等待资源已到达完成的时刻），其余节点为普通点；继承原图依赖。
4. 对每个 bucket 找出未配对的 Post（作为无 wait 的 pair），并在拷贝图上做拓扑排序；`ReachabilityChecker` 用拓扑序剪枝的可达性查询判断节点先后关系。
5. 按 Post（及 Wait）拓扑序对每个 bucket 中的 pair 排序，再校验。

## 3.3 AIV Flag（SendFlag/RecvFlag）专用规则 `CheckAivFlagBuckets`

AIV Flag 允许一个 SendFlag 扇出满足多个 RecvFlag，不能套用 1:1 规则。按 flag cell 聚合（不同 `flagValue` 看作同一 cell 的不同轮次）：

1. **配对校验**（针对有 Wait 的 bucket）：
   - 每个 `AIV_RECV_FLAG` 必须恰好匹配一个 `AIV_SEND_FLAG`；
   - 无匹配（unmatched consumer）报错；
   - 一个 RecvFlag 匹配多个 SendFlag（many-to-one）报错；
   - 整个 cell 中没有任何 RecvFlag 的 SendFlag 视为合法“仅生产”操作，跳过。
2. **跨组顺序**：把配对的 pair 按 Post 折叠成带 value 的组，按 Post 拓扑序排序：
   - 全局：每一已匹配组的 `ReceiveWait` 必须能到达下一组的 `Post`（不能先发下一轮再完成上一轮消费），否则报 one-to-many/many-to-one ordering conflict；
   - 同一 `flagValue` 内：上一组消费完成（`ReceiveWait`）必须能到达下一组各 `RecvFlag` 的 `StartWait`（扇出消费者依次启动），否则报 one-to-many ordering conflict；
   - 无 wait 的残留 Post 也必须排在上一已匹配组之后（`ReceiveWait → Post` 可达）。

## 3.4 通用 1:1 同步资源规则 `CheckBuckets`

对 `AICPU_NOTIFY`、`CCU_CKE`、`AIV_EVENT`：

1. 一个 Post 不能配多个 Wait（多对一非法）；一个 Wait 不能配多个 Post（多匹配非法），否则报 many-to-one。
2. 按 bucket 内 pair 的拓扑序检查前后顺序：上一轮消费者完成后才能发下一轮，即要求 `current.ReceiveWait` 可达 `next.Post`；否则报 one-to-many ordering conflict。
3. 一轮消费完成后下一轮消费者才可启动：要求 `current.ReceiveWait` 可达 `next.StartWait`；否则报 one-to-many ordering conflict。
4. 不可达表示图上无执行先后约束，可能并发使用同一同步资源或产生乱序，判冲突。

## 3.5 目的

发现同步资源的并发/乱序使用，例如：
- 两个 RECORD 复用同一 notifyId 却没有先后顺序；
- 一个 WAIT 匹配多个 RECORD；
- 上一轮 WAIT 尚未完成就复用了同一资源发出下一轮信号；
- AIV flag 扇出场景下多轮生产/消费顺序无法由 DAG 依赖保证。

对应日志会输出 `conflictType`（many-to-one / one-to-many）、资源描述及涉及的 Post/Wait 任务详情。
