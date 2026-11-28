# GFSIM 并行仿真优化实验（Dhrystone RV32I 基线）

基线：pyCircuit 74a0078d，`./run.sh 2000`，2,502,598 cycles，8/8 与宿主 golden 一致，约 425–433k cycles/s（x86 Xeon Gold 6530，单线程）。
本目录只放实验驱动与分析脚本，不修改 pyCircuit 与生成模型。

## 构建

```bash
cd opt && source ../scripts/env.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ \
  -Dpycircuit_DIR=$PYC_TC/share/pycircuit/cmake -DRV32I_GEN=$MODEL_DIR/cpp
cmake --build build
```

| 文件 | 作用 |
|---|---|
| `dhry_sim_count.cpp` | 基线驱动 + 每周期 Work 次数计数 |
| `dhry_sim_par.cpp` | 单模型驱动：`base` / `reuse` / `shadow` / `verify` / `spin`，带 rdtsc 分段计时与 trace_hash |
| `dhry_sim_pingpong.cpp` | 双模型轮流持有周期：`serial`（单线程参照）/ `pingpong`（双线程） |
| `analyze_parts.py` | 解析 core.hpp 中 69 个 known_work part 的读写集合，求依赖 DAG 与并行上界 |
| `bench/pingpong.cpp` | 本机跨核握手延迟标定 |
| `dhry_sim_fold2.cpp` | 第 2 轮：`fold1`（单线程：低相结果折叠为 attempt 0 + 提交复用）/ `fold2`（双线程：再加 attempt 1 投机并行） |
| `dhry_common.inc` | 驱动公用的总线打包、Pins 解析、Model/System 包装 |
| `bench.sh` | 自动挑两颗最空闲核、交错 A/B 多次测量 |

用法：`build/dhry_sim_pingpong ../out/prog/dhry-2000.bin pingpong 2 3 > sim.log && python3 ../scripts/check.py ../out/prog/golden-2000.txt sim.log 2000`

## 结论（第 1 轮）

| 方案 | cycles/s（2000 runs，3 次） | 相对基线 | 线程 | 正确性 |
|---|---|---|---|---|
| 基线 sim/dhry_sim | 415k / 427k / 434k | 1.00× | 1 | PASS |
| par base（复刻基线协议） | 427k / 419k / 426k | 1.00× | 1 | hash 一致 |
| par reuse（提交复用已收敛求值） | 556k / 551k / 539k | 1.29× | 1 | hash 一致 |
| pingpong serial | 560k / 546k / 563k | 1.30× | 1 | hash 一致 |
| **pingpong（双线程）** | **588k / 599k / 589k / 606k** | **1.39×** | 2 | **PASS 8/8，cycles 不变，hash 一致** |

要点：

1. 每个仿真周期 = 约 2 次 fixpoint 查询 + 1 次提交 Step + 1 次时钟低相 Step ≈ 4 次完整 Work（实测 3.98）。提交 Step 的 Work 与最后一次已收敛查询输入完全相同，属于冗余重算；复用它去掉 1/4 的工作量（1.29×，单线程）。
2. 模块内并行不可行：69 个 known_work part 按真实读写集合构成近似单链（66 层），零开销理论上界 1.02×；即使把同一结构体不同字段的切片写当作可交换，上界也只有 1.49×，而每个 part 只有 ~50–400 ns，远小于跨核握手（本机往返 ~200 ns，带 13 行负载 ~600 ns）。WorkExecutor 的 mutex/condvar 批处理更慢。
3. 时间分解（TSC 2.1 GHz，每周期）：查询 ~2270、提交 ~80（复用后）、低相 ~1250。低相 Step 的输出驱动并不消费，只为让寄存器看到下降沿；pingpong 让两份模型轮流持有周期，持有者提交后把 792 B 状态交给另一份，再在对方的周期里做自己的低相，于是低相离开关键路径。剩余关键路径 = 状态交接 + 查询。
4. 失败/弯路：shadow（第二线程预算下一周期 attempt 0）反而更慢——交接 + 唤醒 ~700–850 TSC 吃掉了节省；DHRY_NOCOPY 实验说明共享缓存行乒乓是主要代价；不同核对（同簇/跨簇）差异 <3%。

## 第 2 轮：折叠 attempt 0 + 投机 attempt 1

关键事实：生成代码里 clk 只接到状态 DFF 的 clk 端与 sampling capture（core.hpp 只有这两处引用），**result_0 与 clk 无关**。时钟低相 Step 用空闲总线求值，它的 result_0 就是下一周期 attempt 0（空闲总线、clk=1）的查询结果。`dhry_sim_par foldverify` 在 2,502,598 个周期里逐周期重算 attempt 0 做比对，mismatch=0。

