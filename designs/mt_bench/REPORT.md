# mt_bench 测量报告

> 目标：从零实现一个 pyCircuit 基准，用来检验多线程调度（`PYC_PARALLEL_DEPTH` +
> `PYC_WORKERS`）的正确性与性能，并给出真实测量数字。
> 所有数字均来自本机 2026-12-11 的实际运行，产物在 `/tmp/mt_bench/`。

## 0. 结论摘要

| 项 | flat 视图（42 个叶子任务） | hier 视图（严格 top→group→leaf） |
|---|---|---|
| 叶子数 / 组数 | 42 / 3 | 42 / 3 |
| 委派任务数（`pyc_tasks`） | **42**（另有 42 个 xfer 任务） | **3**（另有 3 个 xfer 任务） |
| 单叶子 Work 时长 | 5.25 – 17.90 µs（中位 10.21） | 5.49 – 17.81 µs（中位 10.35） |
| w=1 墙钟（700 周期） | 1.1159 s | 0.9428 s |
| w=8 墙钟 | 0.1338 s | 0.7271 s |
| **加速比 w=8** | **8.34×** | **1.30×** |
| 实测并发度（w=8） | 7.40 – 7.68 | 1.27 – 1.31 |
| 正确性 | w=1..8 输出 SHA256 全同 + 与独立 Python 预言机逐字节相同 | w=1..8 输出 SHA256 全同 |
| 构建总耗时 | 50.5 s | 177.0 s |

一句话结论：**同一份 42 叶子负载，只要任务能被放到顶层，8 线程能拿到 8.34×；
一旦被 group 层次包住，emit 只把 3 个 group 当任务、把 42 个叶子内联进 group 串行执行，
并行度立刻塌回 1.3×。** 这是本次基准暴露出的最关键问题。

## 1. 架构

### 1.1 层次（规格要求的视图，`hier`）

    MTBenchTop(seed: u32) -> u32                 top：每步写 seed、消费组结果、滚动哈希
      ├── GroupA(seed ^ 61)                      10 leaves，表长 640…497
      │     ├── Leaf00   table[640, u8]          单次 Work 17.90 µs
      │     ├── Leaf01   table[622, u8]          17.39 µs
      │     └── … Leaf09 table[497, u8]          13.76 µs
      ├── GroupB(seed ^ 4093)                    12 leaves，表长 483…355
      │     └── Leaf10 … Leaf21
      └── GroupC(seed ^ 65521)                   20 leaves，表长 345…202
            └── Leaf22 … Leaf41  table[202, u8]  单次 Work 5.25 µs

每个 group 还持有自己的 `step` 计数器（组级状态），top 持有 32 位滚动哈希状态。
（6a96db1c 之后 group 不再有 `byte_mem`：当前基线的委派判定没有放行开关，写入但从不
读取的 scratch 会把整个 group 子树挡在委派之外，见 §10.7。）叶子之间没有任何数据依赖：每个叶子
只读写自己的表和自己累加器，兄弟实例的输入输出互不相干。

### 1.2 每个 step 的数据流

一个 step = 一个时钟周期（host 需要 drive 低 + Step、drive 高 + Step 两次）：

1. top 把 `seed` 按叶子加盐（`seed ^ salt[i]`）写给 3 个 group；
2. group 把加盐后的 seed 写给自己的 10/12/20 个叶子；
3. 每个叶子的 Work：
   `idx = pos % N` → 读 `tbl[idx]` → `((v<<3)|(v>>5)) ^ (seed[0:8] + pos[0:8])`
   → 写回 `tbl[idx]` → 32 位累加器 `acc = acc*1664525 + v + 1013904223`；
4. group 用异或树汇总自己叶子的 `acc`，写组内暂存内存；
5. top 把三个组结果混入 `hash = hash*1664525 + mixed + 1013904223`，作为端口输出。

### 1.3 负载标定（关键技巧）

叶子只写一条**动态下标**的表读-改-写。发射器把 `ac.table[N, T]` 的表轴当作
lane 平面，一个表操作展开成 `for (pyc_lane = 0; pyc_lane < N; ++pyc_lane)`：

* 生成代码量与 N 无关（每个叶子固定几十条语句，见 §2.3）；
* 运行时间随 N 线性增长；实测 **≈ 32.7 ns / 表项**（一次索引读 + 一次索引写
  两个 lane 循环，4 态运算）。

因此单 Work 时长 ≈ `0.030 µs × N - 0.69 µs`。按目标时长 5.2–17.9 µs 反解，
得到 42 个表长 **202 … 640**（几何级数，相邻约 2.6–3.1%），并按“小组拿大表”
分配：A(10 个) 640…497、B(12 个) 483…355、C(20 个) 345…202，使三个批次在
串行执行时也尽量均衡。

42 个表长之和 = 15998 个表项 ⇒ 全部叶子的串行 Work 合计约 520 µs/轮。

## 2. 构建

### 2.1 两种装配（同一份叶子源码）

