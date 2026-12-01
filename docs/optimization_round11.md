# 第十一轮：回退归因与单字符串路由修正

2026-12-01。针对第十轮报告的约 5%–6% 回退继续排查，目标是减少实际回退，同时保住已获得的 ASCII 补齐、默认模板、JSON 和文件吞吐收益。本轮基线为第十轮最终头文件；另外用第九轮作为回退发生前的参照。公开 API、缓冲上限、队列算法和线程 ID 缓存均未改变。

## 先确认哪些回退可复现

先对原第九/十轮二进制独立运行八轮对照，每项 10,000,000 次，交替并反转顺序。各版本使用同一驱动；表中为吞吐变化 `旧耗时中位数 / 新耗时中位数 - 1`，括号为同轮胜出次数。

| 场景，第十轮 vs 第九轮 | std | fmt |
|---|---:|---:|
| Unicode 补齐 | -5.4% (0/8) | -5.6% (0/8) |
| 字符串前后缀 | -3.3% (1/8) | -4.5% (0/8) |
| 四生产者异步 | +2.6% (6/8) | +2.2% (5/8) |
| 64 个交错线程 ID | +9.1% (6/8) | +3.9% (5/8) |

字符串两项稳定重现；原先四生产者和线程 ID 的负向变化未重现。原始样本：[热点 std](optimization_round11_candidates/baseline-hotpaths-std.csv)、[热点 fmt](optimization_round11_candidates/baseline-hotpaths-fmt.csv)、[异步 std](optimization_round11_candidates/baseline-loggers-std.csv)、[异步 fmt](optimization_round11_candidates/baseline-loggers-fmt.csv)。

## 实际修正

原来的单字符串调用先试 `submit_bare()`，失败后再试 `submit_padded()`。两个函数都带有 2 KiB 局部输出缓冲；Unicode 补齐最终还要落到通用后端。仅在调用处加一次 Unicode 判断，会让短 ASCII 承担额外检查，上轮已测出约 5%–6% 代价。

本轮合并普通单字段与补齐格式的路由，先确定是否属于支持的语法，再进入独立的输出函数。路由保留在调用处；输出函数保持独立，避免被拒绝的输入进入输出缓冲栈帧。普通字符串和补齐输出分别实例化，普通字符串不再执行填充数量分支。Unicode 首字节只检查一次；完整 ASCII 校验仍保留，字符串中间出现非 ASCII 或控制字符也会正常回退。

fmt 的补齐描述利用既有的 65535 宽度上限，将左右数量存为 16 位，本机结构从 40 B 缩至 24 B。std 保留原生 `size_t` 数量：后续对照表明，紧凑表示会拖慢其短 ASCII 补齐约 6%，因此只在 fmt 使用紧凑表示。前后缀偏移始终是 `size_t`。没有缩小正文长度上限，没有实现新的 Unicode 宽度算法，也没有改变错误时输出原始格式文本的行为。

尝试过仅拆分函数、共享普通/补齐输出、重复的前置检查等方案；它们容易把 Unicode 收益转移为 ASCII 或 owning 路径回退。候选数据：[初筛 std](optimization_round11_candidates/probe-std.csv)、[初筛 fmt](optimization_round11_candidates/probe-fmt.csv)、[单次路由 std](optimization_round11_candidates/single-std.csv)、[单次路由 fmt](optimization_round11_candidates/single-fmt.csv)、[紧凑描述 std](optimization_round11_candidates/compact-std.csv)、[紧凑描述 fmt](optimization_round11_candidates/compact-fmt.csv)。[按后端选择计数表示](optimization_round11_candidates/backend-plan-std.csv)进一步消除了 std 短 ASCII 的代价。以下主表全部重新编译最终代码测量。

## 最终测量方法

Apple M4 Max、macOS、Apple clang 17，fmt 12.1.0，`-std=c++20 -O3 -DNDEBUG -pthread`。最终二进制使用相同基准源码，不通过 spdlog 检测隐式切换后端。目标两项使用第九/十/十一轮三版本、每项 10,000,000 次、八轮交替顺序；收益保护使用第十/十一轮，热点每项 1,000,000 次，日志每项 3,000,000 次，文件每项 100,000 条，各六轮。daily 热点按驱动上限 20,000 条执行。

