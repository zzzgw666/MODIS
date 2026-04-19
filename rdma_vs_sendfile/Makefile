# RDMA file demo：与 kvs_rdma_sync 同协议（rdma_file_server=接收端，rdma_file_client=发送端）
# sendfile_file_*：TCP + sendfile 对照组（与 RDMA 共用 file_transfer_timing.h）
CC      ?= gcc
CFLAGS  ?= -O2 -Wall
LDFLAGS_RDMA := -lrdmacm -libverbs

TARGETS := rdma_file_server rdma_file_client sendfile_file_server sendfile_file_client

.PHONY: all clean

all: $(TARGETS)

rdma_file_server: rdma_file_server.c rdma_demo_common.h file_transfer_timing.h
	$(CC) $(CFLAGS) -o $@ rdma_file_server.c $(LDFLAGS_RDMA)

rdma_file_client: rdma_file_client.c rdma_demo_common.h file_transfer_timing.h
	$(CC) $(CFLAGS) -o $@ rdma_file_client.c $(LDFLAGS_RDMA)

sendfile_file_server: sendfile_file_server.c file_transfer_timing.h
	$(CC) $(CFLAGS) -o $@ sendfile_file_server.c

sendfile_file_client: sendfile_file_client.c file_transfer_timing.h
	$(CC) $(CFLAGS) -o $@ sendfile_file_client.c

clean:
	rm -f $(TARGETS) received.txt
