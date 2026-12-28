# 7. FLOWS CSV 语义校验器设计方案

目标：在 `CCLFlowsChecker` 中提供一个独立的语义校验工具，输入为 PureCCL 生成的 flows CSV 与对应的输入 JSON（`PureCCL/examples/input/input1.json` 格式），输出该 CSV 对应算子的语义是否正确（PASS/FAIL/UNSUPPORTED）以及可定位的失败原因。

本文为完整目标设计，不是当前实现清单。当前实现采用 C++17 + Boost.PropertyTree（见 `README.md` 和 `软件设计文档.md`）。阶段 1 已校验解析后的流记录与双向依赖，尚未校验原始 JSON / CSV 格式；阶段 2 已实现环检测，阶段 3 已实现单流合法性检查，阶段 4 已实现基于 CSV 依赖图的并发访问冲突检查。阶段 5 按 CSV 顺序模拟，阶段 6 比对算子输出来源集合。下文相关章节保留为目标设计要求。

---

## 7.1 输入与对应关系

### 7.1.1 两个输入

1. **input JSON**（PureCCL 格式）
   - `cluster.server_list[].rankIds`：全局 rank → 设备/拓扑信息（可选校验，语义校验只关心 rank 是否合法）。
   - `ops[]`：算子列表，每项包含 `op`、`algorithm`（可省略）、`data_size`、`data_type`、`reduce_op`、`rankIds`。
2. **flows CSV**（PureCCL 输出）
   - 固定九列：`flow_id, task_type, src_rank, dst_rank, src_offset, dst_offset, datasize, deps, children`。
   - 兼容紧凑格式追加两列 `src_global_rank, dst_global_rank`（存在则校验/忽略，不影响九列语义）。
   - 一个 CSV 对应 `ops[]` 中的一个算子；PureCCL 的文件命名规则为 `op_<三位下标>_<op名>.csv`（如 `op_000_allreduce.csv`）。

### 7.1.2 算子绑定规则（CSV ↔ op）

优先级从高到低：

1. 命令行显式指定 `--op-index N`：使用 `ops[N]`；若文件名里带下标且与 N 不一致则报错。
2. 从 CSV 文件名 `op_(\d+)_<name>.csv` 推断下标：检查 `<name>` 与 `ops[N].op` 是否一致（忽略大小写/下划线差异，如 `reducescatter` 与 `reduce_scatter`）；不一致报错。
3. 若 `ops.size() == 1`，自动使用 `ops[0]`。
4. 其余情况（多算子且无法推断）报输入错误，要求显式 `--op-index`。

可选支持目录批量模式：扫描输出目录所有 `op_*_*.csv`，逐个按上述规则绑定并汇总结果。

---

## 7.2 总体校验流水线

```
读取 input JSON / flows CSV
  ↓
[阶段 1] 输入与 CSV 结构校验
  ↓
[阶段 2] 任务图（DAG）与依赖一致性校验
  ↓
[阶段 3] 单流合法性校验（rank / 偏移 / 长度 / 元素对齐 / 自重叠）
  ↓
[阶段 4] 并发访问冲突校验（同 rank 地址空间上无先后约束的读写）
  ↓
[阶段 5] 语义模拟（区间分段 + overwrite/reduce 传播）
  ↓
[阶段 6] 算子 OUTPUT 契约校验
  ↓
输出报告（PASS / FAIL / UNSUPPORTED + 诊断明细）
```

任何阶段发现致命错误即可提前终止（或按配置收集全部错误后汇总）；未被支持的算子或任务类型返回 `UNSUPPORTED`，不得当作 PASS。

---

## 7.3 阶段 1：输入与 CSV 结构校验

### 7.3.1 input JSON 校验

