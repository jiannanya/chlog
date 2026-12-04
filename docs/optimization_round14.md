# 第十四轮性能优化

基线为 `8537b8c`。2026-12-02 在 Apple M4 Max、macOS、Apple clang 17、C++20 `-O3 -DNDEBUG` 上，分别使用 libc++ 的 `std::format` 和 fmt 12.1.0。每个收益值是基线耗时中位数除以本版耗时中位数减一。A、B 是同一个基线可执行文件的两次独立运行，每轮轮换出场顺序。括号表示本版更快的配对轮数。[逐轮数据](optimization_round14_samples.csv)

## 最终结果

| 场景 | std 相对 A / B | fmt 相对 A / B |
|---|---:|---:|
| 1 KiB 可打印 ASCII 填充，缓冲区 | +37.2% (6/6) / +37.9% (6/6) | +47.9% (5/6) / +39.1% (5/6) |
| 1 KiB 可打印 ASCII 填充，拥有字符串的 sink | +16.4% (5/6) / +17.6% (5/6) | +7.3% (4/6) / +7.4% (5/6) |
| 1 KiB JSON 全部为控制字符 | +184.5% (6/6) / +168.8% (6/6) | +224.4% (6/6) / +241.7% (6/6) |
| 每 64 字节一个换行 | +121.0% (9/9) / +116.0% (9/9) | +117.7% (9/9) / +118.8% (9/9) |
| 每 64 字节一个引号 | +153.7% (9/9) / +149.4% (9/9) | +159.6% (9/9) / +159.9% (9/9) |
| 63 B 纯正文，加锁文件 | +20.2% (12/12) / +21.4% (12/12) | +23.2% (12/12) / +30.8% (12/12) |
| 128 B 纯正文，单线程文件 | +22.5% (10/12) / +7.1% (7/12) | +7.2% (11/12) / +5.7% (11/12) |
| 128 B 纯正文，加锁文件 | +4.2% (9/12) / +3.6% (10/12) | +6.3% (12/12) / +7.4% (11/12) |
| 16 KiB 带前缀，单线程文件 | +3.7% (10/12) / +3.3% (10/12) | +5.0% (10/12) / +2.0% (9/12) |
| 128 KiB 带前缀，加锁文件 | +34.3% (12/12) / +35.0% (12/12) | +32.0% (12/12) / +32.2% (12/12) |

两种后端的分配结果一致。经过 16 条预热后，连续写入 96 条带前缀记录，16 KiB 场景从 24 次 C++ 分配（394,896 B）降至 0，128 KiB 从 96 次（12,589,632 B）降至 0。含预热的两个文件分别为 1,835,792 B 和 14,680,848 B。

## 范围与复核

主矩阵由 25 个热路径、21 个 logger 场景和 12 个文件输出场景组成，两个后端共 116 个组合。最终版本每组轮换六轮，热路径设为 80 万次、logger 150 万次、文件 10 万条。文件计时包含刷新和异步排空，每条记录均检查正文。同一时间主机还运行过其他编译和基准进程，16 核主机的系统负载曾超过 40。

回退筛查同时要求相对 A、B 的中位吞吐均下降超过 3%，并且对每组基线均至少 70% 的配对较慢。最终全量触发 0 项。对热路径和 logger 加长到九轮，文件专项在同一进程轮换两次基线和一次本版，连续十二轮，每轮对每个版本测三个批次。上表文件使用这一口径，耗时只统计日志写入和排空，每批次校验文件后再继续下一组。

此外，即使配对胜负分散，只要最终全量的两个中位数都低于基线超过 3%，也再次测量。下表保留并发、中文与文件边界的正负读数。中文填充采用同进程十二轮交错，每轮每个版本跑 12 个 60 万条批次。当前数据支持在这台机器及已测工作负载上停止迭代，仍可见小幅负中位数。

| 独立复核 | std 相对 A / B | fmt 相对 A / B |
|---|---:|---:|
| sync_parallel2 | +6.4% (6/9) / +1.4% (7/9) | -2.3% (0/9) / -7.3% (0/9) |
| sync_parallel4 | +7.2% (6/9) / +3.6% (7/9) | +5.9% (5/9) / +6.7% (5/9) |
| async_4p_q8 | -1.1% (4/9) / -0.2% (5/9) | +0.6% (4/9) / +1.5% (9/9) |
| format_padded_unicode | +5.2% (12/12) / +4.7% (12/12) | +0.1% (7/12) / -0.9% (5/12) |
| sync_mt_message_129 | -0.8% (3/12) / -4.7% (4/12) | -3.4% (2/12) / -0.3% (6/12) |
| async_mt_message_1024 | -0.4% (7/12) / +1.1% (9/12) | -1.1% (4/12) / -0.1% (6/12) |