- **fold1**（单线程）：attempt 0 直接用上一周期低相的结果，提交复用已收敛的求值。每周期只剩 2 次 Work（低相 + attempt 1），而基线是 4 次。attempt 0 从不被提交；被提交的求值都会经过完整的 Precheck。
- **fold2**（双线程）：两份模型轮流持有周期。接手方拿到状态后，先按状态里的 fetch_pc / fetch_busy / fetch_buffer、写回级 store、访存级 load 猜出 attempt 1 的总线输入并开始求值；同一时间，对方在做自己的低相（即 attempt 0）。猜中时（87.0%）这次求值就是基线的 attempt 1，猜错就丢弃重算。猜测只影响速度，不影响仿真序列。

| 方案（2000 runs，bench.sh 交错 6 次，空闲核） | mean cycles/s | best | 相对基线 | 正确性 |
|---|---|---|---|---|
| 基线 | 430,727 | 433,821 | 1.00× | PASS |
| **fold1，单线程** | **837,222** | **847,110** | **1.94×** | PASS 8/8，cycles 2,502,598，trace_hash 一致 |
| fold2，双线程 | 824,172 | 843,789 | 1.91× | PASS 8/8，cycles 不变，trace_hash 一致 |

fold2 的关键路径分解（每周期 TSC）：状态交接 ~580 + 写入 47 + 投机 attempt 1 ~1325 + 等低相 ~50 + 收敛/提交 ~370 + 发布 ~40 ≈ 2400。fold1 是低相 1232 + 查询/提交 1253 ≈ 2485。也就是说，跨核交接（~280 ns，与 bench/pingpong 的 13 行负载测量一致）加上双模型交替带来的 Work 变慢（1325 对 ~1100；低相 1590 对 1232），几乎把挪出去的低相全吃回来了。**双线程相对 fold1 无收益（<2%）**。

已试且无效的手段：

- 用 prefetchw 预取写所有权：无效或略差。
- 用 cldemote 把交接数据推到 L3：更差，waitLow 升到 200+。
- 把 _mm_pause 换成纯自旋：无差异。
- 只传 Machine 的 value 平面（5 行而不是 13 行）：约 +5%，已默认开启（DHRY_FULLSTATE=1 可关闭）。
- 统计量与 hash 改为每个模型私有、hash 随状态一起传：约 +3%。

结论：在这台机器上，单实例 rv32i 每次 Work 约 600 ns，跨核单向交接约 280 ns，同一周期内能并行的工作只有 attempt 0 与 attempt 1 两次求值，所以多线程上界很低。真正的收益来自去掉冗余求值（4 → 2 Work/周期）。

## 第 3 轮：序号戳缓存行交接（fold2s），多线程首次超过最优单线程

问题：fold2 的交接是“数据行 + 单独的 token 行”，读方先看到 token 才去取 5 行数据，两段缺失串行，约 580 TSC。

做法：每个 64 B 行装 7 个数据字和它所属的周期号，写方逐行写数据后 release 该行序号；读方同时轮询全部行的序号，所有行都到齐才读。这样各行的一致性传输可以并行，也不再需要 token 行。只传值平面：state 2102 位 = 33 字 + hash + compact 标志 → 5 行；attempt 0 的 result_0 只经过 derive() 使用，只传值平面 7 字 → 1 行。状态不全已知时，退回传完整 wire。

fold2e（变体）：收敛后、提交 Step 之前，就从 DFF 的 D 端提前发布下一状态，提交后再与 q 逐字比对，不一致就中止运行。等待时间从约 1020 TSC 降到约 780 TSC，但吞吐提升 <2%，按无收益处理，保留为实验选项。

| 方案（2000 runs，bench.sh 交错 6 次） | mean cycles/s | best | 相对基线 | 相对 fold1 |
|---|---|---|---|---|
| 基线 | 432,050 | 433,829 | 1.00× | — |
| fold1（单线程） | 853,079 | 860,502 | 1.97× | 1.00× |
| **fold2s（双线程）** | **1,002,330** | **1,059,620** | **2.32×** | **+17.5%** |
| fold2e（双线程，提前发布） | 1,009,903 | 1,059,200 | 2.34× | +18.4%（相对 fold2s <2%） |

正确性：fold2s / fold2e 在 100 / 500 / 2000 runs 下都是 PASS 8/8，cycles 分别为 125,698 / 626,098 / 2,502,598（与基线一致），trace_hash 与单线程基线协议逐周期一致。

用法：`opt/build/dhry_sim_fold2 out/prog/dhry-2000.bin fold2s <cpuA> <cpuB>`（建议选两颗空闲物理核；共享机器上波动较大，mean 与 best 相差约 5%）。

## 下一步候选

- 缩小交接：只传 Machine 的已知位平面或差量，或让两份模型共享只读状态页。
- 投机起点：用状态中的 fetch_pc 预取指令字，直接从“attempt 1”起步（收敛判据不变），每周期少 1 次查询；可与第二线程并发跑 attempt 0 作兜底。
- 上游方向：SimSystem/生成的 Root 支持“提交上次已收敛求值”，即可在所有驱动中获得 1.29×。