- 必须存在 `ops` 且能力范围内 `ops` 非空；选定 op 必须包含 `op`、`data_size`、`data_type`、`reduce_op`、`rankIds`。
- `rankIds`：非空、无重复、每个 rank 都能在 `cluster.server_list` 中查找到对应设备（与 PureCCL `loadinput` 的合法性约束一致）。
- `data_type`：必须在元素字节数白名单内（与 PureCCL `GetElementSize` 一致：`int8/uint8/fp8*/hif8/int16/uint16/fp16/bf16/bfloat16/int32/uint32/fp32/float/int64/uint64/fp64/double`）。
- `data_size > 0` 且 `data_size % elem_size == 0`。
- `reduce_op`：若算子为规约族（allreduce/reduce/reducescatter 等）必须为 `sum/prod/min/max` 之一。
- 当前 PureCCL `OpTask` 没有 `root` 字段：涉及 root 的算子（broadcast/reduce/scatter）在方案中标记为“需要扩展输入字段”，缺 root 时返回 UNSUPPORTED/输入错误，不猜测默认值。

### 7.3.2 CSV 结构校验

错误码类别建议：`E_CSV_*`。

- 表头必须包含九列，列顺序与命名严格匹配（允许末尾两列 global rank）；缺列、多出未知列、空文件报错。
- 每条数据行字段数匹配；`flow_id`、`task_type` 非空；`flow_id` 全局唯一（含拆片 ID 原样唯一）。
- 数值列解析：`src_rank/dst_rank` 为非负整数；`src_offset/dst_offset/datasize` 为非负整数；禁止负数/溢出/非法字符。
- `task_type` 白名单：
  - 数据面：`TRANS_MEM`、`REDUCE`（v1 支持）；`BATCH_TRANS_MEM`、`BATCH_REDUCE`（识别但标记 UNSUPPORTED，除非后续定义 batch 展开格式）。
  - 控制面：`RECORD`、`WAIT`、`SYNC_STREAM`（不做数据语义，校验基本结构后跳过；允许 rank/offset 为空）。
  - 其他值报错。
- `deps` / `children`：空串表示无边；否则按 `;` 分隔，去空白；每项必须是已存在的 `flow_id`；不得重复、不得自引用。
- **双向一致性**：若 A 的 children 含 B，则 B 的 deps 必须含 A，反之亦然；缺失报 `E_DEP_ASYMMETRY`。
- 紧凑格式 `src_global_rank/dst_global_rank`：若非空，必须与 `src_rank/dst_rank` 一致或在同一次 rank 映射表中可解释；不一致报错（或按映射表校验，默认要求一致）。

---

## 7.4 阶段 2：任务图（DAG）校验

- 用 `deps`（或 `children`）建图，Kahn/DFS 拓扑排序。
- 存在环 → `E_DAG_CYCLE`（语义无法确定）。
- 孤立节点允许（无依赖），只要无冲突。
- 节点顺序语义：拓扑序是唯一的“可能执行顺序集合”；模拟时使用任一拓扑序并保证结果与顺序无关（见阶段 4：对同一内存有冲突的节点必须存在 happens-before 路径，否则直接判冲突，不依赖偶然拓扑序）。
- 控制面节点参与拓扑顺序但不产生内存语义，可透传。

---

## 7.5 阶段 3：单流合法性校验

对每个数据面 flow（`TRANS_MEM` / `REDUCE`）：

- `src_rank`、`dst_rank` 必须属于当前 op 的 `rankIds`。
- `datasize > 0`（`SYNC_STREAM` 除外）。
- 源区间 `[src_offset, src_offset+datasize)` 与目标区间 `[dst_offset, dst_offset+datasize)` 必须落在 `[0, data_size)` 内（uint64 溢出检查）。
- **元素对齐**：`datasize % elem_size == 0`，且 `src_offset % elem_size == 0`、`dst_offset % elem_size == 0`（字节级偏移未按元素对齐时归约语义无定义，报 `E_ALIGNMENT`）。
- 同一流内自重叠：
  - `src_rank == dst_rank` 且源/目标区间完全相同时：允许（no-op 或 in-place），记 WARN。
  - `src_rank == dst_rank` 且源/目标部分重叠：报错 `E_FLOW_OVERLAP`（语义依赖重叠拷贝未定义；与 hccl_vm 单任务重叠规则一致）。
  - 跨 rank 地址空间独立，不比较重叠。