| 视图 | 源码顶层 | 委派结果 |
|---|---|---|
| `hier` | top 实例化 3 个 group，group 实例化 10/12/20 个叶子 | top 的 `pyc_tasks` = 3；叶子的 42 个 `pyc_tasks` 出现在 group 类里但**永远不会被执行** |
| `flat` | top 实例化 42 个叶子 + 3 个 group（group 只做聚合） | top 的 `pyc_tasks` = 42，一次批派发压满 8 个 worker |

构建命令：

    export PYC_TOOLCHAIN_ROOT=<repo>/.pycircuit_out/toolchain/install
    python3 tools/build_mt_bench.py --variant flat --output /tmp/mt_bench/flat
    python3 tools/build_mt_bench.py --variant hier --output /tmp/mt_bench/hier

hier 的 emit 环境：`PYC_PARALLEL_DEPTH=1 PYC_SPLIT_RELAX=1 PYC_SPLIT_EXCLUSIVE_MEM=1`；
flat：`PYC_PARALLEL_DEPTH=2 PYC_SPLIT_RELAX=1`。

### 2.2 阶段耗时（真实值，来自各 build.json）

| 阶段 | flat | hier |
|---|---|---|
| compile ×3 | 1.80 s | 2.20 s |
| link | 1.92 s | **79.10 s** |
| emit cpp | 0.72 s | **48.34 s** |
| cmake configure | 0.31 s | 0.31 s |
| C++ 编译（Ninja -j8, -O1） | 45.74 s | 47.04 s |
| **合计** | **50.5 s** | **177.0 s** |

hier 的 link/emit 慢 40–80 倍，原因就是 §6.1 的内联：3 个 group 各自把 10/12/20
个叶子的整段 Work 展开进自己的 Work，再被 top 展开一遍。

### 2.3 生成代码规模与任务数组

| 文件 | 行数 | 说明 |
|---|---|---|
| flat/leaves.hpp | 11468 | 42 个叶子类 |
| flat/top_flat.hpp | 2717 | 含 `std::array<gfsim::WorkItem, 42> pyc_tasks` |
| flat/groups_flat.hpp | 686 | 3 个聚合组 |
| hier/leaves.hpp | 15080 | 叶子类（多出 valid/en 引脚） |
| hier/groups_hier.hpp | 5246 | 42 处叶子 Work 内联、70 个 `pyc_work_part`，0 个 pyc_tasks |
| hier/top_hier.hpp | 6662 | 含 `std::array<gfsim::WorkItem, 3> pyc_tasks` |

因此“实际被委派的任务数”可以直接从生成代码读出：
**flat = 42 个叶子任务（+42 个 xfer 任务），hier = 3 个 group 任务（+3 个 xfer 任务）**。
top 自身不是一个可派发任务（它是根，串行执行）。

## 3. 正确性

运行 700 个周期（> 最大表长 640，因此表会绕回，读到之前写过的表项，真正覆盖
“读-改-写”语义）。驱动把每个周期的 top 输出 u32 写入文件。

| 视图 | SHA256（w=1/2/4/8 全部相同） |
|---|---|
| flat | `cb0e701d2fa18c9afda368a7cdc557e3bddf7b152043c5ccfe9623df62f0416b` |
| hier | `4b81c098f8a56fd8e86f826de3b011b08c354fa29f0b7e02f1fc9d82db3878f4` |

flat 还额外通过了**独立 Python 预言机**（`tools/reference_model.py`，不看仿真输出，
按叶子/组/top 语义独立重算 700 个周期）的逐字节比对；把预言机里的表长全部改成
640 后哈希随之改变（`266545883` vs 真实 `2154737968`），说明输出确实依赖 42 个
不同的表长，而不是恒定值。

hier 与 flat 的哈希不同是预期的：hier 的组汇总不含 `^ seed` 项，且执行顺序不同。

## 4. 性能

### 4.1 墙钟与加速比（700 周期，3 次取中位）

flat 视图（42 个任务）：

| PYC_WORKERS | 中位墙钟 (s) | µs/周期 | 加速比 |
|---|---|---|---|
| 1 | 1.1159 | 1594.17 | 1.00× |
| 2 | 0.5727 | 818.19 | 1.95× |
| 4 | 0.2813 | 401.81 | 3.97× |
| 8 | 0.1338 | 191.18 | **8.34×** |

hier 视图（3 个任务）：

| PYC_WORKERS | 中位墙钟 (s) | µs/周期 | 加速比 |
|---|---|---|---|
| 1 | 0.9428 | 1346.79 | 1.00× |
| 2 | 0.7083 | 1011.83 | 1.33× |
| 4 | 0.7119 | 1016.99 | 1.32× |
| 8 | 0.7271 | 1038.65 | **1.30×** |

### 4.2 单步分解（任务池内置探针，w=8）

探针（`pyc_module_pool` 自带的 `probe::ev`）记录每个任务的 (batch 下标, worker
槽位, t0, t1)。一个 Step 内先是一个 Work 批、再是一个 Xfer 批：

flat 视图的探针数据：

