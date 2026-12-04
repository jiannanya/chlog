// macOS probe for the layout experiment in async_parallel_performance.md.
#define main unused_benchmark_main
#include "../benchmarks/loggers_bench.cpp"
#undef main
#include <libproc.h>
#include <sys/resource.h>
#include <unistd.h>
#include <pthread/qos.h>

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    const auto count = std::stoull(argv[1]);
    const bool asynchronous = std::string_view(argv[2]) == "async_mt";
    if (std::string_view(argv[3]) == "qos" && pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0)) return 2;
    rusage_info_v4 before{}, after{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&before))) return 2;
    const auto r = asynchronous ? bench_chlog_async_mt(count) : bench_chlog_parallel<2>(count);
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&after))) return 2;
    if (r.calls != count || r.processed != count || r.dropped) return 1;
    std::cout << r.seconds << " " << after.ri_instructions-before.ri_instructions << " "
              << after.ri_cycles-before.ri_cycles << " " << after.ri_runnable_time-before.ri_runnable_time
              << " " << after.ri_user_time-before.ri_user_time << " " << after.ri_system_time-before.ri_system_time << '\n';
}
