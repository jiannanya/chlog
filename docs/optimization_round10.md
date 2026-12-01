# 第十轮：持续性能迭代与收益收敛

2026-12-01。基线为第九轮最终头文件，而不是第八轮提交。沿用公开日志行为，新增文件缓冲容量可选参数和禁用 SIMD 的构建开关。

## 保留的改动

1. 单个 `std::string` / `std::string_view` 的静态 ASCII 宽度与对齐快速路径：支持左右/居中对齐和单字节填充，宽度限定 1–65535。完整验证成功后才输出；Unicode、控制字符、动态宽度、精度、索引及自定义格式仍交给原后端。可向量化的 ASCII 检查减少长字段扫描成本。
2. 两个内置默认模板直接渲染，省去每个 sink 的模板编译和每条日志的快照锁/引用计数。任意自定义模板仍保持完整快照发布与并发配置语义。
3. JSON 普通文本批量扫描；AArch64 NEON 路径一次分类多个字节，其他平台保留 `memcpy` 读取的可移植字扫描。密集转义仍按连续转义段处理。`CHLOG_DISABLE_SIMD=1` 可强制回退。
4. 局部文本缓冲从 512 B 提高到 2 KiB，使常见 1 KiB 正文及格式化结果直接留在栈上。超过此大小仍使用已有的双块、每块不超过 8 KiB 的线程局部复用。
5. 文件缓冲按需从最多 4 KiB 增长到默认 64 KiB；大写入可直接输出。三个文件 sink 的末尾可选参数允许设置其他正容量。保留 flush、close、轮转、完整记录及错误计数行为。

## 测量方法

Apple M4 Max，macOS，Apple clang 17；fmt 12.1.0。所有版本使用同一份本轮基准源码，`-std=c++20 -O3 -DNDEBUG -pthread`，分别编译 std 与 fmt；不让 spdlog 检测隐式切换后端。
六轮交替并反转版本顺序：日志每项 3,000,000 次，热点每项 1,000,000 次，文件输出每项 100,000 条。热点里的 daily 文件测试按驱动上限执行。
异步/并行计时包含排空，文件包含 flush，并逐行校验输出。最终计时期间不同时运行本任务的编译和 sanitizer。没有独占机器或固定 CPU 核心，期间观察到其他项目的 CPU 基准进程；调度及文件缓存噪声仍然存在。
表格使用 `基线耗时中位数 / 新耗时中位数 - 1` 表示吞吐变化；括号是六个同轮比较中的胜出次数。局部操作的加速倍数不能换算成任意应用的整体提升。

稳定收益包括：1 KiB 静态补齐约为第九轮的 10.1 倍（std）/ 96.3 倍（fmt）；默认模板快 25%–28%；普通 ASCII/UTF-8 JSON 扫描约为 2.8–2.9 倍；完整文件输出约为 2.6–6.0 倍。上述局部倍数对应具体基准，所有正负结果列于下面的主表。

## 完整日志路径

| 场景 | std 吞吐变化 | fmt 吞吐变化 |
|---|---:|---:|
| filtered_out | +2.6% (4/6) | +0.1% (2/6) |
| sync_st | +3.2% (5/6) | -2.3% (2/6) |
| sync_mt | +4.3% (5/6) | -1.0% (3/6) |
| sync_parallel1 | +3.8% (5/6) | +1.9% (5/6) |
| sync_parallel2 | +2.0% (4/6) | +0.6% (4/6) |
| sync_parallel4 | -1.2% (2/6) | +0.8% (4/6) |
| async_mt | -1.1% (2/6) | +0.1% (3/6) |
| async_4p | -5.2% (1/6) | +1.9% (4/6) |
| sync_st_literal | -0.2% (1/6) | +2.1% (5/6) |
| sync_mt_literal | -0.8% (2/6) | +1.8% (4/6) |
| async_mt_literal | +0.6% (4/6) | +3.4% (4/6) |
| sync_st_payload128 | +1.1% (4/6) | -0.5% (2/6) |
| sync_mt_payload128 | -2.3% (1/6) | +3.2% (4/6) |
| sync_st_payload1024 | -1.6% (3/6) | +5.8% (5/6) |
| sync_mt_payload1024 | -1.9% (2/6) | +6.2% (5/6) |
| async_mt_payload128 | -1.2% (2/6) | +2.7% (4/6) |
| async_mt_payload1024 | -0.6% (4/6) | -0.5% (3/6) |
| async_mt_q8 | +2.6% (4/6) | +4.9% (6/6) |
| async_4p_q8 | +0.8% (4/6) | +0.9% (5/6) |
| async_mt_weighted | +1.0% (3/6) | -0.6% (2/6) |
| async_4p_weighted | +3.1% (4/6) | +5.0% (5/6) |