| step/phase | 池内 Work 跨度 | Work 忙时合计 | 并发度 | 理想跨度(忙时/8) | 效率 | Xfer 跨度 | 槽位 |
|---|---|---|---|---|---|---|---|
| 0/0 | 72.4 µs | 552.8 µs | 7.64 | 69.1 µs | 95% | 18.5 µs | 8 |
| 0/1 | 72.6 | 540.1 | 7.43 | 67.5 | 93% | 18.1 | 8 |
| 1/0 | 70.4 | 521.6 | 7.40 | 65.2 | 93% | 18.4 | 8 |
| 1/1 | 70.7 | 543.3 | 7.68 | 67.9 | 96% | 18.8 | 8 |

一步墙钟 ≈ 93–96 µs（Work 批 70–73 µs + Xfer 批 18–19 µs + 约 4.5 µs 的 top 串行尾巴）。

### 4.2.1 一个周期里有两次 Work

host 协议是一个周期 = 时钟低 Step + 时钟高 Step，两次 Step 都会执行 Work。低电平那次
的 Work 只计算不提交（叶子读到的是同一个 q），高电平那次才真正 Xfer 提交；因此
`µs/周期` = 2 ×（Work 批 + Xfer 批）+ 两次 top 尾巴，而叶子状态每周期只前进一格。
这也是为什么 w=1 的 1594 µs 约等于 2×(523 µs Work + 131 µs Xfer)。

hier 视图的探针数据：

| step/phase | Work 跨度 | Work 忙时 | 并发度 | 槽位 | Xfer 跨度 |
|---|---|---|---|---|---|
| 0/0 | 419.8 µs | 533.2 µs | 1.27 | 2 | 82.3 µs |
| 0/1 | 429.4 | 546.6 | 1.27 | 2 | 82.3 |
| 1/0 | 418.6 | 532.3 | 1.27 | 2 | 82.8 |
| 1/1 | 428.5 | 546.9 | 1.28 | 2 | 82.7 |

### 4.3 空泡与 Amdahl

* flat 的 42 个任务在 8 个槽位上是 **6 波**（42/8 = 5.25），最后一波只有 2 个任务，
  尾部空泡约 `(8-2)/8 × 最大任务 ≈ 13 µs`；LPT 排序（编译器按 `taskCost` 降序）
  让这一空泡没有继续放大，实测 Work 批效率 93–96%。
* Xfer（提交 42 个叶子的表状态，O(ΣN)）占每周期约 `2×18.5 / 191 = 19%`，且它同样
  并行（并发度 6.96–7.35），否则 w=8 的加速比还会更低。
* top 串行尾巴 ≈ 4.5 µs/step（写引脚 + 三个组异或 + 哈希链），占 191 µs 的 2.4%。
* hier 只有 3 个任务，理论并发上限就是 3；而且三个组的串行时长是
  A≈202 µs、B≈161 µs、C≈148 µs，最长任务决定批次墙钟 ⇒ 实测并发度只有 1.27，
  w=2 之后再加线程完全没有收益（1.33× → 1.30×）。

## 5. 42 个叶子的单次 Work 实测

用 `driver/microbench.cpp` 直接构造每个叶子、单独驱动、取 27 次 Work 的最小值
（最少干扰；CPU 频率状态会让绝对值上下浮动约 5%）。完整数据（flat 视图，
按表长降序；“min” 与 design 一致则列为 1 列）：

| 叶子 | 表长 N | 中位 (µs) | 最小 (µs) | 叶子 | 表长 N | 中位 (µs) | 最小 (µs) |
|---|---|---|---|---|---|---|---|
| Leaf00 | 640 | 17.90 | 17.79 | Leaf21 | 355 | 9.89 | 9.83 |
| Leaf01 | 622 | 17.39 | 17.21 | Leaf22 | 345 | 9.72 | 9.64 |
| Leaf02 | 605 | 17.05 | 16.96 | Leaf23 | 335 | 9.34 | 9.30 |
| Leaf03 | 588 | 16.41 | 16.30 | Leaf24 | 326 | 9.20 | 9.11 |
| Leaf04 | 572 | 15.89 | 15.81 | Leaf25 | 317 | 8.85 | 8.81 |
| Leaf05 | 556 | 15.47 | 15.43 | Leaf26 | 308 | 8.78 | 8.53 |
| Leaf06 | 541 | 15.10 | 15.00 | Leaf27 | 299 | 7.80 | 7.76 |
| Leaf07 | 526 | 14.80 | 14.59 | Leaf28 | 291 | 7.68 | 7.64 |
| Leaf08 | 511 | 14.63 | 14.57 | Leaf29 | 283 | 7.45 | 7.40 |
| Leaf09 | 497 | 13.76 | 13.71 | Leaf30 | 275 | 7.20 | 7.17 |
| Leaf10 | 483 | 14.26 | 13.80 | Leaf31 | 268 | 7.11 | 7.03 |
| Leaf11 | 470 | 13.30 | 13.23 | Leaf32 | 260 | 6.86 | 6.83 |
| Leaf12 | 457 | 13.26 | 13.05 | Leaf33 | 253 | 6.85 | 6.82 |
| Leaf13 | 444 | 12.49 | 12.45 | Leaf34 | 246 | 6.54 | 6.49 |
| Leaf14 | 432 | 12.03 | 11.97 | Leaf35 | 239 | 6.58 | 6.55 |
| Leaf15 | 420 | 11.89 | 11.84 | Leaf36 | 233 | 6.30 | 6.27 |
| Leaf16 | 408 | 11.53 | 11.41 | Leaf37 | 226 | 5.92 | 5.88 |
| Leaf17 | 397 | 11.15 | 11.12 | Leaf38 | 220 | 5.82 | 5.76 |
| Leaf18 | 386 | 10.87 | 10.75 | Leaf39 | 214 | 5.61 | 5.57 |
| Leaf19 | 375 | 10.53 | 10.48 | Leaf40 | 208 | 5.33 | 5.25 |
| Leaf20 | 365 | 10.68 | 10.51 | Leaf41 | 202 | 5.25 | 5.17 |