- `REDUCE` 额外要求：op 的 `reduce_op` 合法；后续模拟时目标区间必须已预填。

---

## 7.6 阶段 4：并发访问冲突校验（可选但建议启用）

目的：PureCCL 依赖只按“每个 rank 最近一条流”建立；若算法/CSV 构造导致同一 rank 上两条存在读写重叠的流之间在 DAG 中没有先后路径，则执行顺序不确定，语义不唯一。

规则（与 hccl_vm 内存冲突判定一致）：

- 将每条数据面 flow 拆成内存访问：
  - 源区间（在 `src_rank` 上）为 READ；
  - 目标区间（在 `dst_rank` 上）为 WRITE（`REDUCE` 同时是读+写目标区间）。
- 按 `(rank, memory)` 分桶（PureCCL 每个 rank 只有一块逻辑缓冲 `[0,data_size)`，所以按 rank 分桶）。
- 对同桶内区间重叠、且至少一方为写的两条流：
  - 若 DAG 中存在任一方向路径（一条必须先于另一条）→ 合法；
  - 若互相不可达（可能并发）→ 报 `E_MEM_CONFLICT`，给出两条 flow_id、重叠区间、读写类型。
- 读读重叠忽略；同一流自身的读写由阶段 3 处理。
- 优化：区间扫描线 + 候选去重 + 拓扑序可达性查询，仅在发现重叠候选时才做可达性判定。

---

## 7.7 阶段 5：语义模拟

### 7.7.1 内存模型

PureCCL 输入只有一个 `data_size`，没有 INPUT/OUTPUT/CCL 多缓冲区和物理地址布局，因此采用简化模型：

- 每个 rank 有一块逻辑内存 `[0, data_size)`；
- 初始状态：每个 rank 的 `[0, data_size)` 全部来自自己的输入，语义为：
  `src = {(rank, input_offset = offset)}`（逐元素/逐字节对应的原始来源坐标）；
  所有输出缓冲视图与输入缓冲视图合一（in-place 自然可见）。
- 内存单元按 `elem_size` 对齐的元素或字节区间管理；实现建议以字节区间分段，但所有边界都落在元素边界上。

### 7.7.2 语义表示：区间分段 + 按需切分 + 相邻合并

与 hccl_vm checker 的 `BufferSemanticMap` 同构：

```
Segment = {
  start, size,
  sources: set<(src_rank, orig_offset)>,  // 该区间每个元素/字节的原始输入来源坐标
  is_reduce: bool,
  reduce_op: sum/prod/min/max/None
}
```

- 每个 rank 维护有序 map：`start -> Segment`，段内语义均匀，段间不重叠。
- 写入前在目标区间 `dst_offset`、`dst_offset+datasize` 处切分旧段；删除被覆盖目标区间；写入新段；相邻段若来源连续且属性一致则合并（来源坐标满足 `lhs.orig_offset + lhs.size == rhs.orig_offset`）。
- 为支持来源坐标逐元素追踪，可把 sources 理解为“来源坐标随偏移线性平移”：段内偏移 `d` 的原始来源是 `(rank, base_orig_offset + d)`，从而只需存基准坐标，类似 hccl_vm 的 `ShiftSourceAddresses`。
- 也可以先按所有流的 src/dst 端点及期望输出窗口做一次边界收集，把内存划分成若干原子区间（element 粒度），在原子区间上传播 `{sources, is_reduce}`；这等价于“按需切分的离线离散化”。推荐在线切分+合并，避免节点数爆炸。

### 7.7.3 两类数据操作的语义

