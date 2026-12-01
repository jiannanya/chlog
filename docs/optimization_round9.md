# 第九轮：并行批处理、线程 ID 缓存与 JSON 转义

2026-11-30。基线为 `dc392e7`（第八轮），保留公开 logger、sink 和配置 API。

## 最终改动

- 并行 sink worker 将上一批任务的完成登记与下一批领取合并到同一次加锁。
  准备休眠前也登记完成并通知 idle 等待者，保证最后一批的 flush/shutdown 不依赖新任务到来。
  环形任务队列按首尾两个连续区间复制，减少逐任务索引和计数更新。
- 线程 ID 使用 64 槽位、开放寻址的有界线程局部缓存。对标准 `std::hash<std::thread::id>`
  的结果混合后索引，避免依赖原生 ID 表示或低位对齐。单一线程的连续访问直接使用最近命中指针；
  此路径不检查缓存数组的动态初始化。满表时替换起始槽位，查询仍完整检查冲突链。
- JSON 普通文本保留原有八字节扫描；遇到连续控制字符、引号和反斜杠时一次处理整个转义段，
  避免在每个转义字节之间重复扫描普通文本。保持原有短转义、大写十六进制和 UTF-8 字节行为。

还试验了有等待者才通知的异步完成唤醒，以及省略一次满队列重试。完整 std/fmt 对照中，
多个异步长消息场景出现回退，最终撤回这两项改动。首次并行小样本的 69%–90% 增幅未在完整对照中
一致重现，因此不作为最终收益。以下数据全部来自最终保留版本。

## 方法与限制

macOS、Apple M4 Max、Apple clang 17，`-std=c++20 -O3 -DNDEBUG -pthread`；fmt 为 12.1.0。
每个版本使用本次相同的基准源码，分别编译 std/fmt，无 spdlog 隐式后端切换。
六轮交替并反转执行顺序，日志场景每项 2,000,000 次，热点每项 500,000 次；
文件场景单次上限 20,000 条。异步与并行时间包含 shutdown 排空，文件包含 flush 并逐行核对。
日志驱动检查消费条数与零丢弃；JSON 驱动检查输出长度，正确性测试独立检查逐字节结果。

表中为 `旧耗时中位数 / 新耗时中位数 - 1`，括号是同轮新版本更快的次数。
测试时本机还有其他项目的 CPU/IO 基准进程，不是隔离主机。
所有样本均保留；小幅变化、微秒级短测试与文件 IO 的结果尤其容易受调度影响。
线程 ID 查询的倍数仅表示该局部操作，不代表完整日志或应用的加速倍数。

## 日志与调度

| 场景 | std 吞吐变化 | fmt 吞吐变化 |
|---|---:|---:|
| filtered_out | +0.1% (1/6) | -1.4% (1/6) |
| sync_st | +1.2% (4/6) | -1.9% (1/6) |
| sync_mt | +4.1% (4/6) | -1.8% (1/6) |
| sync_parallel1 | +2.6% (4/6) | -2.5% (1/6) |
| sync_parallel2 | +2.0% (4/6) | -24.5% (1/6) |
| sync_parallel4 | +15.7% (5/6) | -6.2% (3/6) |
| async_mt | -0.4% (1/6) | -5.9% (4/6) |
| async_4p | -9.0% (3/6) | -13.8% (3/6) |
| sync_st_literal | +0.1% (3/6) | -2.5% (2/6) |
| sync_mt_literal | +1.8% (5/6) | +0.5% (3/6) |
| async_mt_literal | -3.2% (3/6) | -12.4% (2/6) |
| sync_st_payload128 | +1.4% (4/6) | -1.3% (3/6) |
| sync_mt_payload128 | +0.4% (4/6) | -0.3% (3/6) |
| sync_st_payload1024 | -1.1% (3/6) | -0.9% (2/6) |
| sync_mt_payload1024 | +0.1% (4/6) | -0.9% (3/6) |
| async_mt_payload128 | +1.4% (3/6) | -9.9% (2/6) |
| async_mt_payload1024 | -13.4% (3/6) | -15.9% (4/6) |
| async_mt_q8 | -27.6% (1/6) | -5.8% (4/6) |
| async_4p_q8 | -25.7% (0/6) | -13.3% (1/6) |
| async_mt_weighted | -6.9% (3/6) | -2.4% (3/6) |
| async_4p_weighted | -18.3% (3/6) | -7.9% (3/6) |

原始样本：[std](optimization_round9_loggers_std.csv)、[fmt](optimization_round9_loggers_fmt.csv)。

## 渲染、缓存和文件热点

| 场景 | std 吞吐变化 | fmt 吞吐变化 |
|---|---:|---:|
| bare_integer | -0.0% (2/6) | -0.7% (1/6) |
| format_specs | +0.9% (2/6) | +2.2% (4/6) |
| format_long | +2.6% (5/6) | -0.3% (3/6) |
| runtime_specs | -2.1% (3/6) | -0.1% (3/6) |
| async_pattern_8 | +0.2% (3/6) | -1.8% (3/6) |
| async_pattern_32 | +1.5% (4/6) | +0.6% (5/6) |
| thread_ids_1 | +48.5% (6/6) | +47.6% (6/6) |
| thread_ids_8 | -4.8% (2/6) | +8.8% (6/6) |
| thread_ids_32 | +4766.1% (6/6) | +4676.2% (6/6) |
| thread_ids_64 | +2929.5% (6/6) | +2687.2% (6/6) |
| thread_ids_96 | +33.3% (6/6) | +31.2% (6/6) |
| json_ascii | -3.1% (2/6) | -1.5% (0/6) |
| json_controls | +73.2% (6/6) | +74.1% (6/6) |
| json_mixed | -1.5% (2/6) | -0.3% (2/6) |
| daily_128 | +7.4% (5/6) | +3.0% (4/6) |
| daily_4096 | +2.2% (4/6) | -2.8% (1/6) |