fmt 双 sink 在独立进程复核中九轮均慢，两个基线分别为 −2.3% 和 −7.3%。使用同一个双 sink 基准函数在同进程四路交错后，结果为 −0.5%（8/12）和 +1.5%（9/12）。std 同项为 +1.9%（4/12）和 +1.0%（4/12）。

密度专项覆盖两种输出类型，每 64 字节分别含 0、1、8、9、16、32、64 个转义。最终两个后端共 28 个组合。加长的独立进程补测中，std 单生产者 `async_mt` 达到回退判据，相对 A / B 为 -11.8% (2/9) / -7.5% (1/9)。在同一进程交替运行原基准函数，每个版本每轮四批、每批 110 万条，共十二轮，结果为 +3.6% (7/12) / +5.9% (7/12)。恢复通用短复制的原实现，相对交付实现的中位吞吐变化为 -2.5%。两种测量未复现同方向的稳定回退，独立进程的负值仍保留。所有密度专项均校验输出内容。原始 CSV 共 18,519 行测量数据，含候选、基线及专项。

前一版组合在主矩阵中有 48 个组合相对 A、B 的中位数都为负，全部做了额外测量。std 四 sink 从首轮的 −42.0% / −40.2% 收敛到九轮的 −1.1% / 0.0%。fmt 的中文填充从 −28.5% / −29.6% 收敛到同进程十二轮的 −1.1% / −1.4%。四生产者、容量 8 的阻塞队列在同进程测量中，std 为 +2.8% / +0.7%，fmt 为 +2.3% / +1.7%。并行调度与队列实现沿用基线。

该组合的 std 加锁 128 B 纯正文在独立进程中慢 3.6% / 4.6%，同进程复核为 −0.2% / +0.2%。只把 64～128 B 改为定长复制虽然加快了 128 B，却使 fmt 63 B 比该组合慢 3.6%（12 轮中 10 轮较慢）。最终将缓冲区内的短记录按实际长度复制，并逐字节验证了 0～260 B。

## 实现与取舍

- **JSON 转义。** 在小端 AArch64 NEON 路径上，64 字节中超过八个字符需要转义时，从按字节值索引的 2 KiB 常量表取编码，整块追加。每个表项占八字节，最长转义占六字节，临时区预留两个字节容纳最后一次写入。稀疏块向可预留尾部的输出一次提交普通文本和随后的转义。32～64 字节的普通文本用两个定长复制覆盖。输入和输出都在各自的有效范围内。
- **字段填充。** 把每个字节减去 ASCII 空格并转成无符号字节，最大值小于等于 94 即整段可打印。这个归约允许编译器向量化。中文宽度和回落到格式化后端的规则沿用基线实现。
- **文件输出。** 带前缀的大正文超出 8 KiB 可复用块上限时，已分配到容量上限的文件缓冲区可以分别接收前缀和正文。正文达到配置的文件缓冲容量时，先准备换行空间并排空挂起字节，再直接把正文交给文件。128 B 以内的连续短记录在已分配缓冲区里按长度复制，避免每条进入通用变长复制。带前缀的普通记录仍在同一缓冲区里组装。文件基准会检查条数、正文、文件大小和投递统计。回归测试另外逐字节比对前缀、嵌入的 NUL、轮转和边界。
- **淘汰的候选。** 合并并行 sink 的完成计数使 std 双 sink 的首轮中位吞吐下降约 20%。小队列满时先轮询就绪标记，在两个后端的单生产者复测中都慢于基线 A。密集 JSON 展开成多条独立写入链、仅给稀疏转义换查找表、无条件拆写普通文件记录，均在相邻场景出现代价。把 JSON 的 32～64 B 复制策略应用到所有字段，虽加快中等长度字段，却使 std 的 16 B、24 B 和 65 B 字段分别慢 7.4%、6.7%、7.0%，各八轮均慢。强制 ASCII 扫描不内联使 fmt 的短填充慢 5.3%（九轮中八轮较慢）。