| task_type | 语义 | 规则 |
|---|---|---|
| `TRANS_MEM` | overwrite | 先取源区间语义快照（处理同流原地/重叠），对目标区间：清除旧语义，按相对偏移映射复制源语义（来源坐标保持为原始输入坐标，不改变）；`is_reduce/reduce_op` 继承源语义 |
| `REDUCE` | reduce | 要求目标区间每个原子单元都已存在语义（被预填），否则报 `E_REDUCE_TARGET_EMPTY`；将源快照来源合并进目标来源集合（去重），置 `is_reduce=true`、`reduce_op = op.reduce_op`；若已有段 `is_reduce` 且 `reduce_op` 不一致则报 `E_REDUCE_TYPE` |

- 每条 flow 处理时先读取源语义快照再写目标，避免同流内后写影响前读；批量任务未来若引入也按“先全部取源快照，再统一写回”处理。
- DAG 拓扑序模拟：控制面节点跳过；对无依赖冲突的区间，模拟结果应与拓扑序无关。
- 规约来源去重语义与 hccl_vm 一致（`srcBufs` 为集合）：同一输入来源重复参与不增加集合大小；最终契约校验要求来源集合等于期望集合，因此重复 + 缺失会因集合不完整而报错。若需更强“每个来源恰好一次”检查，可额外维护出现次数（方案预留开关，默认按集合语义以对齐 hccl_vm）。
- 若 CSV 中出现 `REDUCE` 但 op 的 `reduce_op` 非法/为空：报输入错误。
- `BATCH_*`：当前 PurityCCL 未定义批量分组列，v1 标 UNSUPPORTED；后续可扩展为把节点内多组 src/dst 按批次展开为多条原子操作。

---

## 7.8 阶段 6：算子 OUTPUT 契约校验

根据 `ops[op_index]` 生成期望语义，并与模拟后的最终内存比较。比较是**窗口级 + 分段级**：

- 先检查期望输出窗口是否被完整覆盖：缺头、中间断裂、缺尾分别报错（`E_OUTPUT_GAP`），覆盖超出窗口/重复覆盖不直接算错，但按窗口裁剪后比较。
- 再对窗口内每个语义段核对：
  - `sources` 集合是否等于期望来源集合（rank 集合 + 每个 rank 对应的原始输入偏移）；
  - `is_reduce` 与 `reduce_op` 是否符合期望；
  - 段大小/偏移映射是否正确。
- 错误日志包含：rank、窗口区间、期望来源与实际来源、首个不匹配偏移、涉及 flow_id 链（可选回溯）。

### 7.8.1 各算子期望（v1 范围）

令 `n = rankIds.size()`，`E = elem_size`，`D = data_size`，`chunk = D / n`（要求 `D % (n*E) == 0`，否则算子本身不可按等分语义校验）。

1. **allreduce**（`rank_count >= 2`）
   - 每个 rank 的逻辑缓冲 `[0, D)` 最终语义：
     - 对每个元素/字节偏移 `o ∈ [0, D)`，来源集合应为 `{(r, o) | r ∈ rankIds}`；
     - `is_reduce = true`，`reduce_op = op.reduce_op`。
   - `rank_count == 1`：期望保持自身输入（来源 `{(r, o)}`，不要求 `is_reduce`）。
2. **reducescatter / reduce_scatter**
   - 每个 rank `r`（在 `rankIds` 中的下标为 `i`）的输出分片为 `chunk = D/n` 字节：
     - 来源：对分片内偏移 `x ∈ [0, chunk)`，期望来自所有 rank 在偏移 `i*chunk + x` 的输入，即 `{(rk, i*chunk + x) | rk ∈ rankIds}`，且 `is_reduce=true`、`reduce_op=op.reduce_op`。
   - **输出布局约定**（PureCCL 只有一个数据缓冲区、无独立 output offset 字段）：
     - 默认采用 **in-place 分片布局**：rank `i` 的输出位于本 rank 缓冲 `[i*chunk, (i+1)*chunk)`（即数据留在自己的分片位置）；
     - 提供可选布局：`compact`（输出位于 `[0, chunk)`）或 `auto`（接受上述任一种，或两者分别校验通过即可）；
     - 设计上把布局作为校验配置项，默认 `inplace` 并在报告中明确说明。
