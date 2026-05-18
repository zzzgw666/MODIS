// SPDX-License-Identifier: GPL-2.0
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

// ============================================================================
// 配置宏：最大数据大小（字节）
// ============================================================================
// 为了便于调试，这里固定一个较大的上限。必须和用户态保持一致。
#define MAX_DATA_SIZE (1024)

// 定义要传输的数据结构
struct event {
    int pid;         // 进程ID
    int uid;         // 用户ID
    int fd;          // 文件描述符
    char comm[16];   // 进程名
    long ret;        // recvfrom返回值（接收到的字节数）
    int read_err;    // bpf_probe_read_user 的错误码
    __u64 buf_ptr;   // buf 指针（用于调试）
    __u32 copy_len_used;    // 实际使用的 copy_len 值（调试用）
    char data[MAX_DATA_SIZE]; // 接收到的数据内容（使用宏定义）
};

// 定义 RingBuf map（仅用于把 event 丢给用户态收集到文件）
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 4 * 1024 * 1024);  // 4MB，总容量
} rb SEC(".maps");

// 全局变量：保存 recvfrom 的参数（简单版本，便于调试）
// 注意：只建议在单线程/低并发调试场景使用。
int gfd = 0;
void *gbuf = NULL;

// 辅助函数：检查进程名是否在白名单中（只关心 kvstore 进程）
static __always_inline bool is_allowed(char* comm) {
    if (comm[0] == 'k' && comm[1] == 'v' && comm[2] == 's' && comm[3] == 't' && comm[4] == 'o' && comm[5] == 'r' && comm[6] == 'e') {
        return true;
    }
    return false;
}

// 挂载到 __sys_recvfrom 系统调用入口：只记录 kvstore 的 recvfrom
SEC("kprobe/__sys_recvfrom")
int BPF_KPROBE(recvfrom_entry, int fd, void* buf, size_t size) {
    char comm[16];

    bpf_get_current_comm(&comm, sizeof(comm));

    if (!is_allowed(comm)) {
        return 0;
    }

    // 保存参数
    gfd = fd;
    gbuf = buf;

    return 0;
}

// 挂载到 __sys_recvfrom 系统调用返回：把本次 recvfrom 的数据抄到 event->data
SEC("kretprobe/__sys_recvfrom")
int BPF_KRETPROBE(recvfrom_exit, long ret) {
    struct event* e;
    __u32 pid;
    char comm[16];
    __u32 copy_len;
    long read_ret;

    // 只记录成功接收数据的情况
    if (ret <= 0) {
        return 0;
    }

    pid = bpf_get_current_pid_tgid() >> 32;
    bpf_get_current_comm(&comm, sizeof(comm));

    if (!is_allowed(comm)) {
        return 0;
    }

    if (!gbuf) {
        return 0;
    }

    // 1. 预留RingBuf空间
    e = bpf_ringbuf_reserve(&rb, sizeof(struct event), 0);
    if (!e) {
        return 0;
    }

    // 2. 填充基本数据
    e->pid = pid;
    e->uid = bpf_get_current_uid_gid() >> 32;
    e->fd = gfd;
    e->ret = ret;
    e->read_err = 0;
    e->buf_ptr = (__u64)gbuf;
    e->copy_len_used = 0;
    bpf_get_current_comm(&e->comm, sizeof(e->comm));

    // 3. ✅ 修复：正确计算 copy_len，不要使用 MAX_DATA_SIZE - 1
    if (ret > MAX_DATA_SIZE) {
        // 如果 ret 超过 data 数组大小，限制为数组大小
        copy_len = MAX_DATA_SIZE;
    } else {
        // 安全转换：ret 是正数（已经检查过 ret > 0），且 <= MAX_DATA_SIZE
        copy_len = (__u32)ret;
    }
    
    // ✅ 关键修复：移除 MAX_DATA_SIZE - 1 的限制！
    // 之前的代码有：if (copy_len > (MAX_DATA_SIZE - 1)) copy_len = MAX_DATA_SIZE - 1;
    // 这会导致当 ret == MAX_DATA_SIZE 时，copy_len 被错误地设置为 MAX_DATA_SIZE - 1，从而少读一个字符
    
    // 只需要确保不超过数组大小即可
    if (copy_len > sizeof(e->data)) {
        copy_len = sizeof(e->data);
    }
    
    e->copy_len_used = copy_len;  // 记录使用的 copy_len

    // 4. 从用户空间读取数据
    if (copy_len > 0 && copy_len <= sizeof(e->data)) {
        // 读取用户空间数据
        read_ret = bpf_probe_read_user(e->data, copy_len, gbuf);
        
        if (read_ret != 0) {
            e->read_err = read_ret;
        } else {
            e->read_err = 0;
            // ✅ 修复：不要添加 null 终止符，因为这是二进制数据
            // 如果添加 null 终止符，可能会覆盖最后一个有效字符
            // 用户空间使用 fwrite，不需要 null 终止符
        }
    } else {
        e->read_err = 0;
        e->copy_len_used = 0;
    }

    // 5. 提交数据到RingBuf，BPF_RB_FORCE_WAKEUP 立即通知用户态
    bpf_ringbuf_submit(e, BPF_RB_FORCE_WAKEUP);

    return 0;
}

char __license[] SEC("license") = "GPL";