停止点取决于相邻场景。仅对 64～128 B 做定长复制会损失 63 B，推广到所有格式化调用会损失短字段，调整小队列与并行任务完成计数也有可复现的代价。最终把复制限定在对应的 JSON 和文件写入路径。

## 验证与复现

std、fmt、关闭架构专用 SIMD、这三种配置的 ASan+UBSan，以及 TSan 共七种构建，各通过 12 项 CTest，包含安装包及消费方编译。Rosetta x86_64 另行通过 formatting、fastformat、files、hotpaths。两个后端还验证了大正文首条分配失败，以及有缓冲数据时渲染分配失败，都能保留先前记录并继续写下一条。两种后端的常规渲染探针各运行 8,000 次，24 行结果剔除耗时后均与基线一致。通过 CMake 构建的文件基准和分配探针也已实际运行。

基准可按以下命令运行。比较时把同一份驱动分别编译到基线和本版的头文件，并让 `--revision B` 再指向 A 的二进制。fmt 构建额外指定 `CHLOG_USE_FMT=1` 并链接 fmt。

```sh
mkdir -p build-r14-repro/base/chlog
git show 8537b8c:include/chlog/chlog.hpp > build-r14-repro/base/chlog/chlog.hpp
c++ -std=c++20 -O3 -DNDEBUG -pthread -Ibuild-r14-repro/base benchmarks/hotpaths_bench.cpp -o build-r14-repro/base-hot
c++ -std=c++20 -O3 -DNDEBUG -pthread -Iinclude benchmarks/hotpaths_bench.cpp -o build-r14-repro/current-hot
python3 tools/benchmark_compare.py --driver hotpaths --iterations 900000 --repeats 6 \
  --revision A=build-r14-repro/base-hot --revision B=build-r14-repro/base-hot \
  --revision current=build-r14-repro/current-hot --output build-r14-repro/hot.csv
c++ -std=c++20 -O3 -DNDEBUG -pthread -Iinclude benchmarks/output_bench.cpp -o build-r14-repro/output
build-r14-repro/output 800 --file-case sync_mt pattern 131072
c++ -std=c++20 -O3 -DNDEBUG -pthread -Iinclude benchmarks/render_bench.cpp -o build-r14-repro/render
build-r14-repro/render --file-allocations
```

密度专项用 1 KiB 正文，控制字符、引号和反斜杠的位置按固定步长分布。输出分别使用记录缓冲区和 `std::string`。驱动在计时前用独立参考值逐字节核对输出，并在计时内读取结果计算校验和。[密度驱动](optimization_round14_density.cpp)

同进程文件对照可在上述命令之后运行。每个头文件单独编译，使用独立命名空间，同一进程中的三路测量共用同一目录和文件系统。[配对驱动](optimization_round14_file_pair.cpp)

```sh
c++ -std=c++20 -O3 -DNDEBUG -pthread -Ibuild-r14-repro/base -Dchlog=chlog_base -DCHLOG_FILE_PROBE=baseline -c docs/optimization_round14_file_pair.cpp -o build-r14-repro/baseline.o
c++ -std=c++20 -O3 -DNDEBUG -pthread -Iinclude -Dchlog=chlog_current -DCHLOG_FILE_PROBE=current -c docs/optimization_round14_file_pair.cpp -o build-r14-repro/current.o
c++ -std=c++20 -O3 -pthread docs/optimization_round14_file_pair.cpp build-r14-repro/baseline.o build-r14-repro/current.o -o build-r14-repro/pair
build-r14-repro/pair 128 1 0 100000
```

原始数据中 `publish` 是交付实现，`shipping` 是它的全量验收，`shipcheck`、`approved*`、`shipdensity*`、`pubunicode`、`asyncpair`、`poolpair` 和 `finish` 是它的专项。`accept`、`retest*`、`largechange`、`colocate`、`coqueue`、`pairship*` 记录加入短文件记录复制优化之前的组合 `r14`。`widecopy`、`medium`、`filepair*`、`copyedge*`、`blockcopy*` 和 `coldscan` 是相邻方案及边界对照。`final` 是更早的初次组合。`layout`、`follow-extra` 两组早期驱动在 `bytes` 列记录抽样校验和。文件配对表中的每行是同一轮内各批次的耗时之和。