异步/并行计时包含排空，文件包含 flush 并逐行校验。测量时不同时运行本任务的编译或 sanitizer，但没有独占机器或固定 CPU 核心；测试期间观察到其他项目的 Redis、分配器和解析器性能进程；小幅变化不能全部归因于代码。保留所有正负样本，不把某个局部倍数外推为应用整体加速。

## 两项回退的最终三版本复核

| 场景 | std vs 第十轮 | fmt vs 第十轮 | std vs 第九轮 | fmt vs 第九轮 |
|---|---:|---:|---:|---:|
| format_padded_unicode | +0.2% (5/8) | +6.6% (8/8) | -2.9% (2/8) | +0.2% (5/8) |
| format_string_prefix | +5.6% (8/8) | +4.3% (7/8) | +1.9% (7/8) | +1.7% (5/8) |

原始样本：[std](optimization_round11_targets_std.csv)、[fmt](optimization_round11_targets_fmt.csv)。

fmt Unicode 补齐的原约 5%–6% 回退已在目标复核中消除；字符串前后缀在两个后端也恢复并略超过第九轮。std Unicode 仍比第九轮慢约 2.9%，本轮未将它完全消除。前后缀 std 在后面的短全量样本中还有 -1.5%，因此收益应以长样本目标对照和完整样本一起判断，不能保证每次调用或每组驱动都变快。

## 收益保护：格式与渲染

| 场景，第十一轮 vs 第十轮 | std | fmt |
|---|---:|---:|
| bare_integer | -1.0% (3/6) | +0.7% (4/6) |
| format_specs | +1.8% (5/6) | -2.5% (0/6) |
| format_long | +0.6% (4/6) | +3.1% (6/6) |
| format_long_owning | -0.0% (3/6) | -0.6% (3/6) |
| format_padded_short | +5.3% (4/6) | +2.7% (4/6) |
| format_padded_unicode | +0.3% (4/6) | +7.8% (6/6) |
| format_string_prefix | -1.5% (1/6) | +7.6% (5/6) |
| runtime_specs | -2.2% (1/6) | -0.6% (3/6) |
| async_pattern_8 | +0.0% (4/6) | -0.1% (1/6) |
| async_pattern_32 | -0.6% (1/6) | +0.2% (4/6) |
| sync_default_pattern_mt | +0.5% (4/6) | -0.2% (2/6) |
| sync_default_pattern_st | +0.9% (4/6) | +0.9% (5/6) |
| thread_ids_1 | +0.2% (2/6) | -0.7% (2/6) |
| thread_ids_8 | -1.3% (1/6) | -2.5% (2/6) |
| thread_ids_32 | -0.3% (3/6) | -0.4% (2/6) |
| thread_ids_64 | -1.6% (2/6) | +8.1% (4/6) |
| thread_ids_96 | +0.5% (1/6) | +1.7% (4/6) |
| json_ascii | +0.2% (2/6) | -0.8% (3/6) |
| json_controls | +0.6% (3/6) | +0.4% (4/6) |
| json_mixed | +2.4% (4/6) | -1.2% (3/6) |
| json_sparse | -0.1% (3/6) | +0.6% (4/6) |
| json_quotes | +0.9% (4/6) | +1.2% (4/6) |
| json_utf8 | -0.1% (4/6) | +1.7% (4/6) |
| daily_128 | -3.2% (2/6) | +1.7% (3/6) |
| daily_4096 | +1.1% (3/6) | +3.5% (5/6) |

原始样本：[std](optimization_round11_hotpaths_std.csv)、[fmt](optimization_round11_hotpaths_fmt.csv)。

## 收益保护：完整日志路径