原始样本：[std](optimization_round10_loggers_std.csv)、[fmt](optimization_round10_loggers_fmt.csv)。

## 格式化与渲染热点

| 场景 | std 吞吐变化 | fmt 吞吐变化 |
|---|---:|---:|
| bare_integer | +7.1% (5/6) | -0.5% (3/6) |
| format_specs | +5.8% (4/6) | -1.3% (3/6) |
| format_long | +908.4% (6/6) | +9532.6% (6/6) |
| format_long_owning | +442.9% (6/6) | +6150.3% (6/6) |
| format_padded_short | +198.0% (6/6) | +470.8% (6/6) |
| format_padded_unicode | +4.9% (3/6) | -6.2% (0/6) |
| format_string_prefix | +7.4% (3/6) | -5.4% (2/6) |
| runtime_specs | +10.4% (4/6) | +1.9% (3/6) |
| async_pattern_8 | +0.4% (3/6) | -2.5% (2/6) |
| async_pattern_32 | -0.0% (3/6) | -1.5% (2/6) |
| sync_default_pattern_mt | +27.5% (6/6) | +25.1% (6/6) |
| sync_default_pattern_st | +25.7% (6/6) | +28.3% (6/6) |
| thread_ids_1 | -0.0% (3/6) | -0.9% (2/6) |
| thread_ids_8 | +0.9% (4/6) | +0.2% (4/6) |
| thread_ids_32 | -2.3% (2/6) | -1.2% (2/6) |
| thread_ids_64 | -6.2% (2/6) | +3.5% (3/6) |
| thread_ids_96 | -1.2% (2/6) | +0.6% (4/6) |
| json_ascii | +180.3% (6/6) | +186.8% (6/6) |
| json_controls | -0.8% (1/6) | -1.3% (1/6) |
| json_mixed | +38.4% (6/6) | +39.2% (6/6) |
| json_sparse | +176.5% (6/6) | +163.2% (6/6) |
| json_quotes | +43.9% (6/6) | +42.7% (6/6) |
| json_utf8 | +188.9% (6/6) | +177.0% (6/6) |
| daily_128 | +480.2% (6/6) | +366.2% (6/6) |
| daily_4096 | +766.9% (6/6) | +188.9% (6/6) |

原始样本：[std](optimization_round10_hotpaths_std.csv)、[fmt](optimization_round10_hotpaths_fmt.csv)。

## 完整文件输出

| 场景 | std 吞吐变化 | fmt 吞吐变化 |
|---|---:|---:|
| sync_st_message_128 | +310.3% (6/6) | +331.1% (6/6) |
| sync_mt_message_128 | +274.5% (6/6) | +263.9% (6/6) |
| async_mt_message_128 | +195.7% (6/6) | +185.8% (5/6) |
| sync_st_pattern_128 | +186.4% (6/6) | +193.3% (6/6) |
| sync_mt_pattern_128 | +183.4% (6/6) | +195.2% (6/6) |
| async_mt_pattern_128 | +174.5% (6/6) | +164.3% (6/6) |
| sync_st_message_1024 | +495.6% (6/6) | +478.7% (6/6) |
| sync_mt_message_1024 | +473.6% (6/6) | +483.8% (6/6) |
| async_mt_message_1024 | +258.8% (6/6) | +288.4% (6/6) |
| sync_st_pattern_1024 | +389.9% (6/6) | +408.6% (6/6) |
| sync_mt_pattern_1024 | +350.8% (6/6) | +414.9% (6/6) |
| async_mt_pattern_1024 | +247.5% (6/6) | +276.9% (6/6) |

