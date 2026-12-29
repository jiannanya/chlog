# 格式化消息的异步积压内存与 JSON 转义分配

异步日志器在生产者返回前保存格式化结果。对于 `prefix {} suffix`，依次追加前缀、字符串和后缀可能让同一条消息扩容两次。队列积压时，每个尚未消费的记录都会保留最后一次扩容得到的容量。

对于带前后缀的单个 `std::string` 或 `std::string_view` 参数，先计算完整长度，短消息用栈缓冲拼接，长消息一次预留目标空间。短前缀且无后缀，或无前缀且只有一个字节后缀时，直接追加。纯正文 `{}` 已有直接复制路径。

## 测量方法

`backlog_format` 用二元信号量阻塞第一条日志的接收回调，然后将 65,536 槽的 FIFO 填满，最后放行并排空。参数为输入字符串字节数，格式化后另有 14 字节的前后缀。`backlog` 使用相同的队列和同步方式，只写入参数本身。

下表在 Apple M4 Max、macOS、Apple Clang 17、libc++、C++20 下测得。前后版本使用同一份基准，各用 std 和 fmt 后端运行三次，每次新建进程。两种后端的分配计数一致。基线头文件的 SHA-256 为 `b7abc6265570dd5da610e8c00d6a151e7fd3955e37f9213335628c087ce18ade`，优化后为 `d6383edd3e8c2a8c1c2e8af726f6b9882b4b544b99ea141a271aba6c5b963adc`。

| 输入字节数 | 积压峰值，字节 | 写入期间 C++ 分配次数 | 写入期间累计申请字节 |
|---:|---:|---:|---:|
| 3 | 4,211,568 → 4,211,568 | 0 → 0 | 0 → 0 |
| 22 | 7,357,344 → 7,357,344 | 65,537 → 65,537 | 3,145,776 → 3,145,776 |
| 40 | 10,503,168 → 7,881,640 | 131,074 → 65,537 | 9,437,328 → 3,670,072 |
| 120 | 20,989,168 → 13,124,600 | 131,074 → 65,537 | 25,166,208 → 8,913,032 |
| 1,024 | 139,480,968 → 72,370,048 | 131,074 → 65,537 | 202,902,552 → 68,158,480 |

峰值取自 C++ 分配跟踪器，包含队列本身。跟踪范围不含直接调用的 `malloc` 和分配器元数据。所有用例均处理 65,537 条，排空后存活 808 字节，销毁后为零。仅写入 1,024 字节纯正文的对照组峰值保持在 71,845,752 字节。实际节省取决于输入长度、后缀长度、标准库的字符串增长策略及在途记录数。

## 混合字段

以下两组以 `b2a58e2` 为基线，沿用上述机器、编译器和两种格式化后端。`backlog_mixed` 使用 `id={} path={} status={}`，整数分别为 12345 和 200，表中长度只计算路径。每个进程写入并核对 65,537 条记录，两种后端各运行三次，分配计数一致。

| 路径字节数 | 积压峰值，字节 | 写入期间 C++ 分配次数 | 写入期间累计申请字节 |
|---:|---:|---:|---:|
| 3、22 | 7,357,344 → 7,357,344 | 65,537 → 65,537 | 3,145,776 → 3,145,776 |
| 40 | 11,551,768 → 8,930,232 | 131,074 → 65,537 | 11,010,216 → 4,718,664 |
| 120 | 22,037,768 → 14,173,192 | 131,074 → 65,537 | 26,739,096 → 9,961,624 |
| 1,024 | 140,529,568 → 73,418,640 | 131,074 → 65,537 | 204,475,440 → 69,207,072 |

在需要保存消息的路径上，若 3 到 8 个裸 `{}` 字段只含字符串和整数类参数，且可变长度的字符串后面还有字段，先把数字转换一次，再按完整长度写入。这样追加状态码时不会再复制整条路径。单个 C 字符串带后缀时也会先计算长度。

## JSON 转义

`--json-allocations` 循环填入字节 0 到 31，预热后分别测量可复用的接收端缓冲区和每次新建字符串的 `json_escape`。每组调用 96 次，逐条对照逐字节编码结果。下表按单次调用折算。密集控制字符会放大输出，普通文本的收益不能按此推算。

| 输入字节数 | 缓冲区分配次数 | 缓冲区累计申请字节 | 新字符串分配次数 | 新字符串累计申请字节 |
|---:|---:|---:|---:|---:|
| 1,024 | 0 → 0 | 0 → 0 | 4 → 1 | 15,480 → 5,512 |
| 4,096 | 6 → 1 | 63,840 → 22,080 | 4 → 1 | 61,560 → 22,024 |
| 16,384 | 10 → 1 | 348,150 → 88,128 | 4 → 1 | 245,880 → 88,072 |