* 分布：最小 **5.25 µs**，中位 **10.21 µs**，最大 **17.90 µs**，42 个值两两不同。
* 42 个表长两两不同（相邻 2.6–3.1%）。
* 相邻时长间隔：中位 2.90%，最大 12.7%；**20/41 对 ≥3%，27/41 对 ≥2%，37/41 对 ≥1%**。
  这是设计的固有边界：42 份负载塞进 5–20 µs 的 4× 窗口，几何间隔最多 3.36×，
  即平均 2.9%/档；而 5 µs 处 3% 只有 0.16 µs，与测量噪声（0.05–0.1 µs）同量级。
  若要严格“每对 ≥3%”，必须放宽窗口（例如 5–28 µs）或减少叶子数。报告如实记录
  这一点，不伪造数据。

## 6. 踩坑记录（pyCircuit 限制与写法）

### 6.1 委派只发生在“直接子实例”这一层

emit 的委派前沿由 `parallelLevel` 与 `PYC_PARALLEL_DEPTH` 决定：
`parallelLevel(top)=0`、`groups=1`、`leaves=2`。`depth=1` 时只有 top 的直接子实例
（3 个 group）变成任务；group 的直接子实例（10/12/20 个叶子）不会生成任务，而是把
整段 Work **内联**进 group 的 Work 里串行执行。

最终 hier 构建的生成代码可以直接核对（`/tmp/mt_bench/hier/cpp/sources/mt_bench/`）：

* `top_hier.hpp`：`std::array<gfsim::WorkItem, 3> pyc_tasks`（3 个 group）与 3 个 xfer 任务；
* `groups_hier.hpp`：**42 处** `pyc_instance_l..->pyc_instance_tbl_state->work(...)`（10/12/20
  个叶子全部内联）、70 个 `pyc_work_part`，**没有任何 `pyc_tasks`**。

因此 hier 的并行度上限就是 3，与叶子数量无关；42 份 5–18 µs 的负载在 3 个任务里
各自串行执行（A≈202 µs、B≈161 µs、C≈148 µs），实测并发度只有 1.27。

补充观测：当 top 因故无法委派 group（例如 group 拥有自己的 `byte_mem` 且未开
`PYC_SPLIT_EXCLUSIVE_MEM`）时，emit 会把 group 的定义体整段内联进 top 的 Work。
此时 group 类里**已经生成**的 `pyc_tasks` 不会被调用，成为死代码（spike 上实测：
`groups.hpp` 有 10/12/20 三个任务数组，`top.hpp` 有 42 处内联叶子 Work 调用、0 个任务）。

### 6.2 致命：嵌套委派会让驻留任务池重入并挂死

在 hier 同构的 spike 上把 `PYC_PARALLEL_DEPTH` 设为 2：top 派发 3 个 group，
每个 group 的 Work 里再 `pyc_module_pool::run(10..20 个叶子)`。此时 group 的 Work
运行在 worker 线程上，而 `pyc_module_pool` 的 `busy_` 是 `thread_local` 且只在
**派发线程** 的 `run()` 里置位，worker 线程上仍是 false ⇒ 嵌套 `run()` 会重新
分发、重置 `slots_`，外层批次的槽位被清掉。

实测：`PYC_WORKERS=2 PYC_PARALLEL_DEPTH=2`、20 个周期、串行本该约 20 ms，
进程 **120 s 没有任何进展**，只能杀掉。结论：当前任务池不可重入，委派只能有一层。
（这也是 `flat` 视图把 42 个叶子提到顶层的原因。）

### 6.3 `byte_mem` 在 group 里会挡住父级的委派（历史，74a0078d）

> 6a96db1c 已移除 `PYC_SPLIT_RELAX`/`PYC_SPLIT_EXCLUSIVE_MEM`，当前基线的
> `getIndependentWorkSubtrees` 直接拒绝含 `byte_mem`/observe 子树的委派。hier
> 的 group scratch 只写不读、对哈希没有影响，却会让 top 一个任务都派不出去，
> 因此 reg-q 版本删掉了这块 scratch；hier 的 SHA256 不变（`4b81c098…`），
> top 重新派发 3 个 group（见 §10.4/§10.7）。