| 场景，第十一轮 vs 第十轮 | std | fmt |
|---|---:|---:|
| filtered_out | -2.5% (1/6) | -2.1% (2/6) |
| sync_st | -0.9% (2/6) | -0.5% (1/6) |
| sync_mt | -0.2% (4/6) | +0.5% (5/6) |
| sync_parallel1 | -1.3% (1/6) | +1.7% (5/6) |
| sync_parallel2 | +5.8% (5/6) | +2.2% (4/6) |
| sync_parallel4 | +4.5% (5/6) | +1.7% (3/6) |
| async_mt | +1.5% (4/6) | -1.2% (1/6) |
| async_4p | +0.0% (2/6) | -2.6% (2/6) |
| sync_st_literal | -0.4% (3/6) | -1.3% (3/6) |
| sync_mt_literal | -0.3% (2/6) | +0.9% (3/6) |
| async_mt_literal | +7.3% (4/6) | -2.2% (2/6) |
| sync_st_payload128 | -1.7% (1/6) | -0.0% (2/6) |
| sync_mt_payload128 | -4.7% (1/6) | -0.6% (0/6) |
| sync_st_payload1024 | -4.6% (1/6) | -0.0% (3/6) |
| sync_mt_payload1024 | -4.8% (0/6) | -0.5% (1/6) |
| async_mt_payload128 | +2.4% (4/6) | -1.4% (1/6) |
| async_mt_payload1024 | -0.8% (2/6) | -0.1% (4/6) |
| async_mt_q8 | -0.2% (4/6) | +2.6% (6/6) |
| async_4p_q8 | +3.3% (3/6) | -1.4% (3/6) |
| async_mt_weighted | -5.4% (3/6) | -4.8% (2/6) |
| async_4p_weighted | -0.6% (4/6) | -3.5% (3/6) |

原始样本：[std](optimization_round11_loggers_std.csv)、[fmt](optimization_round11_loggers_fmt.csv)。

## 收益保护：文件输出

| 场景，第十一轮 vs 第十轮 | std | fmt |
|---|---:|---:|
| sync_st_message_128 | -2.7% (1/6) | +0.4% (4/6) |
| sync_mt_message_128 | -1.1% (3/6) | -5.1% (0/6) |
| async_mt_message_128 | -0.4% (2/6) | -2.5% (1/6) |
| sync_st_pattern_128 | -4.4% (3/6) | -1.9% (2/6) |
| sync_mt_pattern_128 | -0.3% (3/6) | +2.1% (4/6) |
| async_mt_pattern_128 | -0.1% (2/6) | -0.0% (3/6) |
| sync_st_message_1024 | -3.7% (0/6) | -1.1% (3/6) |
| sync_mt_message_1024 | -2.2% (1/6) | -0.5% (4/6) |
| async_mt_message_1024 | +0.3% (3/6) | -0.2% (3/6) |
| sync_st_pattern_1024 | +2.9% (5/6) | -0.5% (2/6) |
| sync_mt_pattern_1024 | +2.4% (4/6) | +1.7% (4/6) |
| async_mt_pattern_1024 | +0.5% (3/6) | -0.2% (2/6) |

原始样本：[std](optimization_round11_output_std.csv)、[fmt](optimization_round11_output_fmt.csv)。

## 高采样收益保护与剩余差异

针对中间版本的负向项，最终使用同一冻结二进制逐个场景紧邻运行，每项 10,000,000 次、八轮交替。

| 场景，第十一轮 vs 第十轮 | std | fmt |
|---|---:|---:|
| format_long_owning | +0.3% (5/8) | -1.4% (1/8) |
| sync_default_pattern_st | +0.0% (4/8) | +0.3% (6/8) |
| json_sparse | -2.1% (4/8) | +0.4% (3/8) |
| format_padded_short | +1.1% (6/8) | +1.8% (5/8) |
| format_long | +0.3% (6/8) | +2.6% (8/8) |

原始样本：[std](optimization_round11_protection_std.csv)、[fmt](optimization_round11_protection_fmt.csv)。短 ASCII 补齐已恢复，长字段与默认模板没有稳定的大幅损失；std 稀疏 JSON 仍有 -2.1%、fmt owning 长字段仍有 -1.4%，没有删除这些负向数据。

另一次保护检查发现单字符串入口的栈帧变大，因此尝试把纯 `"{}"` 分到独立的小入口。该方案改善线程安全同步模式，却拖慢 `single_threaded` 模式约 2%–4%，未采用。此试验中的**最终交付版本**（数据标签 `r11`，不是未采用的 `frontdoor`）相对第十轮如下，均为 10,000,000 条、八轮：