## 带宽度的字符串和数字

对于 `[{:>{}}] {:08x}` 这类格式，先在 256 字节临时缓冲区内写入字面量和数字，字符串只记录视图。确认全部字段和宽度有效后，按完整长度一次写入目标缓冲区。异步队列在调用返回前取得独立的消息副本。手动索引、转义花括号、无法确认显示宽度的字符、超出临时缓冲区的数字和字面量等仍交给所选后端处理。

以下数据对比本轮开始时的头文件（SHA-256 为 `baaba87690b3a0c812e1e05c54b03736fe02fbe9ef0fb5fe6f67ee33269768fe`）。`chlog_render_bench 12000` 的 `FORMAT` 行使用单线程视图接收端，每种长度预热 4 次。下表列出每条消息的 C++ 动态分配次数和累计申请字节。输入加上 4 个填充空格、两个方括号、一个分隔空格和 8 位十六进制数字后，记录长度比输入多 15 字节。

| 输入字节数 | std 次数 | std 字节 | fmt 次数 | fmt 字节 |
|---:|---:|---:|---:|---:|
| 64 | 1 → 0 | 80 → 0 | 0 → 0 | 0 → 0 |
| 1,024 | 2 → 0 | 2,322 → 0 | 0 → 0 | 0 → 0 |
| 8,177 | 2 → 1 | 16,635 → 8,192 | 1 → 0 | 12,273 → 0 |
| 8,178 | 2 → 1 | 16,636 → 8,193 | 1 → 1 | 12,274 → 8,193 |
| 16,384 | 2 → 1 | 33,042 → 16,399 | 2 → 1 | 40,972 → 16,399 |

fmt 复用上限为 8,192 字节。分配时按完整记录的长度申请，避免额外预留空间使刚好能复用的块超出上限。std 路径用完即释放超过栈缓冲容量的块。

`backlog_padded` 使用同一格式，按上文的阻塞方法填满队列。输入为 1,024 字节时，std 的分配次数从 131,074 降至 65,537，累计申请量从 152,176,914 降至 68,158,480 字节。积压峰值从 72,371,330 降至 72,370,048 字节，主要节省来自临时分配。fmt 的三项数值均与优化后的 std 相同，前后保持不变。两种后端各运行三次，每次均处理 65,537 条，销毁后跟踪到的保留字节为零。

## 复测

构建 `chlog_bench_allocations` 需要 CMake 能找到 spdlog。不同版本的库使用相同的基准源码和编译参数。每条命令分别运行一个进程。`chlog_render_bench` 和 `chlog_bench_hotpaths` 默认使用 std，在另一个构建目录加上 `-DCHLOG_USE_FMT=ON` 可复测 fmt。

```sh
cmake -S . -B build-owned -DCMAKE_BUILD_TYPE=Release -DCHLOG_BUILD_BENCHMARKS=ON
cmake --build build-owned --target chlog_render_bench chlog_bench_allocations chlog_bench_hotpaths
build-owned/chlog_bench_hotpaths 470000 format_specs runtime_specs
build-owned/chlog_render_bench 12000
build-owned/chlog_render_bench --owned-allocations
build-owned/chlog_render_bench --json-allocations
build-owned/chlog_bench_allocations chlog backlog 1024
for size in 3 22 40 120 1024; do
    build-owned/chlog_bench_allocations chlog backlog_format "$size"
    build-owned/chlog_bench_allocations chlog backlog_mixed "$size"
    build-owned/chlog_bench_allocations chlog backlog_padded "$size"
done
```

如果 CMake 同时找到了 spdlog 和 fmt，`chlog_bench_allocations` 会自动使用 fmt。上面的积压对照在 Apple Silicon 上使用 Homebrew 的外部 fmt 版 spdlog，单独编译 std 后端的方式如下。给编译命令加上 `-DCHLOG_USE_FMT=1` 即可切换到 fmt。

```sh
c++ -std=c++20 -O3 -DNDEBUG -DCHLOG_TRACK_CPP_ALLOCATIONS=1 -DSPDLOG_FMT_EXTERNAL \
    -Iinclude -I/opt/homebrew/opt/spdlog/include -I/opt/homebrew/opt/fmt/include \
    benchmarks/memory_bench.cpp -L/opt/homebrew/opt/spdlog/lib -lspdlog \
    -L/opt/homebrew/opt/fmt/lib -lfmt -o build-owned/allocations-std
build-owned/allocations-std chlog backlog_padded 1024
```

`--owned-allocations` 单独测量新建消息时的动态分配，分别使用编译期格式串和运行时格式串。每组 96 次，逐条校验完整结果。此项不需要 spdlog。测进程内存时可使用不替换分配器的 `chlog_bench_memory` 目标搭配操作系统的内存统计工具。
