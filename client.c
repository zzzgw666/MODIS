#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <sys/time.h>
#include <errno.h>

/* ================== 测试配置 ================== */
#define SERVER_IP           "192.168.150.147"
#define SERVER_PORT         2000
#define MAX_PORTS           20       
#define STRESS_COMMAND_COUNT 100000  // 压力测试总命令数

#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

/* ============================================= */

// 可靠发送
void send_all(int sockfd, const char *buf, uint32_t len) {
    uint32_t total_sent = 0;
    while (total_sent < len) {
        int n = send(sockfd, buf + total_sent, len - total_sent, 0);
        if (n <= 0) { perror("\n[Error] Send failed"); exit(1); }
        total_sent += n;
    }
}

// 接收并静默处理（不打印内容，只消耗流，保证QPS准确）
void receive_and_discard_all(int sockfd) {
    uint32_t net_total_L = 0;
    if (recv(sockfd, &net_total_L, 4, 0) <= 0) return;
    uint32_t total_L = ntohl(net_total_L);
    if (total_L == 0) return;

    char *buffer = malloc(65536);
    uint32_t received = 0;
    while (received < total_L) {
        uint32_t expect = (total_L - received > 65536) ? 65536 : (total_L - received);
        int n = recv(sockfd, buffer, expect, 0);
        if (n <= 0) break;
        received += n;
    }
    free(buffer);
}

// 生成符合逻辑的指令名
// mode: 1 为增量(SET), 0 为减量(DEL)
void generate_cmd_logic(char *out, int cmd_idx, int mode) {
    if (cmd_idx == 0) {
        sprintf(out, "%s key_1 value_test", mode ? "RSET" : "RDEL");
        return;
    }
    int key_id = (cmd_idx - 1) / 3 + 2;
    int sub_step = (cmd_idx - 1) % 3;

    if (mode) { // 增量逻辑: SET, DEL, SET
        if (sub_step == 0)      sprintf(out, "RSET key_%d val_%d", key_id, key_id);
        else if (sub_step == 1) sprintf(out, "RDEL key_%d", key_id);
        else                    sprintf(out, "RSET key_%d val_%d", key_id, key_id);
    } else { // 减量逻辑: DEL, SET, DEL
        if (sub_step == 0)      sprintf(out, "RDEL key_%d", key_id);
        else if (sub_step == 1) sprintf(out, "RSET key_%d temp", key_id);
        else                    sprintf(out, "RDEL key_%d", key_id);
    }
}

/* ---------------- 批量模式 (Batch) ---------------- */
void do_batch_test(int sockfd, int is_growth) {
    printf("\n[Batch] 启动%s压测, 总量: %d\n", is_growth ? "增量" : "减量", STRESS_COMMAND_COUNT);
    
    char *big_buf = malloc(STRESS_COMMAND_COUNT * 80);
    uint32_t offset = 4;

    for (int i = 0; i < STRESS_COMMAND_COUNT; i++) {
        char cmd[128];
        generate_cmd_logic(cmd, i, is_growth);
        uint32_t slen = strlen(cmd);
        uint32_t nslen = htonl(slen);
        memcpy(big_buf + offset, &nslen, 4);
        memcpy(big_buf + offset + 4, cmd, slen);
        big_buf[offset + 4 + slen] = '\0';
        offset += (4 + slen + 1);
    }
    *(uint32_t*)big_buf = htonl(offset - 4);

    struct timeval tv_begin, tv_end;
    gettimeofday(&tv_begin, NULL);

    send_all(sockfd, big_buf, offset);
    receive_and_discard_all(sockfd);

    gettimeofday(&tv_end, NULL);
    int time_ms = TIME_SUB_MS(tv_end, tv_begin);
    if (time_ms == 0) time_ms = 1;

    printf("%s Batch Done -> Time: %d ms, QPS: %d\n", 
           is_growth ? "Growth" : "Shrink", time_ms, (int)(STRESS_COMMAND_COUNT * 1000.0 / time_ms));
    free(big_buf);
}

/* ---------------- 单条模式 (Single) ---------------- */
void do_single_test(int sockfd, int is_growth) {
    printf("\n[Single] 启动%s压测, 总量: %d\n", is_growth ? "增量" : "减量", STRESS_COMMAND_COUNT);
    
    struct timeval tv_begin, tv_end;
    gettimeofday(&tv_begin, NULL);

    for (int i = 0; i < STRESS_COMMAND_COUNT; i++) {
        char cmd[128];
        generate_cmd_logic(cmd, i, is_growth);
        
        uint32_t slen = strlen(cmd);
        uint32_t total_payload = 4 + slen + 1;
        char pkt[256];
        uint32_t nl_total = htonl(total_payload);
        uint32_t nl_sub = htonl(slen);

        memcpy(pkt, &nl_total, 4);
        memcpy(pkt + 4, &nl_sub, 4);
        memcpy(pkt + 8, cmd, slen);
        pkt[8 + slen] = '\0';

        send_all(sockfd, pkt, total_payload + 4);
        receive_and_discard_all(sockfd);
    }

    gettimeofday(&tv_end, NULL);
    int time_ms = TIME_SUB_MS(tv_end, tv_begin);
    if (time_ms == 0) time_ms = 1;

    printf("%s Single Done -> Time: %d ms, QPS: %d\n", 
           is_growth ? "Growth" : "Shrink", time_ms, (int)(STRESS_COMMAND_COUNT * 1000.0 / time_ms));
}

int main() {
    int sockfd = -1;
    struct sockaddr_in addr;
    for (int i = 0; i < MAX_PORTS; i++) {
        sockfd = socket(AF_INET, SOCK_STREAM, 0);
        addr.sin_family = AF_INET;
        addr.sin_port = htons(SERVER_PORT + i);
        addr.sin_addr.s_addr = inet_addr(SERVER_IP);
        if (connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) == 0) break;
        close(sockfd);
    }
    if (sockfd == -1) return -1;

    printf("模式选择:\n [3] 增量-批量 [4] 减量-批量\n [5] 增量-单条 [6] 减量-单条\n选择 >> ");
    int m; scanf("%d", &m);

    if (m == 3)      do_batch_test(sockfd, 1);
    else if (m == 4) do_batch_test(sockfd, 0);
    else if (m == 5) do_single_test(sockfd, 1);
    else if (m == 6) do_single_test(sockfd, 0);

    close(sockfd);
    return 0;
}


/**
 * 
 * 
 RSET key_1 value1
RSET key_2 value2
RDEL key_2
RSET key_2 value2
RSET key_3 value3
RDEL key_3
RSET key_3 value3
RSET key_4 value4
RDEL key_4
RSET key_4 value4
RSET key_5 value5
RDEL key_5
.......

key_1 value1
key_2 value2
key_3 value3
key_4 value4
.......





RDEL key_1
RDEL key_2
RSET key_2 value2
RDEL key_2
RDEL key_3
RSET key_3 value3
.........



 */