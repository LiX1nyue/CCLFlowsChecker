# 5. 语义校验规则

实现：`task_graph_generator_v3/task_graph_semantic_check_v3.cc`（各算子期望在 `framework/semantics_check/`），入口 `CheckSemantics(start, stats)`。错误码：401 `SEMANTIC_BUFFER_EMPTY`、402 `SEMANTIC_GAP`、403 `SEMANTIC_REDUCE_ERROR`、404 `SEMANTIC_SIMULATE_FAILED`、405 `SEMANTIC_FINAL_CHECK_FAILED`、406 `SEMANTIC_FINAL_MISSING`、407 `SEMANTIC_FINAL_SRC_ERROR`、408 `SEMANTIC_FINAL_SIZE_ERROR`、409 `SEMANTIC_FINAL_REDUCE_ERROR`。

## 5.1 核心数据结构：BufferSemantic

```cpp
BufferSemantic = {
  startAddr,        // 段起始地址
  size,             // 段长度
  srcBufs,          // std::set<SrcBufDes>{deviceId, bufType, srcAddr} 数据来源集合
  isReduce,         // 是否经历 reduce 合并
  reduceType,       // SUM/MAX/MIN/PROD...
  reduceOrderExpr,  // 归约顺序表达式（可选 order 检查用）
  aivCommInfoPreset // 是否为录制窗口外预置内容（来源不可知）
}
```

采用**区间分段 + 按需切分 + 相同语义相邻合并**的稀疏表示：

- `BufferSemanticMap = std::map<uint64_t, BufferSemantic>`，按 `startAddr` 有序存放互不重叠的语义段。
- 分表规则（`GetBufferSemanticMap`）：
  - INPUT/OUTPUT/CCL 等全局物理内存：按 `deviceId` 共用一张**绝对物理地址**语义表（inplace 别名天然可见）。
  - `MS_CCU`：按 `MsKey{deviceId, msId=address/4KB, batchIndex}` 分桶，区分不同 batch item 复用同一 MS。
  - `AIV_UB` / `AIV_COMM`：按 `AivMemoryKey{deviceId, memType, aivUbIdx(launchIdx<<32|blockId), batchIndex, isBatchUB}` 分桶；`AIV_COMM` 不区分 launch/block。
- 写入前在目标区间起点/终点调用 `SplitBufferSemantic` 切开旧段；`ApplyOverrideSemantics` 删除被覆盖区间后插入源映射语义；`ApplyReduceSemantics` 则追加来源。
- 写完后 `MergeAdjacentBufferSemantics` 若能合并则合并：地址连续、`isReduce`/`reduceType`/`reduceOrderExpr`/`aivCommInfoPreset` 相同，且 `srcBufs` 一一对应且源地址连续（`lhs.srcAddr + lhs.size == rhs.srcAddr`）。
- 映射到目标时（`BuildDstSemanticFromSrc`）按源切片内非负偏移换算目标地址，源 `srcBufs` 地址同步平移。搬运不改变“内容是否可知”：源是 `aivCommInfoPreset`，目的也标为 preset 且 reduceOrder 失效。

## 5.2 初始状态

- `CmdType == BATCH_SEND_RECV`：每个设备的所有注册输入 buffer 都初始化为自己的 INPUT 来源语义。
- 其他算子：
  - 每个 rank/device 的 INPUT 缓冲区 `[inputBase, inputBase+inputSize)` 初始化为来源 `{deviceId, INPUT, inputBase}`（切片偏移随 `srcAddr`）。
  - 例外：`BROADCAST` 和 `SCATTER` 只有 `root` rank 初始化 INPUT 语义。
  - OUTPUT/CCL 初始为空。
- `InitState` 依据 `CheckerParam` 计算 dataSize/outputSize（`CalcDataSize` / `CalcInputOutputSize`，V/All2All/sendRecvPairs 等各有描述符），并解析每个设备的 INPUT/OUTPUT/CCL 缓冲基址与大小。

## 5.3 模拟执行

按**拓扑序**（DAG 依赖）遍历节点，仅数据类节点（`TRANS_MEM` / `BATCH_TRANS_MEM` / `REDUCE` / `BATCH_REDUCE`）执行语义传播，其余节点跳过。每个节点展开为若干操作对 `(src → dst)`：

| TaskType | 操作类型 | 行为 |
|---|---|---|
| `TRANS_MEM` / `BATCH_TRANS_MEM` | overwrite | 先删目标区间原有语义，再将源语义复制到目标对应区间 |
| `REDUCE` / `BATCH_REDUCE` | reduce | 要求目标区间已预填满语义，缺失报 `SEMANTIC_REDUCE_ERROR`；将新来源追加进 `srcBufs` 并置 `isReduce=true`、`reduceType=算子 reduceType` |

关键细节：