group 只要拥有自己的 `ac.byte_mem`，`hasWorkDependentRead` 就判该子树含
work-dependent 读取，top 不再委派它；除非同时设置
`PYC_SPLIT_EXCLUSIVE_MEM=1`（该存储只在子树内被引用时才放行）。hier 视图正是
用这个开关让 top 能派发 3 个 group；flat 视图则完全不放 `byte_mem`。

### 6.4 source check 也需要开关

叶子里的 `pos % N`、动态表下标会生成 source expect；`hasWorkDependentRead`
默认把含 expect 的子树判为不可委派（日志 `[split-skip] ... observe/byte_mem
subtree`）。必须 `PYC_SPLIT_RELAX=1` 才会放行。没有这个开关时，连最简单的
单叶子表扫描都无法成为任务。

### 6.5 DSL 写法坑（都已换写法绕过）

| 写法 | 报错 | 采用写法 |
|---|---|---|
| `acc = (acc << 5) ^ (acc >> 27) ^ v` | `binary operands require equal bits types`（左移后位宽变大） | `acc = acc * 1664525 + v32 + 1013904223` |
| `scratch.write(step[0:6], total, mask=4294967295)` | `integer interval is not proven within destination bounds` | `slot: ac.u6 = (step % 64)[0:6]`，并**省略 mask**（默认全字节） |
| `scratch.write(slot_u32, ...)`（depth=64） | `memory address width disagrees with depth-derived signature` | 地址位宽必须恰为 `log2(depth)`（这里是 u6） |
| `mask: ac.u64 = 4294967295`（u32 payload） | `unsigned boundary implicit narrowing is unsupported` | 不传 mask |
| `ac.table[N, ac.u8]` + u8 混算 | 无（可用） | `v32: ac.u32 = v` 显式扩宽后参与 32 位累加 |
| 模块返回 tuple | 未使用（rv32i 里有 `-> tuple[...]`，本设计不需要） | 叶子/组/top 都返回单个 u32 |

### 6.6 编译时间

* 内联展开是 link/emit 的主要成本：hier 的 link 79 s + emit 48 s，flat 只要 1.9 s + 0.7 s。
* C++ 阶段两者相近（46–47 s，-j8、-O1）。
* 42 个叶子、总表项 15998，**没有**出现 40 分钟级编译；表规模不是问题，层次内联才是。

## 7. 这套基准暴露了什么

1. **多线程调度本身是对的**：flat 视图 42 个独立任务、w=1→8 得到 8.34×，
   实测并发度 7.40–7.68，输出与 w=1 及独立 Python 预言机逐字节一致。任务池、
   LPT 排序、槽位复用都没有正确性问题。
2. **并行度上限由“委派前沿”而不是负载决定**：同样的 42 份 5–18 µs 负载，
   放在 top 的下一层是 8.34×，放在 group 的下一层就只剩 1.30×。emit 只委派
   模块的**直接子实例**；更深一层的子实例会被内联进父模块 Work，不产生任务。
3. **嵌套委派当前不可用**（§6.2 的死锁），所以层次化设计无法靠“group 再派发叶子”
   来恢复并行度。这是本基准最重要的 blocker。
4. **空泡有两个固定来源**：42 % 8 = 2 的最后一波（约 13 µs，占 Work 批 18% 的尾部）
   和每个 step 的 Xfer 状态提交（18.5 µs/step，占 19%）。前者可以靠任务数取 8 的
   倍数或更细粒度切分消除，后者是 4 态状态提交的固有成本。
5. **编译时间与内联规模强相关**：hier 的生成代码 3.5 MB、link 79 s；flat 1.7 MB、
   link 1.9 s。把大设计拆成“顶层可派发任务”同时也能显著缩短编译。
6. **负载旋钮可预测**：`ac.table[N]` 的 32.7 ns/表项非常稳定（同一天多次测量
   线性拟合残差 <0.1 µs），可以直接用 N 反解目标时长；但 CPU 频率状态会让绝对值
   上下浮动约 5%，所以“5–20 µs”这类硬件窗口应留 10% 余量。

## 8. 产物与复现

    /tmp/mt_bench/flat/                  flat 视图：final.ac、cpp/、build/mt_runner、build/mt_micro、build.json
    /tmp/mt_bench/hier/                  hier 视图：同上
    /tmp/mt_bench/flat-results/          results.json、out-w*-r*.bin、probe-w8.csv、reference.bin
    /tmp/mt_bench/hier-results/          results.json、out-w*-r*.bin、probe-w8.csv

    # 复现
    cd designs/mt_bench
    export PYC_TOOLCHAIN_ROOT=<repo>/.pycircuit_out/toolchain/install
    python3 tools/build_mt_bench.py --variant flat --output /tmp/mt_bench/flat
    python3 tools/run_bench.py --build /tmp/mt_bench/flat --out /tmp/mt_bench/flat-results --cycles 700 --reps 3

## 9. 6a96db1c 重基线（ACIR/GFIR 管线）

§0–§8 的数字来自 74a0078d。本节记录同一份基准在 6a96db1c（PR #443）上的重基线，
供纵向对比，不替换上文。

