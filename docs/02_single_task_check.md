# 2. 单任务校验规则

实现：`task_graph_generator_v3/task_graph_single_task_check_v3.cc`。

## 2.1 校验范围

`CheckTaskMem(start, stats)` 先 BFS 遍历从主 `START` 可达的全部节点（去重），再逐节点执行 `CheckDataMoveTaskMem(node)`。该阶段只看单个任务自身的 src/dst 描述是否合法，不依赖拓扑序和跨节点语义。

## 2.2 单个 MemSlice 校验 `CheckSingleSlice`

`MemSlice = { deviceId(rank/设备), memType, rawAddr/offset, len }`，区间为半开区间 `[MemoryBegin(), MemoryBegin()+len)`。

规则：

1. `deviceId != INVALID_DEVICE_ID` 且 `memType != INVALID`。
2. 必须具有有效内存地址（`HasMemoryAddress()`）。
3. 地址溢出：`len <= UINT64_MAX - MemoryBegin()`，否则报 `SINGLETASK_SLICE_INVALID`。
4. 按 `memType` 分别处理：
   - `MS_CCU`：不做地址空间上界检查（CCU 复用的 MS 缓冲）。
   - `AIV_UB` / `AIV_COMM`：检查 `offset + len` 不溢出；若配置了上界尺寸（`g_checkerAivUbBufferSize` / `g_checkerAivCommInfoSize` 非 0），要求 `offset + len <= boundSize`。
   - 全局物理内存类型（`IsGlobalPhysicalMemoryType`，如 INPUT/OUTPUT/CCL 等按绝对地址管理的类型）：
     - 零长度切片直接放行；
     - 非零长度要求 `[MemoryBegin(), MemoryBegin()+len)` 完整落在该设备已注册缓冲区内（`StorageManager::IsMemRangeRegistered`，按通信域名/hash/opIter 查布局，解析不到 commName 时回退当前算子组）。
   - 其他不支持的 `memType` 报错（`HCCL_E_NOT_SUPPORT`）。

## 2.3 任务内区间重叠校验 `CheckTwoSliceOverlap`

1. `deviceId` 不同或任一 `len == 0`：不冲突。
2. 双方都是全局物理内存类型（`IsGlobalPhysicalMemoryType`）时，按**绝对物理地址**比较（因为 INPUT/OUTPUT/CCL 可能是同一物理 buffer 的不同逻辑视图）：
   - 区间完全相同：视为 inplace alias，只打 WARN，不报错；
   - 部分重叠：报 `SINGLETASK_SLICE_CONFLICT`。
   - 绝对区间不相交：即使逻辑类型不同也不再比较。
3. 非全局物理内存类型：只有 `memType` 相同时才比较；地址溢出则报错。
4. CCU trace 节点（`HasCcuTrace()`）在自身独立地址空间内允许 src 与 dst 区间完全相同（打 WARN）。
5. 同一 `(deviceId, memType)` 下两个区间相交（`lhs.start ∈ [rhs.start, rhs.end)` 或反向）即报 `SINGLETASK_SLICE_CONFLICT`。
6. 不同 `memType` 视为相互独立的地址空间。

## 2.4 各任务类型的附加规则

### TRANS_MEM（单对搬运）

- `BuildMemSliceList` 收集 src/dst 切片并分别做 `CheckSingleSlice`。
- 源/目标区间不重叠（见 2.3）。
- 覆盖大小关系：按 `{deviceId, memType}` 统计区间并集（普通内存取区间并集；`MS_CCU` 按出现次数累加长度），检查 `dstSize == 0` 时 `srcSize` 必须为 0，否则 `srcSize % dstSize == 0`（源数据大小须为目标大小的整数倍）；允许一个源切片复制多份到多个目标。
- 若存在 `merged` 切片（用于批量合并表示），同样校验合法性及 src/dst 重叠。

### BATCH_TRANS_MEM（批量搬运）

- `srcs.size() == dsts.size()`，否则报 `SINGLETASK_SLICE_INVALID`。
- 逐对检查 `CheckSingleSlice(src)`、`CheckSingleSlice(dst)`，并要求源、目标长度**一一相等**（`CheckSliceLenEqual`）。
- 对 `mergedSrcs` / `mergedDsts`：先按四元组去重，再检查每个切片合法，并对所有 `mergedSrc × mergedDst` 做重叠检查（batch 节点内部不允许自冲突）。

### REDUCE（单组规约）

- src 与 dst 切片均需通过 `CheckSingleSlice`，src/dst 之间不得重叠（`CheckTwoSliceOverlap`）。
- 通过覆盖统计检查：源侧总覆盖量与目标侧覆盖量的关系满足 `CheckCoverageMultiple`（目标为空则源也必须为空，否则源大小须为目标大小的整数倍）。

### BATCH_REDUCE（批量规约）

- `srcGroups` 与 `dsts` 数量相等，且不能为空（`SINGLETASK_SLICE_INVALID`）。
- 每组 `srcs` 至少一个源；每个 dst 和每个 src 通过单切片检查。
- 同组内每个 `src` 与对应 `dst` 检查 `CheckTwoSliceOverlap`。
- 对原始 src/dst 组统计覆盖大小，检查 `CheckCoverageMultiple`（源总覆盖量须为目标总覆盖量的整数倍）。

### AIV 同步节点

- `AIV_SEND_FLAG` / `AIV_RECV_FLAG` 额外检查其 `commInfoOffset` 落在 `AIV_COMM` 缓冲区范围内（`CheckAivCommInfoSyncNodeMem`），否则 `SINGLETASK_SLICE_INVALID`。

### 从流结构

见 `01_pipeline_and_graph.md` 1.4 节（`CheckSlaveTaskQueue`，错误码 `SINGLETASK_SLAVE_STREAM_INVALID`）。

## 2.5 涉及错误码

| 错误码 | 含义 |
|---|---|
| 201 `SINGLETASK_SLICE_INVALID` | 切片描述非法（无效 rank/type、无地址、溢出、越界、长度不匹配、数量不匹配等） |
| 202 `SINGLETASK_SLICE_CONFLICT` | 同一任务内部切片区间重叠 |
| 203 `SINGLETASK_SLAVE_STREAM_INVALID` | 从流首尾结构非法 |
