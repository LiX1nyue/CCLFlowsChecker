# CCLFlowsChecker

**面向集合通信流的轻量级离线语义校验器。**

输入 PureCCL 生成的 flows CSV 与对应的 input JSON，对 flows 做静态语义模拟，判断其结果是否符合算子预期，输出 `PASS` / `FAIL` 以及可定位的失败原因。校验器不执行真实通信，也不涉及 CCU/AIV 子图、物理地址布局或硬件调度。

## 当前状态

当前为 C++17 实现，使用系统 Boost.PropertyTree 头文件读取 JSON。

已实现：

- 读取九列/十一列 flows CSV 和 input JSON；
- 校验已解析流的 ID、任务类型、rank 字段以及 `deps` / `children` 的双向一致性；
- 按 CSV 文件名中的 `op_<下标>_...` 绑定 `ops[]`（简化绑定规则，见下文）；
- 每个 rank 一块逻辑内存的静态原子区间语义模拟，支持 `TRANS_MEM`（覆盖写）和 `REDUCE`（来源哈希合并）；
- `allreduce`、`reduce_scatter` / `reducescatter`、`allgather` / `all_gather` 的最终来源哈希比对；
- 算子语义检查解耦：每个算子独立实现 `OutputContract` 并自注册，`checker.cpp` 不包含具体算子契约；
- 内存冲突检查解耦：`CheckMemConflict` 调用 `src/mem_conflict_checkers/` 中的 `RunMemConflictCheck`；当前实现包括 `CheckDependencyClosure` 和 `CheckBitsetClosure`，`RunMemConflictCheck` 按流数量自动选择：超过 `4096` 个节点使用 bitset 策略，否则使用依赖闭包策略。

尚未实现：

- 原始 JSON / CSV 格式校验尚未实现；
- 其他集合通信算子暂不支持；
- 当前只有 `PASS`/`FAIL`，不支持算子的错误会以 `FAIL` 输出，退出码仍为 `1`；
- 尚未增加安全性检查和异常输入兜底，也没有构建脚本或自动化测试。

## 快速开始

环境要求：

- 支持 C++17 的编译器（如 `g++`）；
- 系统已安装 Boost 头文件（`boost/property_tree`）。

无需 CMake，直接编译：

```bash
mkdir -p build
g++ -std=c++17 -O2 -Wall -Wextra \
  src/main.cpp src/io.cpp src/checker.cpp \
  src/mem_conflict_checkers/mem_conflict_helpers.cpp \
  src/mem_conflict_checkers/mem_conflict_checker.cpp \
  src/mem_conflict_checkers/mem_conflict_checker_bitset_closure.cpp \
  src/mem_conflict_checkers/mem_conflict_checker_dependency_closure.cpp \
  src/semantic_checkers/semantic_checker.cpp \
  src/semantic_checkers/semantic_helpers.cpp \
  src/semantic_checkers/semantic_allreduce.cpp \
  src/semantic_checkers/semantic_allgather.cpp \
  src/semantic_checkers/semantic_reducescatter.cpp \
  -o build/cclflows-check
```

运行仓库中的 AllReduce 正例：

```bash
./build/cclflows-check \
  --input example/input1.json \
  --flows example/op_000_allreduce.csv
```

期望输出：

```text
PASS
op=allreduce output contract matched
```

退出码为 `0`。也可以使用短参数 `-i`、`-f`、`-o`：

```bash
./build/cclflows-check \
  -i example/input1.json \
  -f example/op_000_allreduce.csv \
  -o report.txt
```

当前 `example/op_001_reducescatter.csv` 会返回 `FAIL` 和 `E_REDUCESCATTER_SOURCE`，该样例的流与当前 ReduceScatter 输出布局契约不匹配。

## 当前实现范围

| 阶段 | 入口 | 当前实现 |
|---|---|---|
| 1 | `CheckInputAndCsv` | 校验已解析的流记录及依赖引用，失败时终止流水线 |
| 2 | `CheckTaskGraph` | 拓扑遍历所有任务；有环时报 `E_DAG_CYCLE` |
| 3 | `CheckSingleFlow` | 检查数据面流的 rank、区间、元素对齐和同 rank 自重叠；原位操作仅警告 |
| 4 | `CheckMemConflict` | 节点数超过 4096 自动使用 bitset 策略，否则使用依赖闭包策略；同 rank 区间重叠、至少一方写且两流无先后依赖时，报 `E_MEM_CONFLICT` |
| 5 | `SimulateSemantics` | 按 CSV 输入顺序模拟 `TRANS_MEM` / `REDUCE`，由算子契约附加离散化边界 |
| 6 | `CheckOutputContract` | 通过 `OutputContractRegistry` 分发到各算子独立实现，比对输出来源哈希 |

语义模拟特点：

- 预先按全部数据面流的偏移端点、`[0, data_size)` 和参与 rank 划分离散区间；
- 每个 rank 的所有区间初始来源均为自身输入哈希；
- 每段维护两个 `unsigned long long` 哈希（加法哈希和异或哈希）以及元素计数 `count`；
- `TRANS_MEM` 覆盖目标哈希与计数，同 rank 区间重叠时先取源快照；
- `REDUCE` 对目标与源哈希分别做加法和异或合并，并累加计数，当前不检查目标预填或 `reduce_op`；
- 控制面流以及其他非 `TRANS_MEM` / `REDUCE` 任务类型不参与数据语义模拟。