原始样本：[std](optimization_round9_hotpaths_std.csv)、[fmt](optimization_round9_hotpaths_fmt.csv)。

## 负向结果的单场景复核

完整对照中，std 的 8 槽位队列出现约 26%–28% 回退，fmt 双 sink 约 25% 回退。
因此对六个场景分别单独执行，每项 5,000,000 条、六轮交替顺序；同轮两个版本紧邻运行。
复测使用同一最终二进制，没有再次修改代码。下表作为补充，保留上面的完整对照结果。

| 场景 | std 吞吐变化 | fmt 吞吐变化 |
|---|---:|---:|
| sync_parallel2 | +2.0% (4/6) | -1.9% (2/6) |
| sync_parallel4 | +21.6% (6/6) | +20.4% (6/6) |
| async_mt_q8 | +0.1% (3/6) | -1.0% (2/6) |
| async_4p_q8 | -2.0% (2/6) | -1.6% (3/6) |
| async_mt_payload1024 | +0.4% (4/6) | -0.3% (1/6) |
| async_4p_weighted | +0.8% (4/6) | +2.0% (5/6) |

原始样本：[std](optimization_round9_isolated_std.csv)、[fmt](optimization_round9_isolated_fmt.csv)。

四 sink 在独立复核中提升 20%–22%，两个后端均为 6/6 轮胜出。双 sink 约为 +2% / -2%，
不能据此声称双 sink 稳定提升。小队列、1 KiB 异步正文与加权队列的较大回退未在本次独立复核中重现，
仍保留 -0.3% 至 -2.0% 的负向项；没有进一步隔离背景负载的影响。

较一致的局部收益包括密集 JSON 转义提升 73%–74%、单一线程 ID 查询提升约 48%、
32 个交错 ID 查询约为基线的 48 倍、64 个 ID 查询约为 28–30 倍。
完整 8/32 生产者模式并未获得同样的倍数改善。
普通 ASCII JSON 仍下降 1.5%–3.1%，混合转义下降 0.3%–1.5%；std 的 8 个 ID 查询下降 4.8%，
fmt 对应场景则提升 8.8%。这些差异和新增 TLS 内存是本轮保留的限制。

## 正确性与内存

| 本机配置 | 结果 |
|---|---|
| Release，std | 12/12 |
| Release，fmt | 12/12 |
| ASan + UBSan，std | 12/12 |
| ASan + UBSan，fmt | 12/12 |
| TSan，std | 12/12 |

每种配置包含安装包消费者。新增覆盖非二次幂任务队列跨尾复制、批次完成后的 idle/stop 屏障，
FIFO/加权队列下四生产者反复并发 flush，96 个存活线程 ID 的碰撞与淘汰，
所有 256 个字节在不同对齐位置的 JSON 输出，以及跨缓冲增长的连续转义。
原有格式化、错误恢复、丢弃策略、轮转、并发配置和生命周期测试继续通过。
本机通过不等同于 Windows/Linux CI 已运行。

线程 ID 缓存增加了有界 TLS 存储：本机 ABI 下条目由 16 × 32 B 增至 64 × 40 B，
另外保留最近命中指针；字符串可能另有堆存储。工作集超过 64 项仍会失配，不承诺零分配。
这个空间换时间的代价与 logger 实例、异步队列的分配量分别计算。
长记录渲染在热身后仍为零次逐条 C++ 分配；65,536 槽位队列仍为 4,736,064 B / 10 次分配。
分配探针不统计直接 malloc，也不等同于 RSS。
原始分配诊断：[std](optimization_round9_allocations_std.txt)、[fmt](optimization_round9_allocations_fmt.txt)。

## 复现

```sh
mkdir -p build-r9/base/include/chlog build-r9/final
git show dc392e7:include/chlog/chlog.hpp > build-r9/base/include/chlog/chlog.hpp
# 同一份当前驱动分别编译旧/新头文件，两个后端分别测试。
c++ -std=c++20 -O3 -DNDEBUG -pthread -I build-r9/base/include \
  benchmarks/loggers_bench.cpp -o build-r9/final/base-std-loggers
c++ -std=c++20 -O3 -DNDEBUG -pthread -I include \
  benchmarks/loggers_bench.cpp -o build-r9/final/new-std-loggers
python3 tools/benchmark_compare.py --driver loggers --iterations 2000000 --repeats 6 \
  --revision base=build-r9/final/base-std-loggers \
  --revision new=build-r9/final/new-std-loggers --output build-r9/reproduce-loggers.csv
# 热点：将源码换成 benchmarks/hotpaths_bench.cpp，driver 换成 hotpaths，iterations 换成 500000。
# 单场景复核：loggers 命令增加 --case async_4p_q8，并将 iterations 改为 5000000。
# fmt：两版本都增加 -DCHLOG_USE_FMT=1 和同一套 fmt include/library 参数。
cmake -S . -B build-r9/std -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_spdlog=ON
cmake --build build-r9/std -j 4
ctest --test-dir build-r9/std --output-on-failure
# fmt 在独立目录加 -DCHLOG_USE_FMT=ON；sanitizer 配置使用 RelWithDebInfo，
# -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" 或 thread。
```

头文件 SHA-256：

- 基线：`ab2ad2cccd1b92077e2b6ac3aa5e087c1f735ecd72b21b0f7cd2b950c2300812`
- 最终：`2edeedf2b3ab270cd87acfb1cb54f00a4fe1b1bd3bc0abf1b8d21574c569c2e5`
