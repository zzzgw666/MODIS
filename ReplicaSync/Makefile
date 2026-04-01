CLANG = clang
BPFTOOL = bpftool
CFLAGS = -g -O2

all: rdma_ebpf_main

# 每次编译都重新生成 vmlinux.h（确保是最新的）
vmlinux.h:
	@echo "生成 vmlinux.h..."
	@$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > vmlinux.h 2>/dev/null || \
	/usr/sbin/bpftool btf dump file /sys/kernel/btf/vmlinux format c > vmlinux.h 2>/dev/null || \
	(echo "错误：无法生成 vmlinux.h，请检查 bpftool 是否安装" && exit 1)
	@echo "vmlinux.h 生成完成"

# 生成BPF骨架文件 + 编译用户态程序 + RDMA 代码
rdma_ebpf_main: vmlinux.h test_ringbuf.bpf.c test_ringbuf_user.c rdma_common.h rdma_master_file.c rdma_slave_file.c rdma_ebpf_main.c
	# 1. 编译BPF字节码（必须加 -g 生成BTF信息）
	$(CLANG) -g -O2 -target bpf -D__TARGET_ARCH_x86 \
		-I. \
		-I/usr/include \
		-I/usr/include/bpf \
		-c test_ringbuf.bpf.c -o test_ringbuf.bpf.o
	# 2. 生成BPF骨架头文件（用户态需要）
	$(BPFTOOL) gen skeleton test_ringbuf.bpf.o > test_ringbuf.skel.h
	# 3. 编译用户态+RDMA 主机/从机代码为一个可执行文件
	gcc $(CFLAGS) test_ringbuf_user.c rdma_master_file.c rdma_slave_file.c rdma_ebpf_main.c \
			-o rdma_ebpf_main -lbpf -lelf -lz -lrdmacm -libverbs
# 清理编译产物（不删除 vmlinux.h）
clean:
	rm -f test_ringbuf.bpf.o test_ringbuf.skel.h rdma_ebpf_main *.txt

# 完全清理（包括 vmlinux.h，谨慎使用）
clean-all: clean
	rm -f vmlinux.h *.txt