原始样本：[std](optimization_round10_output_std.csv)、[fmt](optimization_round10_output_fmt.csv)。

## 负向结果复核与撤回对齐

先前保留 128 B 队列对齐的全量对照中，std 部分异步场景出现 13%–26% 回退。该版本原始记录保留在 [full128](optimization_round10_candidates/full128/)。随后对每个场景分别紧邻运行三个版本，每项 5,000,000 条、六轮交替顺序。下表列出恢复 64 B 的版本相对于第九轮、相对于 128 B 候选的吞吐变化；它促使最终撤回对齐改动，正文所有主表随后用最终头文件重新测量。

| 场景 | std vs r9 | fmt vs r9 | std vs 128 B | fmt vs 128 B |
|---|---:|---:|---:|---:|
| sync_parallel2 | +2.5% (4/6) | -0.2% (1/6) | +1.3% (5/6) | -0.5% (2/6) |
| async_mt | +37.5% (6/6) | +34.9% (6/6) | +37.3% (6/6) | +34.5% (6/6) |
| async_4p | +0.1% (3/6) | +0.0% (3/6) | +2.3% (5/6) | +1.0% (3/6) |
| async_mt_literal | +2.6% (5/6) | -3.0% (1/6) | +0.6% (5/6) | +0.1% (5/6) |
| async_mt_payload128 | +4.5% (4/6) | +1.4% (4/6) | +4.3% (5/6) | +10.0% (5/6) |
| async_mt_payload1024 | +0.3% (2/6) | -0.8% (1/6) | +1.2% (5/6) | +2.9% (6/6) |
| async_mt_q8 | -1.8% (0/6) | +0.8% (4/6) | +0.4% (2/6) | +0.5% (5/6) |
| async_4p_q8 | +5.1% (6/6) | +0.1% (2/6) | +1.7% (4/6) | +0.6% (4/6) |

原始三版本样本：[std](optimization_round10_candidates/alignment-isolated-std.csv)、[fmt](optimization_round10_candidates/alignment-isolated-fmt.csv)。其中 `r10` 表示中间的 128 B 候选，`ring64` 表示恢复 64 B 的版本。最终主表中的 `r10` 才是最后交付版本。

较大回退没有在紧邻运行中普遍重现；64 B 相比 128 B 在单生产者异步中稳定提升约 35%–37%，在其他复核路径基本持平或改善。因此撤回此前仅在局部试验中看好的 128 B 方案，减少额外空间，也不将对齐理论当作实测收益。

该复核的局部 35%–37% 增幅没有在最终全量测试中稳定重现，因此不作为最终异步吞吐提升的宣传值。最终仍有负向项：std 四生产者异步 -5.2%；fmt Unicode 补齐 -6.2%、字符串前后缀 -5.4%；std 的 64 个交错线程 ID 查询 -6.2%。密集 JSON 转义分别为 -0.8% / -1.3%，fmt 的 8/32 生产者模板场景为 -2.5% / -1.5%。这些记录没有删除，也不能因为其他场景加速就认为所有路径都更快。Unicode 的额外快速路径探测有实际成本；提前判断的候选又拖慢 ASCII，故保留当前取舍。其余小幅变化在非隔离主机上不能全部归因于实现。

## 空间、延迟与适用边界

- 每个活跃局部文本缓冲额外占用 1.5 KiB 栈空间；日志调用和 sink 渲染可能各有一个缓冲，不能把这解释为进程仅增加 1.5 KiB。4 KiB 内联缓冲未带来一致收益，因此未继续扩大。
- 文件缓冲不再为每个 sink 固定限制在 4 KiB。繁忙 sink 最多保留默认 64 KiB 待写数据；增长期间新旧块短暂共存。低流量且经常 flush 的 sink 通常仍停留在 4 KiB。传入 `4096` 可恢复原内存上限；更大的容量是显式的工作负载取舍。flush 使数据离开用户态缓冲，不等于 fsync 持久化。
- Unicode 和通用格式仍承担后端成本，快速路径探测也可能带来少量开销。线程 ID 工作集超过 64 项仍会有缓存替换；本轮没有无限扩大 TLS。
- 保留现有阻塞/丢弃策略、顺序、错误处理和日志元数据；没有用丢日志、提前结束排空、改变格式或异步化同步 API 来换取成绩。