环境：toolchain 由 6a96db1c 源码构建（LLVM 22.1.8，编译器 GCC 14.2.1；生成 C++
由系统 GCC 11.5 编译）：`PYC_PARALLEL_DEPTH=2 PYC_SPLIT_RELAX=1`，flat 视图
42 个 Work 任务 + 42 个 Xfer 任务，构建 46.3 s。

    python3 tools/run_bench.py --build /tmp/mtb443 --out /tmp/mtb443-results --cycles 700 --reps 2

| workers | 中位墙钟 | µs/cycle | 加速比 |
|---|---|---|---|
| 1 | 1.1110 s | 1587.19 | 1.00× |
| 2 | 0.5747 s | 820.96 | 1.93× |
| 4 | 0.2867 s | 409.63 | 3.87× |
| 8 | 0.1395 s | 199.24 | **7.97×** |

正确性：w=1/2/4/8 输出 SHA256 全同（`cb0e701d2fa18c9afda368a7cdc557e3bddf7b152043c5ccfe9623df62f0416b`），
且与独立 Python 预言机逐字节相同（`reference.matches = true`）。w=8 实测并发度
6.79–7.29，单叶子 Work 中位 10.27 µs。机器有并发负载时同口径直接重复测量落在
7.3–8.1×（一次 w=8 采样 0.2206 s 为离群值），以上表 reps=2 中位数为准。

`PYC_XFER_PIPELINE=1` 合并批（84 项单表）同样构建通过：w=1 1.0984 s、
w=8 0.1351 s（8.13×），输出 SHA256 与上表相同。该优化已移至后续 PR：它在“父模块
Work 批之后读取子模块寄存器输出”的结构上算错（WSE 40 节点实测失败），默认关闭即安全，
但不随首个 PR 合入；上面的 8.13× 数字保留作记录。独立 Xfer 任务批
（`pyc_xfer_tasks` + 第二次 `run`）保留，它是 7.97× 的组成部分。

本文 §0–§9 是 74a0078d/6a96db1c 的基线记录。reg-q 覆盖版本、任务池 bugbot
加固和最终数字见 §10。

## 10. reg-q 覆盖版本与任务池加固（6a96db1c）

> 本节是本 PR 的最终测量，替换 §0/§4 中 74a0078d 的旧数字。编译器基点
> `6a96db1c`，GCC 14.2.1 构建，生成 C++ 由系统 GCC 11.5 以 `-O1` 编译。

### 10.1 新语义：叶子寄存器输出、父 Work 批后读取

每个叶子新增一个独立的 `snap: ac.u32` 寄存器，模块改为双输出：

    @ac.module
    def LeafNN(seed: ac.u32) -> tuple[ac.u32, ac.u32]:
        ...
        snap: ac.u32 = leaf_snap_init(NN)
        @ac.rule
        def step() -> ac.u32:
            ...
            snap = acc + 1
            acc = acc * 1664525 + v32 + 1013904223
            ...
        return step, snap

`+ 1` 只是为了让编译器保留一个真正的寄存器：若直接写 `snap = acc`，复制会被
折叠成 `acc_q`，寄存器消失。生成物中因此出现 `pyc_instance_snap_q`，双输出的
第二个端口 `result_1` 由该 q 驱动。flat top 在 `pool.run` 之后把 42 个
`snap` 输出折进哈希：

    mixed: ac.u32 = (ga * 3) ^ (gb * 5) ^ (gc * 7)
    snapshot: ac.u32 = xor_tree(a00_snap ... c19_snap)
    mixed = mixed ^ snapshot
    digest = digest * 1664525 + mixed + 1013904223

旧 Q 语义（与 `docs/development/agent-frontend-guide.md`“Outputs are the
successful Work's old-Q snapshot”一致）：父 Work 在 Work 批中读到的
`result_1` 是 snap 寄存器**提交前**的 q；Xfer 之后 q 才变成
`acc_q + 1`。独立预言机 `tools/reference_model.py` 按
“`work()` 返回 `(acc_next, snap_q)`，提交 `snap = acc_q + 1`”建模，
700 周期逐字节一致。

生成器 `tools/gen_design.py` 是唯一入口；`python3 tools/gen_design.py`
幂等（src 树 SHA256 前后同为
`2abc549962a9a6d6f8ced77bd8b089b85f8ff0e9fc20c4cf0d867cd5af308fae`）。

### 10.2 生成代码证据

叶子输出端口由寄存器 q 驱动：

    $ grep -n 'result_1.element(pyc_pin) = this->pyc_instance_snap_q' \
        /tmp/mtb_rq/cpp/sources/mt_bench/leaves.hpp
    118:    ... this->result_1.element(pyc_pin) = this->pyc_instance_snap_q.element(pyc_pin);