3. **allgather**
   - 每个 rank 的 `[0, D)` 输出为按 `rankIds` 顺序拼接的各 rank 输入分片（`chunk = D/n`）：
     偏移 `k*chunk + x` 的来源为 `(rankIds[k], x)`，`is_reduce=false`。
4. **alltoall**
   - 采用 out-of-place 布局：输入位于 `[0, D)`，输出位于 `[D, 2D)`；令 `chunk = D / n`，输出窗口为 `[D, 2D)`，按 `rankIds` 下标顺序分块，第 `k` 块来自 `rankIds[k]` 的输入第 `i` 块（偏移 `i*chunk + x`）；
   - 输出每段必须恰好有一个来源，不允许归约合并。
5. **allgatherv / reducescatterv / alltoallv / alltoallvc**
   - PureCCL 当前 `OpTask` 没有 counts/displs 等描述符，无法确定期望布局；v1 返回 UNSUPPORTED，待输入 JSON 扩展后支持。
6. **broadcast / reduce / scatter**
   - 当前 input JSON 无 `root` 字段，无法确定 root；v1 返回 UNSUPPORTED，待扩展 root 字段后按 hccl_vm 语义实现。
7. **send / recv / batchsendrecv**
   - 当前输入格式无配对信息，v1 返回 UNSUPPORTED。
8. 未知 `op`：UNSUPPORTED。

### 7.8.2 结果判定

- 全部检查通过且最终契约满足 → `PASS`。
- 任何结构/冲突/模拟/契约错误 → `FAIL`，报告首个（或全部）错误。
- 算子/任务类型不在 v1 支持范围 → `UNSUPPORTED`（区别于 FAIL，退出码可单独约定）。

---

## 7.9 报告与接口设计（建议）

### 7.9.1 命令行示意

```
ccflows-check --input <input.json> --flows <flows.csv> [--op-index N] [--layout inplace|compact|auto] [--json]
```

批量：`--flows-dir <dir>` 或 `--input` 下按文件名自动匹配。

退出码建议：

| 退出码 | 含义 |
|---|---|
| 0 | PASS |
| 1 | FAIL（语义/结构/冲突错误） |
| 2 | 输入/用法错误 |
| 3 | UNSUPPORTED |

### 7.9.2 输出内容

- 人类可读摘要：
  ```
  opIndex=0 op=allreduce status=FAIL
  [E_OUTPUT_SOURCE] rank=8 offset=[0x10,0x20): expected sources {0@0x10,8@0x10,16@0x10,24@0x10}, actual {0@0x10,8@0x10}
  ```
- 可选 JSON 报告：包含 op 元信息、各阶段状态、错误列表（错误码、flow_id、rank、offset/payload 期望/实际）以及统计（flow 数、节点数、区间段数）。
- 失败信息尽量给出：
  - 错误分类/错误码；
  - flow_id（及 deps/children 链）；
  - rank 与区间 `[start, end)`；
  - expected vs actual 摘要；
  - 可能根因提示（缺数据 / 来源错误 / reduce 类型错误 / 依赖缺失导致并发冲突）。

### 7.9.3 错误码分类草案