## 进一步候选与停止依据

本轮不是只测试一个变体就停止。候选数据记录在 [实验目录](optimization_round10_candidates/)，最终版本与基线的完整对照另列，避免将最好的一次微基准当成最终收益。

| 方向 | 比较范围与结论 | 原始样本 |
|---|---|---|
| 任务队列与同步 | 全局 128 B 对齐、普通 mutex/condition_variable、批量 push 复制没有一致净收益；环形队列 128 B 对齐的初步收益在最终三版本复核中未重现，恢复原 64 B，对单生产者异步更有利 | [初筛](optimization_round10_candidates/scheduling-probe.csv)、[对齐复核](optimization_round10_candidates/ring-confirm.csv) |
| 等待策略 | 延长等待或纯忙等能改善部分四生产者场景，但小队列单生产者会回退；更高忙等也增加 CPU 成本，不修改默认策略 | [等待](optimization_round10_candidates/convergence-loggers.csv)、[纯轮询](optimization_round10_candidates/poll-probe.csv) |
| 栈缓冲 | 512/1024/2048 B 比较后保留 2048 B；4096 B 没有跨场景一致收益，增加每次调用栈空间 | [初筛](optimization_round10_candidates/stack-probe.csv)、[4096 B](optimization_round10_candidates/convergence-hotpaths.csv) |
| 文件缓冲 | 4/8/16/64 KiB 到 64 KiB 有明显收益；256 KiB 仍能改善部分文件场景，但内存再乘 4；1 MiB 已出现回退。容量开放给调用方，默认停在 64 KiB | [初筛](optimization_round10_candidates/file-probe.csv)、[容量边界](optimization_round10_candidates/file-knee.csv) |
| ASCII 检查 | 无早退的字归约可由编译器向量化，明显改善长字段；逐字节写法更慢，手写 NEON 无额外收益 | [归约](optimization_round10_candidates/convergence-hotpaths.csv)、[逐字节](optimization_round10_candidates/last-candidates.csv)、[NEON](optimization_round10_candidates/simd-probe.csv) |
| JSON 扫描 | 普通字分类合并、16 B 扫描减少分支；数组形式的“向量化”没有得到有效代码。AArch64 NEON 明显胜出；扩展到 64 B 批量仍有收益 | [初筛](optimization_round10_candidates/json-probe.csv)、[字扫描](optimization_round10_candidates/jsonscan.csv)、[NEON](optimization_round10_candidates/simd-probe.csv)、[16/32/64 B](optimization_round10_candidates/neon-knee.csv) |
| 更大 SIMD 批量 | 128 B 对纯 ASCII 相比 64 B 再快约 19%，但混合转义慢约 6%；256 B 混合/引号文本慢约 7%–8%。保留 64 B 的均衡方案 | [64/128/256 B](optimization_round10_candidates/neon-final-knee.csv) |
| 通用格式输出迭代器 | 尝试避免最后一次 owning string 分配。通用静态/运行时格式与基础路径约 ±1%，Unicode 约 +4%；没有普遍吞吐改善，不引入额外适配路径 | [最终候选](optimization_round10_candidates/general-format.csv) |
| Unicode 提前拒绝 | 将 ASCII 探测提前到调用处，Unicode 改善约 3%–6%，但短 ASCII 补齐在两个后端的六轮中都回退约 5%–6%，不是净改进，未采用 | [std](optimization_round10_candidates/unicode-guard-std.csv)、[fmt](optimization_round10_candidates/unicode-guard-fmt.csv) |

因此这里的“收敛”是：在当前 API 语义、本机代表性工作负载和合理默认内存/CPU 成本下，已经覆盖格式化、渲染、分配、文件、单/多生产者、并行 sink 与回压路径；剩余已测试候选主要是噪声、小收益，或以其他场景性能和资源换收益。继续针对某个特定负载定制仍可能变快，例如加大文件缓冲或纯文本扫描批量，但已不构成通用默认值的净改进。不能据此证明所有机器、输入分布与延迟指标的数学最优。

## 正确性与分配验证