flat top 在池批之后读这些寄存器输出（`pool.run` 在 628 行，读取在 748 行）：

    $ grep -n 'pyc_module_pool::instance().run(pyc_tasks)' top_flat.hpp
    628:    if (pyc_module_pool::instance().workers() > 1) pyc_module_pool::instance().run(pyc_tasks);
    $ grep -n 'pyc_instance_Leaf00->result_1' top_flat.hpp
    748:    ... bit_xor(this->pyc_instance_Leaf00->result_1.element(...),
                          this->pyc_instance_Leaf01->result_1.element(...)) ...

**与任务书字面 grep 的差异（如实记录）**：本编译器对双输出调用会把实例名回退
成 callee 名，flat 里是 `pyc_instance_Leaf00`（不再是 `pyc_instance_a00`），
而且被委派的 leaf 是池任务，父 Work 读的是“由 q 驱动的输出端口”
`->result_1`。因此

    grep -n 'pyc_instance_a00->.*_q' /tmp/mtb_rq/cpp/sources/mt_bench/top_flat.hpp

在本版本上 **无匹配（rc=1）**。字面形态 `pyc_instance_XX->..._q` 只在父模块
内联子模块时出现，例如 hier 的 group Work 内联叶子（group 是任务、叶子不是）：

    $ grep -n 'pyc_instance_Leaf00->pyc_instance_acc_q' groups_hier.hpp
    64:    ... gfsim::mul(this->pyc_instance_Leaf00->pyc_instance_acc_q.element(...), ...) ...

两者合起来覆盖了同一条路径：父 Work 批之后读子寄存器输出（flat 通过端口，
hier 通过内联 q）。

### 10.3 flat：正确性与性能（700 周期，3 次取中位）

构建 `--variant flat`：47.1 s，`top_flat.hpp` 中
`std::array<gfsim::WorkItem, 42> pyc_tasks` + 42 个 xfer 任务。

| workers | 中位墙钟 | µs/cycle | 加速比 |
|---|---|---|---|
| 1 | 1.1426 s | 1632.25 | 1.00× |
| 2 | 0.5982 s | 854.62 | 1.91× |
| 4 | 0.2967 s | 423.80 | 3.85× |
| 8 | 0.1459 s | 208.36 | **7.83×** |

* w=1/2/4/8 输出 SHA256 全同：
  `d9efdb60e0bb04e5c2398ea20aecdb2a063052a0160af4d0a494d273a27f0f1f`
  （本版本新哈希；reg-q 改变了 flat 语义）。
* 与独立 Python 预言机逐字节相同（`reference.matches = true`，
  同一个 SHA256）。
* w=8 加速比 **7.83× ≥ 7.0×**；任务池探针实测并发度 7.19–7.31，8 个槽位。
* 单叶子 Work（microbench，3 次取中位）：中位 10.68 µs、最小 5.42 µs、
  最大 18.39 µs。

### 10.4 hier 与嵌套池（任务池 bugbot #1 验收）

hier（`PYC_PARALLEL_DEPTH=1`）：top 派发 3 个 group 任务（+3 xfer）；
构建 46.2 s；w=1、700 周期 0.9693 s；SHA256
`4b81c098f8a56fd8e86f826de3b011b08c354fa29f0b7e02f1fc9d82db3878f4`
与旧基线相同（`snap` 在 hier 里不被消费，scratch 只写不读）。

`hier-nested`（同一个 hier 源码，`PYC_PARALLEL_DEPTH=2`）是真正的嵌套池：
top 派发 3 个 group，每个 group Work 在 worker 线程上再 `run` 10/12/20 个
叶子任务。构建 47.0 s，生成代码里
`top_hier.hpp` 有 3 个任务、`groups_hier.hpp` 有 10/12/20 三个任务数组。

| workers | 700 周期墙钟 | 说明 |
|---|---|---|
| 1 | 1.1569 s | 池只有 1 线程，嵌套批内联 |
| 2 | 0.7371 s | 20 周期 **0.0209 s**（修复前 120 s 无进展） |
| 4 | 0.4037 s | |
| 8 | 0.4060 s | |

四档输出 SHA256 全同：
`4b81c098f8a56fd8e86f826de3b011b08c354fa29f0b7e02f1fc9d82db3878f4`。
**嵌套死锁已修复**：`PYC_WORKERS=2`、`PYC_PARALLEL_DEPTH=2`、20 周期
0.0209 s 跑完（旧实现 120 s 超时被杀）。

### 10.5 Cursor Bugbot 5 条逐条处理

| # | 严重度 | 结论 | 位置 |
|---|---|---|---|
| 1 | High | 已修：worker 批次期间置位自己的 `busy_`，嵌套 `run()` 走内联 | `CppWorkOutlining.h:313-321` |
| 2 | Medium | 已修：tag 偏移到 `[1, 2^30]`，永不等于 `kEmpty`/`kDone` | `CppWorkOutlining.h:233-238` |
| 3 | Medium | 已修：`probe::n` 改 `std::atomic<unsigned>` + relaxed `fetch_add` | `CppWorkOutlining.h:174-185`，`bench_driver.cpp:62/71` |
| 4 | Medium | 已核实并修：CollectionOp 任务成本不再为 0 | `HardwareEmitCppDefinition.cpp:355-392` |
| 5 | High | 已核实并修：`parallelLevel` BFS 纳入 CollectionOp | `HardwareEmitCommon.cpp:661-691` |