| 类别 | 示例错误码 | 说明 |
|---|---|---|
| 输入 | `E_INPUT_JSON` / `E_OP_BIND` | JSON 缺失/非法，CSV 无法绑定到 op |
| CSV | `E_CSV_SCHEMA` / `E_CSV_FIELD` / `E_CSV_DUP_ID` | 表头/字段/ID 重复 |
| DAG | `E_DEP_UNKNOWN` / `E_DEP_ASYMMETRY` / `E_DAG_CYCLE` | 依赖引用/对称性/环 |
| 单流 | `E_RANK_INVALID` / `E_RANGE` / `E_ALIGNMENT` / `E_FLOW_OVERLAP` | rank/越界/对齐/自重叠 |
| 冲突 | `E_MEM_CONFLICT` | 并发读写重叠无先后约束 |
| 模拟 | `E_REDUCE_TARGET_EMPTY` / `E_REDUCE_TYPE` | 归约目标未预填/归约类型不符 |
| 输出 | `E_OUTPUT_GAP` / `E_OUTPUT_SOURCE` / `E_OUTPUT_REDUCE` / `E_OUTPUT_EXTRA` | 缺头缺尾/来源错误/归约属性错误/多余输出 |
| 支持 | `E_UNSUPPORTED_OP` / `E_UNSUPPORTED_TASK` | 算子/任务类型不在 v1 范围 |

---

## 7.10 已知边界与假设（需在文档/报告中明示）

1. PureCCL 的 flows CSV 不携带 `data_type` 与 `reduce_op`，语义模拟假定所有节点使用 input JSON 中该 op 的 `data_type` / `reduce_op`；因此无法发现“节点级别降级为不同 reduce_op”的作弊，除非未来扩展 CSV 字段。
2. PureCCL 只有单一逻辑内存 `[0, data_size)`，没有 HCCL 的 INPUT/OUTPUT/CCL 独立缓冲区与地址布局；检查的是该逻辑缓冲区的最终数据语义，不检查物理地址别名/越界到其他缓冲区。
3. 默认 `reducescatter` 输出布局为 in-place 分片位置；若算法采用 compact 输出，需通过 `--layout` 声明，否则会报输出窗口不匹配。
4. 控制面 `RECORD/WAIT/SYNC_STREAM` 仅做结构/DAG 检查，不做跨流同步配对冲突检查（后续可复用 hccl_vm 同步资源校验思路扩展）。
5. 拆片 `flow_id`（`<id>#<idx>`）按不透明字符串处理，v1 不支持跨片折叠合并语义；若出现且无法按普通节点解释则报 UNSUPPORTED/错误。
6. 语义检查基于集合来源，与 hccl_vm 一致；如需严格“每个输入恰好参与一次”可扩展为多重集计数。
7. 不校验算法性能/通信量最优性，只校验生成流的语义正确性、结构合法性和执行顺序可确定性。

---

## 7.11 验证方案（设计阶段）

当前实现已验证：`example/op_000_allreduce.csv` + `example/input1.json` 应输出 `PASS`；`example/op_001_reducescatter.csv` 当前输出 `FAIL` / `E_UNSUPPORTED_OP`（`reducescatter` 契约未实现）。以下负例与单测方案尚未自动化覆盖，属于后续目标：

用 PureCCL 现有输出与变异用例验证检查器本身：

- 正例：`PureCCL/output/op_000_allreduce.csv` + `PureCCL/examples/input/input1.json`（op0 allreduce）应 PASS。
- 负例（对正例做定点变异）：
  - 删除一条 AllGather `TRANS_MEM` → 输出缺段/来源缺失 FAIL；
  - 修改某个 `dst_offset` 或 `datasize` → 输出窗口错位/越界 FAIL；
  - 把一条 `TRANS_MEM` 改为 `REDUCE` 或反之 → reduce/source 属性错误 FAIL；
  - 修改 `dst_rank` 为非 op rank → E_RANK_INVALID FAIL；
  - 破坏 deps/children 对称或制造环 → DAG 错误 FAIL；
  - 删除两个并发写同一区间的流之间的依赖 → E_MEM_CONFLICT FAIL；
  - 用 `input1.json` 的 op1 reducescatter 绑定到 allreduce CSV → op 绑定/语义校验 FAIL。
- 单测建议覆盖：区间切分/合并、原位拷贝快照、reduce 目标未预填报错、allreduce/reducescatter 布局 in-place/compact、多 op 绑定规则。