| 纯正文，第十一轮 vs 第十轮 | std | fmt |
|---|---:|---:|
| sync_st_payload128 | -0.2% (4/8) | -0.5% (5/8) |
| sync_mt_payload128 | -1.0% (3/8) | -1.7% (2/8) |
| sync_st_payload1024 | +0.1% (3/8) | +0.6% (4/8) |
| sync_mt_payload1024 | -0.8% (3/8) | -2.2% (1/8) |

原始样本：[std](optimization_round11_candidates/frontdoor-loggers-std.csv)、[fmt](optimization_round11_candidates/frontdoor-loggers-fmt.csv)。这些同步场景都只有一个生产者，`mt` 表示启用了线程安全。

文件输出的第十轮缓冲机制未改动。最终全量文件表仍有 -5.1% 至 +2.9% 的变化，尤其短文件场景对缓存和调度敏感；因此结论是保留原有主要吞吐收益，而不是所有文件场景都提升或精确零回退。

## 加权队列的环境对照

中间版本在系统有其他性能进程时出现约 14%–18% 的加权单生产者回退；数据保留于 [中间版本目录](optimization_round11_candidates/compact_validation/)。检查其 worker、入队和出队反汇编，指令和函数地址一致，差别为外部调用 stub 地址。没有据此改动队列算法。

先将同一个第十轮二进制用两个标签重复测试，仍出现 -3.4% / -4.6% 的差异：[std](optimization_round11_candidates/queue-identical-std.csv)、[fmt](optimization_round11_candidates/queue-identical-fmt.csv)。随后对最终版本加入两个独立运行的第十轮对照，每项 10,000,000 条、十二轮旋转并反转顺序：

| 后端 | 第十轮 A 中位数 (s) | 最终版本 (s) | 第十轮 B (s) | 最终 vs A | 最终 vs B |
|---|---:|---:|---:|---:|---:|
| std | 0.392436 | 0.392116 | 0.393169 | +0.1% | +0.3% |
| fmt | 0.376732 | 0.378882 | 0.381766 | -0.6% | +0.8% |

原始样本：[std](optimization_round11_candidates/queue-bracket-std.csv)、[fmt](optimization_round11_candidates/queue-bracket-fmt.csv)。较大回退没有重现，最终版本与两个旧版本对照接近。这支持调度和环境波动的解释，但不等于证明所有机器上的差异为零。完整样本和中间样本均保留，没有用该复核覆盖原始负向记录。

## 线程 ID 的进一步对照

第九轮和第十轮 `cached_thread_id` 源码逐字相同。因此进一步让两个独立缓存实例在同一进程中使用完全相同的 64 个存活线程 ID，预热并核对字符串结果，每次 20,000,000 次、八轮交替，三个新进程重复。

第九/十轮对照仍能出现 -12.7% 至 -16.5% 的差异；但把第十轮头文件复制两份，比较完全相同代码的两个实例，也出现 -10.5% 至 -16.1%。反汇编的查询指令序列一致，地址和 TLS 符号不同。这说明该微基准对代码与 TLS 布局敏感；不同进程还可能有不同线程 ID 的哈希碰撞分布。不能把原来的 -6.2% 直接认定为缓存算法退化，也不能把后来正向结果当作缓存改进。本轮保留原有缓存，避免凭这组噪声扩大 TLS 或改动碰撞策略。

诊断源码：[同输入比较](optimization_round11_thread_ids.cpp)。原始数据：

- 第九/十轮：[进程 1](optimization_round11_candidates/thread-ids-same-input-1.csv)、[进程 2](optimization_round11_candidates/thread-ids-same-input-2.csv)、[进程 3](optimization_round11_candidates/thread-ids-same-input-3.csv)。
- 相同代码负对照：[进程 1](optimization_round11_candidates/thread-ids-identical-1.csv)、[进程 2](optimization_round11_candidates/thread-ids-identical-2.csv)、[进程 3](optimization_round11_candidates/thread-ids-identical-3.csv)。

## 正确性与分配

| 最终本机配置 | 结果 |
|---|---|
| Release / std | 12/12 |
| Release / fmt | 12/12 |
| Release / 强制可移植扫描 | 12/12 |
| ASan + UBSan / std | 12/12 |
| ASan + UBSan / fmt | 12/12 |
| ASan + UBSan / 强制可移植扫描 | 12/12 |
| TSan / std | 12/12 |