1. **嵌套批次死锁**：核实 `busy_` 是 `thread_local` 且只在派发线程的
   `run()` 置位；worker 上再 `run()` 会重置 `slots_`/`generation_`。修复用
   worker 批次内的 `BusyScope` 置位/清理，嵌套批走内联分支。用
   `hier-nested` 实测（§10.4）：0.0209 s 跑完，不再是 120 s 死锁。
2. **generation tag 回绕**：核实 `tagOf` 原来取 31 位，`gen = 2^31` 时
   tag=0=`kEmpty`。改为 `((gen & 0x3fffffff) + 1) << 32`：tag 取值
   `[2^32, 2^62]`，既不为 0（`kEmpty`），也不等于 `2^63`（`kDone`）。
3. **probe 竞争**：核实 `n++` 与 `ev[]` 无同步。`n` 改原子计数、`fetch_add`
   用 relaxed；`ev[k]` 由唯一 k 写入，因此无数据竞争。这是诊断通道，允许
   512 条以后丢事件，但不得 UB。driver 的清零/读取改为 `store`/`load`。
4. **Collection 任务成本为 0**：核实——修复前 `taskCost` 只
   `dyn_cast<ac::InstanceOp>(task)`，而 `getIndependentWorkSubtrees` 的返回
   同时包含 `CollectionOp` 与 `InstanceOp`；collection 任务因此拿到
   `callee=nullptr` 并返回 0，被 LPT 排到最后。修复：collection 用
   `resolveCallee(CollectionOp)`、`bindInstance(CollectionOp, …)` 和
   `resolveShape` 的元素数作为 per-lane 倍数。mt_bench 没有 collection，
   排序与任务数不变。
5. **parallelLevel 跳过 collection 分支**：核实——修复前 BFS 只
   `dyn_cast<ac::InstanceOp>`，collection 的 callee 永不进入
   `parallelLevels_`，返回 `~0u`，`level < depth` 永远为假。修复：BFS 同时
   接受 `CollectionOp` 的 callee；一个 collection 在
   `getIndependentWorkSubtrees` 里就是一个独立子树（“collections remain
   whole tasks”），所以按一个 child 参与 branching 判定，子 level =
   `level + (branching ? 1 : 0)`。mt_bench hier/flat 不含 collection，
   任务数保持 hier 3、flat 42，默认生成代码不变。

### 10.6 默认等价、lint、幂等

* **默认等价**：从 `6a96db1c` 源码在 `/tmp/pyc-main` 构建 origin/main
  编译器（GCC 14.2.1、LLVM 22.1.8，`PYC_BUILD_TESTING=OFF`），与当前编译器
  分别用 `/tmp/emit_mt.sh <prefix> <out>` 在不设任何 `PYC_PARALLEL_*` 的情况下
  emit：

      diff -r /tmp/emit_main3/cpp /tmp/emit_cur3/cpp            -> 空
      diff -r -x '*.d' /tmp/emit_main3 /tmp/emit_cur3          -> 空
      cpp 树（相对路径 + sha256，排序后再 sha256）             -> 12d8eda3…（两边相同）

  `.d` 文件只记录各自的编译器绝对路径，因此比较时排除；生成代码本体逐字节相同。
  任务池支持头只在设置 `PYC_PARALLEL_DEPTH` 时才发射，所以 §10.5 的池改动
  不可能进入默认产物。
* **lint**：用 pre-commit 缓存里的 pinned 版本（ruff 0.11.8、black 24.10）对
  7 个改动的 py 文件运行，`ruff check` 与 `black --check` 均通过。
* **幂等**：连续两次 `python3 tools/gen_design.py`，`src/mt_bench` 树哈希
  不变（见 §10.1）；生成物已提交，不手改。

### 10.7 与旧记录的偏离（必须知道）

* `PYC_SPLIT_RELAX` / `PYC_SPLIT_EXCLUSIVE_MEM` 在 6a96db1c 已不存在；
  §6.3/§6.4 描述的是 74a0078d。当前基线对含 `byte_mem` 的子树一律不委派，
  hier 的 group scratch 只写不读、对结果无影响，却会挡住 top 的全部委派，
  因此本版本删掉了 group scratch；hier SHA256 不变，top 恢复 3 个任务。
* 双输出让 flat 的实例名从 `a00` 变成 `Leaf00`（callee 名），这只是生成
  代码命名，任务数/语义不变；报告里的 grep 已按实际名称给出。
* `hier-nested` 是新增构建变体（`tools/build_mt_bench.py`），用于让嵌套池
  路径可复现：

      PYC_TOOLCHAIN_ROOT=<install> python3 tools/build_mt_bench.py \
          --variant hier-nested --output /tmp/mtb_hier_nested

* 本版本的 flat 数字（7.83×）与旧基线（7.97×/8.34×）不可直接比较：
  叶子多了 snap 寄存器，单 Work 和 Xfer 都略增；四档 SHA/预言机/任务数
  才是 reg-q 版本的验收口径。
