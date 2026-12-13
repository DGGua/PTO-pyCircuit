# mt_bench — 42 叶子多线程调度基准

> **reg-q 覆盖版本（当前）**：每个叶子新增寄存器驱动的 `snap` 输出，flat top
> 在 `pool.run` 之后读取并折进哈希，覆盖“父 Work 批后读子寄存器输出 q”的
> WAR 路径。700 周期四档 SHA256 `d9efdb60…f0f1f`，w=8 加速比 7.83×；
> 完整证据与 bugbot 处理见 [REPORT.md §10](REPORT.md#10-reg-q-覆盖版本与任务池加固6a96db1c)。

用 pyCircuit 从零实现的两级基准设计：**top → 3 个 group → 42 个叶子**。
每个叶子独立扫描并改写自己的私有表，单次 Work 落在 **5–18 µs**，
叶子之间没有任何兄弟依赖，因此可以被 \`PYC_PARALLEL_DEPTH\` 委派成并行任务。

        MTBenchTop(seed: u32) -> u32             top：每步写 seed、消费结果、滚动哈希
          ├── GroupA(seed ^ 61)                 10 leaves，表长 640..497
          │     ├── Leaf00 .. Leaf09
          ├── GroupB(seed ^ 4093)               12 leaves，表长 483..355
          │     ├── Leaf10 .. Leaf21
          └── GroupC(seed ^ 65521)              20 leaves，表长 345..202
                ├── Leaf22 .. Leaf41

每个 step（一个时钟周期，两次 host Step）：

1. top 把 seed（按叶子加盐）写给 group；
2. group 把加盐后的 seed 写给自己的叶子；
3. 每个叶子 Work：\`idx = pos % N\` → 读 \`tbl[idx]\` → 旋转/异或混合 → 写回 →
   更新 32 位累加器 \`acc\`；
4. group 用异或树汇总自己叶子的输出，并持有组内计数器/暂存内存；
5. top 把三个组的结果混进 32 位滚动哈希，作为端口 \`result\` 输出。

## 为什么生成代码只有几十条语句

叶子用 \`ac.table[N, ac.u8](init=...)\` 保存私有表，规则里只写一条**动态下标**的
读-改-写。发射器把表轴当作 lane 平面：一个表操作按元素展开成
\`for (pyc_lane = 0; pyc_lane < N; ++pyc_lane)\`，于是

* 生成代码量与 N 无关（每个叶子固定几十条语句）；
* 运行时间随 N 线性增长。

实测每个表项约 **32.7 ns** Work（一次索引读 + 一次索引写两个 lane 循环），
单 Work 时长 ≈ \`0.030 µs × N - 0.69 µs\`。42 个表长按目标时长几何级数选取
（202..640，相邻约 2.6–3.1%），实测单 Work 时长 **5.25–17.90 µs**，
中位 10.21 µs，42 个值两两不同。

## 目录

    plan.py                  叶子表大小、分组、盐值的唯一真源
    tools/gen_design.py      由 plan.py 生成 src/mt_bench/*.py（生成物已提交）
    tools/build_mt_bench.py  编译 -> link -> emit -> CMake/C++ 构建，写 build.json
    tools/run_bench.py       PYC_WORKERS 扫描、sha256、逐叶子 Work、探针分析
    tools/reference_model.py 独立 Python 预言机（flat 视图逐字节对拍）
    driver/bench_driver.cpp  周期驱动 + 输出文件 + 任务池探针转储
    driver/microbench.cpp    直接构造单个叶子，测每次 Work 的中位/最小时长
    src/mt_bench/...         生成的设计源码（leaves / groups / top 两种视图）

## 两种委派视图（同一个设计，两种装配）

pyCircuit 当前的 emit 只把**模块的直接子实例**当作可委派任务；非委派的子模块会被
内联进父模块 Work，内联后子模块自己的 \`pyc_tasks\` 不会被调用。因此给出两种视图：

| 视图 | 结构 | 委派结果 | `pyc_tasks` |
|---|---|---|---|
| `hier` | top → 3 group → 42 leaf（严格符合规格） | top 派发 3 个 group 任务，叶子的 Work 在 group 任务里串行内联 | 3（+3 xfer） |
| `flat` | top → 42 leaf + 3 group（group 作为聚合器） | top 派发 42 个叶子任务 | 42（+42 xfer） |
| `hier-nested` | 同 `hier`，`PYC_PARALLEL_DEPTH=2` | top 派发 3 个 group；每个 group Work 在 worker 上再嵌套派发 10/12/20 个叶子 | 3 + 42（+3 + 42 xfer） |

`hier` 是规格要求的层次；`flat` 是把 42 个叶子提升到顶层后的同一份叶子负载，
用来真正压满 8 个 worker。原因、死锁复现和全部测量见 [REPORT.md](REPORT.md)。

## 构建

    cd designs/mt_bench
    export PYC_TOOLCHAIN_ROOT=<repo>/.pycircuit_out/toolchain/install
    python3 tools/build_mt_bench.py --variant flat --output /tmp/mt_bench/flat
    python3 tools/build_mt_bench.py --variant hier --output /tmp/mt_bench/hier
    python3 tools/build_mt_bench.py --variant hier-nested --output /tmp/mt_bench/hier-nested

产物（全部在 /tmp，不污染仓库）：

    /tmp/mt_bench/<variant>/final.ac          link 后的最终设计
    /tmp/mt_bench/<variant>/cpp/              emit 出的 C++ 包
    /tmp/mt_bench/<variant>/build/mt_runner   基准可执行文件
    /tmp/mt_bench/<variant>/build/mt_micro    逐叶子 Work 测量
    /tmp/mt_bench/<variant>/build.json        各阶段耗时、pyc_tasks 统计、源码 SHA256

reg-q 版本的实测构建耗时：flat 47.1 s、hier 46.2 s、hier-nested 47.0 s
（6a96db1c 的 link/emit 已是秒级；旧 74a0078d 的 177 s hier 记录见 REPORT §2.2）。

## 运行

    # 单次：<cycles> <output.bin>，环境变量 PYC_WORKERS 控制线程数
    PYC_WORKERS=8 PYC_SOURCE_CHECKS=0 /tmp/mt_bench/flat/build/mt_runner 700 /tmp/out.bin

    # 完整测量：w=1/2/4/8 各 3 次、sha256、逐叶子时长
    python3 tools/run_bench.py --build /tmp/mt_bench/flat             --out /tmp/mt_bench/flat-results --cycles 700 --reps 3

测量结果在 `/tmp/mt_bench/<variant>-results/results.json`。

## 测量摘要（历史基线 74a0078d，700 周期，3 次取中位）

| 视图 | 任务 | w=1 | w=2 | w=4 | w=8 |
|---|---|---|---|---|---|
| flat | 42 | 1.1159 s | 1.95× | 3.97× | **8.34×** |
| hier | 3 | 0.9428 s | 1.33× | 1.32× | **1.30×** |

原表还有一列“并发度(w=8)”，来自任务池内置探针；该探针已从本 PR 移除，
这一列不再复现，也不再作为验收依据。

## 正确性

驱动把**每个周期**的 top `result`（u32）连续写入输出文件。`run_bench.py` 校验：

* w=1/2/4/8 的输出文件 SHA256 完全相同；reg-q 版本 flat 的哈希为
  `d9efdb60e0bb04e5c2398ea20aecdb2a063052a0160af4d0a494d273a27f0f1f`
  （旧 74a0078d 基线为 `cb0e701d…`）；
* flat 的输出还与独立 Python 预言机（`tools/reference_model.py`）逐字节相同。

700 周期大于最大表长 640，因此表会绕回并读到之前写过的表项，真正覆盖读-改-写语义。