[完整测试记录](optimization_round11_validation.txt)。每组含安装包消费者检查；主测试启用相应 sanitizer，消费者是普通 Release 构建。构建无编译警告。本机通过不等同于 Windows/Linux CI 已运行。

新增测试把公开 logger 的输出与真实格式后端比对，覆盖普通字符串与 `string_view`、空值/空指针视图、中文首字节、ASCII 后接 Unicode、嵌入 NUL、9 KiB 长正文和 65535 的有效宽度，并覆盖 owning/view/async/parallel 交付。短格式字符串的括号组合遍历验证拒绝语法、转义括号、单次错误计数、单次提交和连续序号。原有并发配置、回压、轮转、错误恢复与生命周期测试继续通过。

20,000 次分配探针仍确认：1 KiB 静态补齐为零次逐条 C++ 堆分配，长记录渲染热身后零次逐条分配；文件初始 4 KiB、按需增长 64 KiB；65,536 槽位队列为 4,736,064 B / 10 次分配，未增加原有缓冲容量或 TLS 缓存容量。这些探针只统计 C++ new，不等于所有 malloc 或 RSS。
原始诊断：[std](optimization_round11_allocations_std.txt)、[fmt](optimization_round11_allocations_fmt.txt)。

## 复现

保存了[从 dc392e7 恢复第十轮头文件的补丁](optimization_round11_r10.patch)，恢复后 SHA-256 应为 `865b4baf08560fcb5757f2d16ee11b8d2236820f76b26d65cc59868cc6a11220`。第九轮可用[上一份补丁](optimization_round10_r9.patch)同样恢复。

```sh
mkdir -p build-r11/reproduce/r10/include/chlog build-r11/reproduce/bin
git show dc392e7:include/chlog/chlog.hpp > build-r11/reproduce/r10/include/chlog/chlog.hpp
patch build-r11/reproduce/r10/include/chlog/chlog.hpp < docs/optimization_round11_r10.patch
c++ -std=c++20 -O3 -DNDEBUG -pthread -I build-r11/reproduce/r10/include \
  benchmarks/hotpaths_bench.cpp -o build-r11/reproduce/bin/r10-hotpaths
c++ -std=c++20 -O3 -DNDEBUG -pthread -I include \
  benchmarks/hotpaths_bench.cpp -o build-r11/reproduce/bin/r11-hotpaths
python3 tools/benchmark_compare.py --driver hotpaths --iterations 10000000 --repeats 8 \
  --case format_padded_unicode --case format_string_prefix \
  --revision r10=build-r11/reproduce/bin/r10-hotpaths \
  --revision r11=build-r11/reproduce/bin/r11-hotpaths --output build-r11/reproduce/targets.csv
# 三版本对照：同一驱动编译恢复出的第九轮头文件，增加 --revision r9=对应二进制。
# fmt：两个或三个版本同时增加 -DCHLOG_USE_FMT=1 和相同 fmt include/library 参数。
# 全量保护：去掉 --case，hotpaths 的 iterations=1000000。
# loggers/output：分别使用对应 *_bench.cpp，driver=loggers/output，iterations=3000000/100000。
# 相同输入线程 ID 对照（先将旧头文件路径替换为实际绝对路径）：
c++ -std=c++20 -O3 -DNDEBUG -pthread -I build-r11/reproduce/r10/include \
  '-DCHLOG_BASELINE_HEADER="/absolute/path/to/r9/chlog.hpp"' \
  docs/optimization_round11_thread_ids.cpp -o build-r11/reproduce/bin/id-compare
# 负对照：将基线换成另一份第十轮头文件副本，并加 -DCHLOG_BASELINE_LABEL='"r10_copy"'。
cmake -S . -B build-r11/reproduce/std -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_spdlog=ON
cmake --build build-r11/reproduce/std -j 3
ctest --test-dir build-r11/reproduce/std --output-on-failure
# 独立目录分别加 CHLOG_USE_FMT=ON、CHLOG_DISABLE_SIMD=ON，或 RelWithDebInfo 与
# -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" / thread。
```

最终头文件 SHA-256：`127aa4ba9d3ccf756e9492cb0079dbb1dd2adef2c55413983c171afd012b5759`。