## 命令行

| 参数 | 说明 |
|---|---|
| `-i` / `--input <file>` | input JSON 路径 |
| `-f` / `--flows <file>` | flows CSV 路径 |
| `-o` / `--output <file>` | 结果输出文件，默认输出到标准输出 |
| `--no-check-mem-conflict` | 跳过阶段 4 并发内存冲突检查；默认开启 |
| `--enable-buffer` | 开启逻辑缓冲区，默认关闭；开启后数据区 `[0, data_size)`、空洞 `[data_size, data_size + 1)`、缓冲区 `[data_size + 1, data_size + 1 + buffer_size)` |
| `--buffer-size <bytes>` | 逻辑缓冲区大小，必须与 `--enable-buffer` 一起使用；省略时默认等于当前 op 的 `data_size` |

开启 `--enable-buffer` 后，每条数据面流的源/目标区间必须各自完整落在数据区或缓冲区之一，不能跨区或包含空洞地址 `data_size`，否则报 `E_RANGE`；缓冲区内的偏移按相对缓冲区基址 `data_size + 1` 检查元素对齐。语义模拟仍只校验算子输出窗口 `[0, data_size)`，缓冲区不参与输出契约检查，可作为数据搬运的中间暂存区。

当前算子绑定规则：从 `--flows` 路径中查找 `op_`，截取其后到下一个 `_` 的数字作为 `ops[]` 下标；若路径中没有 `op_`，则取 `ops[0]`。尚未支持 `--op-index`、算子名校验和批量模式。

退出码：`PASS` 返回 `0`，`FAIL` 返回 `1`。当前未实现 `--op-index`、`--layout`、`--json`、`UNSUPPORTED` 状态及退出码 `2`/`3`。

## 输入格式与示例

- flows CSV 固定九列：`flow_id, task_type, src_rank, dst_rank, src_offset, dst_offset, datasize, deps, children`；可选末尾两列 `src_global_rank, dst_global_rank`。一个 CSV 对应 input JSON `ops[]` 中的一个算子。
- 示例文件位于 `example/`：
  - `example/input1.json`
  - `example/op_000_allreduce.csv`
  - `example/op_001_reducescatter.csv`（与当前 ReduceScatter 输出布局契约不匹配，用于展示失败诊断）
- 对应 input JSON 也可参考兄弟仓 `../PureCCL/examples/input/input1.json`。

## 当前契约比对规则

支持 `allreduce`、`reduce_scatter` / `reducescatter`、`allgather` / `all_gather`，分别实现在 `src/semantic_checkers/semantic_allreduce.cpp`、`src/semantic_checkers/semantic_reducescatter.cpp`、`src/semantic_checkers/semantic_allgather.cpp`，通过 `src/semantic_checkers/semantic_checker.h` 中的 `OutputContract` 接口和注册表自注册；该头文件仅保留声明，通用语义检查逻辑位于 `src/checker.cpp`。通用检查器对每个参与 rank 的输出窗口逐个比较模拟后的原子段，实际来源哈希（加法哈希、异或哈希与元素计数）必须同时与预期相等：

- `allreduce`：所有 rank 输出 `[0, data_size)`，每段预期哈希由全部 `rankIds` 在相同偏移处的原始输入哈希合并得到；失败报 `E_ALLREDUCE_SOURCE`；
- `reduce_scatter`：采用 in-place 分片布局，rank `r_i`（`i` 为 `rankIds` 下标）的输出窗口为 `[i*c, (i+1)*c)`（`c = data_size / rankIds.size()`），偏移 `i*c + x` 的预期哈希由全部 `rankIds` 在输入偏移 `i*c + x` 处的原始输入哈希合并得到；失败报 `E_REDUCESCATTER_SOURCE`；
- `allgather`：所有 rank 输出 `[0, data_size)`，第 `k` 段预期哈希为 `rankIds[k]` 的输入 `[0, c)` 对应段哈希；失败报 `E_ALLGATHER_SOURCE`；
- 非以上算子输出 `E_UNSUPPORTED_OP op=...`。

当前不单独检查输出缺口、`is_reduce` 属性或 `reduce_op` 类型。

## 文档索引

| 文件 | 内容 |
|---|---|
| [`算子规范.md`](算子规范.md) | **算子终态语义规范**：数据片定义，AllReduce / ReduceScatter / AllGather 的规范条款与 4-rank 文字图、数据片表 |
| [`软件设计文档.md`](软件设计文档.md) | **当前实际实现设计**：代码结构、语义模拟、AllReduce 契约、报告与已知边界 |
| [`docs/07_flows_csv_semantic_checker_design.md`](docs/07_flows_csv_semantic_checker_design.md) | **完整目标设计**：六阶段流水线、各算子 OUTPUT 契约、错误码与退出码草案；与当前实现的差异见文首状态说明 |
| `docs/01_pipeline_and_graph.md` ～ `docs/06_big_graph_and_runtime.md` | 商用 `hccl_vm` checker 的背景参考笔记，不属于当前轻量 checker 实现范围 |