- **批量任务快照**：`SimulateTask` 先对所有 pair 调用 `LoadSliceOpPairSrcSemantics` 取出源语义快照（`PreparedSliceOpPairV3`），再统一 `ApplyPreparedSliceOpPair` 写回，避免同一 batch 内后一个 pair 读到前一个 pair 刚写出的结果。
- **DFX 计数内存**（`memType == SCRATCH` 且 src/dst 都是 SCRATCH）整对跳过，不参与语义模拟。
- **AIV 预置区**：对 `AIV_COMM`，缺失生产者但区间应被覆盖的部分可补标 `aivCommInfoPreset`（内容不可知但覆盖成立），不计为语义缺失；在最终报告里单独统计，并在 reduce order 检查时作为信息缺口跳过。
- **Reduce 顺序检查**（可选，`ShouldEnableReduceOrderCheck` 门禁开启时）：
  - 每个 reduce 语义段记录结合顺序表达式 `reduceOrderExpr`（叶子/归约树）。
  - `BATCH_REDUCE`/`BATCH_TRANS_MEM` 不同 batch 组覆盖同一目标区间且无编码顺序时，报 `INCOMPLETE`（拒绝臆造顺序）。
  - 最终校验各 rank OUTPUT 的归约树是否与算子期望一致（如确定性级别/数据量门禁），检查失败返回错误；信息不足则 `INCOMPLETE`。

## 5.4 最终 OUTPUT 校验

`CheckFinalOutput` 根据 `param.cmdType` 分派到对应 checker，逐设备检查其 OUTPUT 窗口（按 `bufferLayouts` 的 OUTPUT 基址和大小裁剪语义段）：

| 算子 | OUTPUT 期望 |
|---|---|
| AllReduce | 每个 rank OUTPUT 的每段来源包含全部 rank 的 INPUT 对应偏移，reduceType 匹配，`srcBufs.size()==rankSize` |
| AllGather | 每个 rank OUTPUT 按 rank 顺序拼接所有 rank 的 INPUT |
| AllGatherV | 同 AllGather，但各 rank 贡献长度不同（按 `vDataDes`） |
| ReduceScatter | 每个 rank OUTPUT 是全局 reduce 后属于本 rank 的分片 |
| ReduceScatterV | 同 ReduceScatter，各 rank 分片大小不同（按 `vDataDes`） |
| Send/Recv | 目标 rank OUTPUT 等于源 rank INPUT（按 `sendRecvPairs` 单源无 reduce） |
| BatchSendRecv | 多对 Send/Recv 同时进行，每个目的 OUTPUT 等于对应源 INPUT |
| Broadcast | 所有 rank OUTPUT 等于 root rank INPUT（单源无 reduce） |
| Reduce | 只有 root rank OUTPUT 是全部 rank INPUT 的 reduce 结果 |
| Scatter | root 的各段 INPUT 分发到对应 rank OUTPUT |
| All2All / All2AllV / All2AllVC | 每个 rank 的 OUTPUT[i] 等于 rank i 的 INPUT 中属于本 rank 的对应偏移段（按 `all2AllDataDes`） |

公共校验逻辑（`CheckBufSemantics` 等）：

1. **覆盖完整性**：检查目标窗口 `[base, base+size)` 内语义段首尾相接、不缺失开头（缺头）、不中间断裂（缺段）、不提前结束（缺尾），错误码 `SEMANTIC_GAP` / `SEMANTIC_FINAL_MISSING`；空语义表报 `SEMANTIC_BUFFER_EMPTY`。
2. **来源正确性**：逐段核对 `srcBufs` 的来源 rank/设备集合、buffer 类型（应为 INPUT）、源地址偏移以及大小，不符报 `SEMANTIC_FINAL_SRC_ERROR` / `SEMANTIC_FINAL_SIZE_ERROR`。
3. **Reduce 正确性**：对需要 reduce 的算子，核对每段 `isReduce` 与 `reduceType` 及来源数量，不符报 `SEMANTIC_FINAL_REDUCE_ERROR`；多余段（输出窗口之后的语义）也会被提示。

## 5.5 语义失败的两类根因

- **数据缺失**（缺头、断裂、缺尾、目标为空）：任务编排中缺少搬运/写入。
- **数据来源错误**（已写满但 rank/偏移/reduce 类型不符）：检查 src/dst 地址与 reduceOp。

## 5.6 语义校验的特殊跳过/降级

- `IsReduceSemanticBlindSpotOp`：reduce 族算子（AllReduce/Reduce/ReduceScatter/ReduceScatterV）且数据类型为 64bit（int64/uint64/fp64）或 `reduceType == PROD`，并且图中没有 AIV 合成的 `REDUCE/BATCH_REDUCE` 任务时——该场景归约由 AICPU 内联完成、任务图无归约节点，语义校验会误报“来源不足”，因此跳过语义校验（日志 `[SemanticCheckSkip]`）；单任务内存/同步资源/内存冲突检查仍照常执行。
- 若 AIV Reduce64 生成了 `REDUCE/BATCH_REDUCE` 节点（`HasAivReduceTask`），语义校验继续执行。
- 未支持的 `cmdType` 在最终校验返回 `HCCL_E_NOT_SUPPORT` 并打 WARN。