| 本机配置 | 测试结果 |
|---|---|
| Release / std | 12/12 |
| Release / fmt | 12/12 |
| Release / 强制可移植扫描 | 12/12 |
| ASan + UBSan / std | 12/12 |
| ASan + UBSan / fmt | 12/12 |
| ASan + UBSan / 强制可移植扫描 | 12/12 |
| TSan / std | 12/12 |

[完整测试记录](optimization_round10_validation.txt)。每组包含独立安装包消费者检查；sanitizer 作用于主测试二进制，包消费者是普通 Release 构建。构建无编译警告。本机结果不代表 Windows/Linux CI 已运行。
新增测试将输出与真实格式后端/原模板解释器比对，覆盖所有 256 个字节、80 个 JSON 偏移、短尾、ASCII/Unicode/NUL、对齐填充、拒绝语法、栈/堆边界，以及 owning/view/async/parallel 四种交付路径。默认模板并发切换只能产生完整旧/新结果。文件测试覆盖 1 B 到 128 KiB 的容量、小缓冲后接大写入、flush、close/reopen、析构排空及原有轮转/失败处理。

分配探针每项执行 20,000 次，std/fmt 都验证了 1 KiB 静态补齐零次 C++ 堆分配；长记录渲染热身后仍零次逐条分配。64 KiB 文件配置初始分配 4,096 B，需要增长时再分配 65,536 B；4 KiB 配置不会增长。65,536 槽位队列本机为 4,736,064 B / 10 次分配，与第九轮相同。
这些指标只统计 C++ new，不统计所有 malloc 或 RSS。通用动态格式仍可能分配：本机 std 后端 1 KiB 动态宽度探针仍为每条两次分配；fmt 同场景热身后为零，16 KiB 格式两者仍会分配。未把受限快速路径的结果推广到任意格式。
原始诊断：[std](optimization_round10_allocations_std.txt)、[fmt](optimization_round10_allocations_fmt.txt)。

## 复现

第九轮未单独提交，因此随报告保存了[从 dc392e7 恢复第九轮头文件的补丁](optimization_round10_r9.patch)。基线 SHA-256 为 `2edeedf2b3ab270cd87acfb1cb54f00a4fe1b1bd3bc0abf1b8d21574c569c2e5`。

```sh
mkdir -p build-r10/reproduce/r9/include/chlog build-r10/reproduce/bin
git show dc392e7:include/chlog/chlog.hpp > build-r10/reproduce/r9/include/chlog/chlog.hpp
patch build-r10/reproduce/r9/include/chlog/chlog.hpp < docs/optimization_round10_r9.patch
shasum -a 256 build-r10/reproduce/r9/include/chlog/chlog.hpp
c++ -std=c++20 -O3 -DNDEBUG -pthread -I build-r10/reproduce/r9/include \
  benchmarks/loggers_bench.cpp -o build-r10/reproduce/bin/r9-loggers
c++ -std=c++20 -O3 -DNDEBUG -pthread -I include \
  benchmarks/loggers_bench.cpp -o build-r10/reproduce/bin/r10-loggers
python3 tools/benchmark_compare.py --driver loggers --iterations 3000000 --repeats 6 \
  --revision r9=build-r10/reproduce/bin/r9-loggers \
  --revision r10=build-r10/reproduce/bin/r10-loggers --output build-r10/reproduce/loggers.csv
# hotpaths：两版本改用 benchmarks/hotpaths_bench.cpp，driver=hotpaths，iterations=1000000。
# output：两版本改用 benchmarks/output_bench.cpp，driver=output，iterations=100000。
# fmt：两版本同时加 -DCHLOG_USE_FMT=1 及同一套 fmt include/library 参数。
cmake -S . -B build-r10/reproduce/std -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_spdlog=ON
cmake --build build-r10/reproduce/std -j 3
ctest --test-dir build-r10/reproduce/std --output-on-failure
# 独立构建目录：fmt 增加 -DCHLOG_USE_FMT=ON；可移植路径增加 -DCHLOG_DISABLE_SIMD=ON。
# ASan/UBSan：RelWithDebInfo，-DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"。
# TSan：RelWithDebInfo，-DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer"。
```

最终头文件 SHA-256：`865b4baf08560fcb5757f2d16ee11b8d2236820f76b26d65cc59868cc6a11220`。
