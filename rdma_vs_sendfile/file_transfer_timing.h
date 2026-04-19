/*
 * 文件传输对比测试用：单调时钟计时 + 统一打印格式（RDMA 与 TCP sendfile 共用）。
 * 使用 CLOCK_MONOTONIC，避免系统调时影响间隔测量。
 */
#pragma once

#include <inttypes.h>
#include <stdio.h>
#include <time.h>

static inline double file_xfer_elapsed_sec(const struct timespec *t0,
                                           const struct timespec *t1) {
    return (double)(t1->tv_sec - t0->tv_sec) +
           (double)(t1->tv_nsec - t0->tv_nsec) / 1.0e9;
}

/* tag：如 "[rdma client] xfer" / "[sendfile client] xfer"，便于 grep 对比日志 */
static inline void file_xfer_print_stats(const char *tag, size_t nbytes,
                                         const struct timespec *t0,
                                         const struct timespec *t1) {
    double sec = file_xfer_elapsed_sec(t0, t1);
    if (sec <= 0.0)
        sec = 1e-12;
    double mib = (double)nbytes / (1024.0 * 1024.0);
    printf("%s: elapsed %.6f s, %zu bytes (%.3f MiB), %.2f MiB/s\n", tag, sec, nbytes,
           mib, mib / sec);
}
