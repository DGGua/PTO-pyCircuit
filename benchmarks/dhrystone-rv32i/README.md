# Dhrystone on pyCircuit RV32I（GFSIM）

在 pyCircuit 的 `designs/rv32i_core` 五级流水 RV32I 核上运行 Dhrystone，
使用 GFSIM 生成的 C++ 周期精确模型，并与宿主机原生执行的结果逐字对拍。

本流程只**读取**本仓库的设计源码和已构建工具链，
所有产物（生成模型、程序、构建、日志）都写在本目录的 `model/` 与 `out/` 下（已被 .gitignore 忽略）。

多线程/去冗余的仿真加速实验见 [opt/README.md](opt/README.md)：
单实例最高 2.32×（双线程），全部结果与宿主 golden 一致、cycles 不变。

## 一条命令

```bash
./run.sh              # DHRY_RUNS=2000
./run.sh 10000        # 任意迭代次数
REGEN=1 ./run.sh      # pyCircuit 更新后：先从 HEAD 重新生成模型
REBUILD=1 ./run.sh    # 只重编仿真驱动
```

已完成的步骤会自动跳过；首次运行会先生成模型（几分钟）。
退出码 0 表示仿真结果与宿主金标准 8/8 一致。

## 目录

| 路径 | 内容 |
| --- | --- |
| `run.sh` | 总入口：生成模型 → 编译驱动 → 编译程序 → 仿真 → 校验 |
| `src/dhry_port.c` | Dhrystone 2.1 裸机版（`DHRY_RUNS` 编译期指定；`DHRY_HOST` 生成宿主金标准） |
| `src/runtime.c` | freestanding 运行时：strcpy/strcmp/memcpy + 软件乘除（rv32i 无 M 扩展） |
| `src/start.S`、`src/link.ld` | 启动代码（设栈、call main）与 64 KiB EEI 内存布局 |
| `sim/dhry_sim.cpp` | GFSIM 驱动：零延迟阻塞存储器、ebreak 停机、导出结果区 |
| `scripts/env.sh` | **所有路径的唯一配置点**（换机器/换目录只改这里或用环境变量覆盖） |
| `scripts/regen_model.sh` | 按 CMake SOURCES 顺序逐单元 compile → link → emit cpp + verilog，输出 `model/` |
| `scripts/build_sim.sh` | 用 clang 编译 `out/build-sim/dhry_sim` |
| `scripts/build_program.sh N` | 交叉编译 `out/prog/dhry-N.{elf,bin,dis}`，并跑宿主版得到 `golden-N.txt` |
| `scripts/elf2bin.py` | ELF → 64 KiB 平铺镜像（不依赖 pyCircuit 内部代码） |
| `scripts/check.py` | 对拍结果并打印 cycles / 指令数 / CPI / 每次迭代周期 / 仿真吞吐 |

## 前置条件（`scripts/env.sh` 中的默认位置）

- `PYC_ROOT` = 本仓库根目录（`../..`），其中已构建工具链 `.pycircuit_out/toolchain/install` 和 `.venv`
- `RV_CLANG` = `clang`（需带 RISCV 后端并可用 lld；否则用环境变量指向合适的 clang）
- 宿主 `clang`/`clang++`、`cmake` ≥ 3.25、`ninja`、`python3`
  （必须用 clang：GCC 11 编译生成代码会在链接期报 `_M_replace_cold` 未定义）

## 存储器与停机约定

| 地址 | 用途 |
| --- | --- |
| `0x80000000` | .text（入口 `_start`） |
| `0x80007F00` | 结果区 8 个字：magic `0xd09e2011`、runs、Int_Glob、Bool_Glob、Ch_1_Glob、Ch_2_Glob、数组校验和、`0xdead` |
| `0x80008000` | .data / .bss |
| `0x80010000` | 栈顶 |

程序写完结果区后执行 `ebreak`；核以 trap 退休，驱动停机并打印结果区。
**任何遵守此约定的 C 程序都可以替换 `src/dhry_port.c` 复用整套流程。**

## 输出示例

```text
Dhrystone RV32I on GFSIM   runs=2000   PASS
  results vs golden   : 8/8 match
  cycles              : 2,502,598
  instructions        : 1,870,451
  CPI                 : 1.338
  cycles / run        : 1,251.3
  sim wall time       : 5.773 s
  sim throughput      : 433,521 cycles/s
```

实测基线（pyCircuit 74a0078d，x86 单线程）：每次迭代 **1251 cycles / 935 条指令**，固定开销约 600 cycles；
100 / 500 / 2000 次迭代周期数严格线性。

日志在 `out/logs/sim-N.log`，反汇编在 `out/prog/dhry-N.dis`。

## 注意事项

- `src/dhry_port.c` 是按 Dhrystone 2.1 结构**重建**的版本（原始 netlib 源码当时无法下载）：
  过程、全局状态和字符串与原版对应，但不是逐行原文。
  用作仿真负载和回归没有问题；**cycles/run 不应当作官方 DMIPS 对外引用。**
  拿到原版 `dhry_1.c / dhry_2.c / dhry.h` 后，只需让它写结果区并以 ebreak 结束，即可直接替换。
- 乘除法走 `runtime.c` 的软件实现，其开销计入 cycles/run。
- 仿真吞吐只统计主循环，不含模型构建和复位。
