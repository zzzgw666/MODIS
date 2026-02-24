#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>

/* ================== 配置宏定义 ================== */
#define SERVER_IP           "127.0.0.1"
#define SERVER_PORT         2000

// 发送模式定义
#define MODE_RSET           1
#define MODE_RGET           2
#define MODE_RMOD           3
#define MODE_RDEL           4
#define MODE_REXIST         5

// 响应输出文件
#define RESPONSE_OUTPUT_FILE "client_responses.txt"
// 发送数据输出文件
#define SEND_OUTPUT_FILE    "client_sent_data.txt"

/* ================== 缓冲区大小宏定义 ================== */
#define BUF_LEN_STR         16   // 长度字符串缓冲区（最大int约10位）
#define BUF_COUNT_STR       16   // 命令数量字符串缓冲区
#define BUF_CONTENT         512  // 响应内容解析缓冲区
#define BUF_CMD             256  // 单条命令构建缓冲区
#define BUF_KEY             32   // Key缓冲区
#define BUF_VALUE           32   // Value缓冲区
#define BUF_RSAVE_CMD       128  // RSAVE命令缓冲区
#define BUF_RSAVE_PACKET    (BUF_RSAVE_CMD + 4)  // RSAVE包缓冲区（命令+4字节头）

/* ========================================= */

// 可靠发送
void send_all(int sockfd, const char *buf, uint32_t len) {
    uint32_t total_sent = 0;
    while (total_sent < len) {
        int n = send(sockfd, buf + total_sent, len - total_sent, 0);
        if (n <= 0) { 
            perror("[Error] Send failed"); 
            exit(1); 
        }
        total_sent += n;
    }
}

// 可靠发送并保存到文件
void send_all_and_save(int sockfd, const char *buf, uint32_t len, FILE *send_file) {
    // 先保存到文件
    if (send_file) {
        fwrite(buf, 1, len, send_file);
        fflush(send_file);  // 确保立即写入磁盘
    }
    // 再发送
    send_all(sockfd, buf, len);
}

// 构建RESP格式的块字符串：$<length>\r\n<content>\r\n
int build_resp_bulk_string(char *buf, const char *str, int str_len) {
    int offset = 0;
    buf[offset++] = '$';
    
    // 将长度转为字符串
    char len_str[BUF_LEN_STR];
    int len_str_len = sprintf(len_str, "%d", str_len);
    memcpy(buf + offset, len_str, len_str_len);
    offset += len_str_len;
    
    // 添加 \r\n
    buf[offset++] = '\r';
    buf[offset++] = '\n';
    
    // 添加内容
    memcpy(buf + offset, str, str_len);
    offset += str_len;
    
    // 添加结尾 \r\n
    buf[offset++] = '\r';
    buf[offset++] = '\n';
    
    return offset;
}

// 构建RESP格式的数组命令
int build_resp_command(char *buf, const char *cmd, const char *key, const char *value) {
    int offset = 0;
    
    // 计算参数个数
    int argc = 1;  // 至少包含命令本身
    if (key != NULL) argc++;
    if (value != NULL) argc++;
    
    // 构建数组头：*<count>\r\n
    buf[offset++] = '*';
    char count_str[BUF_COUNT_STR];
    int count_str_len = sprintf(count_str, "%d", argc);
    memcpy(buf + offset, count_str, count_str_len);
    offset += count_str_len;
    buf[offset++] = '\r';
    buf[offset++] = '\n';
    
    // 添加命令名
    int cmd_len = strlen(cmd);
    offset += build_resp_bulk_string(buf + offset, cmd, cmd_len);
    
    // 添加key（如果有）
    if (key != NULL) {
        int key_len = strlen(key);
        offset += build_resp_bulk_string(buf + offset, key, key_len);
    }
    
    // 添加value（如果有）
    if (value != NULL) {
        int value_len = strlen(value);
        offset += build_resp_bulk_string(buf + offset, value, value_len);
    }
    
    return offset;
}

// 解析RESP块字符串：$<length>\r\n<content>\r\n
int parse_resp_bulk_string(const char *buf, int buf_len, char *content_buf, int content_buf_size, int *consumed) {
    if (buf_len < 4 || buf[0] != '$') {
        return -1;
    }
    
    // 跳过 '$'
    const char *p = buf + 1;
    int length = 0;
    
    // 解析长度数字
    while (p < buf + buf_len && *p >= '0' && *p <= '9') {
        length = length * 10 + (*p - '0');
        p++;
    }
    
    // 跳过 \r\n
    if (p + 1 >= buf + buf_len || *p != '\r' || *(p + 1) != '\n') {
        return -1;
    }
    p += 2;
    
    // 检查缓冲区是否足够
    if (length > content_buf_size - 1) {
        return -1;
    }
    
    // 检查是否有足够的内容
    if (p + length + 2 > buf + buf_len) {
        return -1;
    }
    
    // 复制内容
    memcpy(content_buf, p, length);
    content_buf[length] = '\0';
    
    // 计算消耗的字节数：$ + 数字长度 + \r\n + 内容长度 + \r\n
    int len_str_len = (int)(p - buf - 3);
    *consumed = 1 + len_str_len + 2 + length + 2;
    
    return length;
}

// 解析响应并写入文件
void parse_and_save_response(const char *resp_buf, uint32_t resp_len, FILE *output_file) {
    const char *p = resp_buf;
    uint32_t remaining = resp_len;
    int response_count = 0;
    
    while (remaining > 0) {
        // 查找块字符串开始标记 '$'
        while (remaining > 0 && *p != '$') {
            p++;
            remaining--;
        }
        
        if (remaining == 0) break;
        
        // 解析块字符串
        char content[BUF_CONTENT];
        int consumed = 0;
        int content_len = parse_resp_bulk_string(p, remaining, content, sizeof(content), &consumed);
        
        if (content_len > 0) {
            response_count++;
            // 写入文件，每个响应一行
            fprintf(output_file, "%s\n", content);

            // printf("[响应 %d] %s\n", response_count, content);
            
            p += consumed;
            remaining -= consumed;
        } else {
            // 解析失败，跳过当前字符继续
            p++;
            remaining--;
        }
    }
    
    printf("[解析完成] 共解析 %d 条响应\n", response_count);
}

// 获取模式名称
const char* get_mode_name(int mode) {
    switch (mode) {
        case MODE_RSET: return "RSET";
        case MODE_RGET: return "RGET";
        case MODE_RMOD: return "RMOD";
        case MODE_RDEL: return "RDEL";
        case MODE_REXIST: return "REXIST";
        default: return "UNKNOWN";
    }
}

// 打印使用帮助
void print_usage(const char* prog_name) {
    printf("用法: %s [选项]\n", prog_name);
    printf("\n");
    printf("选项:\n");
    printf("  -m, --mode MODE     发送模式: RSET, RGET, RMOD, RDEL, REXIST (默认: RSET)\n");
    printf("  -c, --count COUNT   命令条数 (默认: 100000)\n");
    printf("  -h, --help          显示此帮助信息\n");
    printf("\n");
    printf("示例:\n");
    printf("  %s -m RSET -c 1000     # 发送 1000 条 RSET 命令\n", prog_name);
    printf("  %s -m RGET -c 5000     # 发送 5000 条 RGET 命令\n", prog_name);
    printf("  %s --mode RMOD --count 2000  # 发送 2000 条 RMOD 命令\n", prog_name);
}

// 解析模式字符串
int parse_mode(const char* mode_str) {
    if (strcmp(mode_str, "RSET") == 0 || strcmp(mode_str, "rset") == 0) {
        return MODE_RSET;
    } else if (strcmp(mode_str, "RGET") == 0 || strcmp(mode_str, "rget") == 0) {
        return MODE_RGET;
    } else if (strcmp(mode_str, "RMOD") == 0 || strcmp(mode_str, "rmod") == 0) {
        return MODE_RMOD;
    } else if (strcmp(mode_str, "RDEL") == 0 || strcmp(mode_str, "rdel") == 0) {
        return MODE_RDEL;
    } else if (strcmp(mode_str, "REXIST") == 0 || strcmp(mode_str, "rexist") == 0) {
        return MODE_REXIST;
    }
    return -1;
}

int main(int argc, char** argv) {
    // 默认值
    int send_mode = MODE_RSET;
    int command_count = 100000;

    // ✅ 新增：用于统计时间和QPS
    struct timeval start_time, end_time;
    long elapsed_ms = 0;
    
    // ============================================================================
    // 解析命令行参数
    // ============================================================================
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--mode") == 0) {
            if (i + 1 < argc) {
                int mode = parse_mode(argv[i + 1]);
                if (mode < 0) {
                    fprintf(stderr, "错误：无效的模式 '%s'，支持的模式: RSET, RGET, RMOD, RDEL, REXIST\n", argv[i + 1]);
                    return 1;
                }
                send_mode = mode;
                i++;  // 跳过下一个参数（模式值）
            } else {
                fprintf(stderr, "错误：%s 选项需要指定模式\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--count") == 0) {
            if (i + 1 < argc) {
                command_count = atoi(argv[i + 1]);
                if (command_count <= 0) {
                    fprintf(stderr, "错误：命令条数必须大于 0\n");
                    return 1;
                }
                i++;  // 跳过下一个参数（条数值）
            } else {
                fprintf(stderr, "错误：%s 选项需要指定命令条数\n", argv[i]);
                return 1;
            }
        } else {
            fprintf(stderr, "错误：未知选项 '%s'\n", argv[i]);
            fprintf(stderr, "使用 -h 或 --help 查看帮助信息\n");
            return 1;
        }
    }
    
    printf("========================================\n");
    printf("[Client] 批量测试客户端\n");
    printf("模式: %s\n", get_mode_name(send_mode));
    printf("命令条数: %d\n", command_count);
    printf("========================================\n\n");
    
    // 创建socket
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("[Error] Socket creation failed");
        return -1;
    }
    
    // 连接服务器
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    if (inet_pton(AF_INET, SERVER_IP, &addr.sin_addr) <= 0) {
        perror("[Error] Invalid address");
        close(sockfd);
        return -1;
    }
    
    if (connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("[Error] Connection failed");
        close(sockfd);
        return -1;
    }
    
    printf("[Client] 已连接到服务器 %s:%d\n", SERVER_IP, SERVER_PORT);
    
    // 打开响应输出文件（覆盖模式）
    FILE *output_file = fopen(RESPONSE_OUTPUT_FILE, "w");
    if (output_file == NULL) {
        perror("[Error] 无法创建响应输出文件");
        close(sockfd);
        return -1;
    }
    printf("[Client] 响应将保存到: %s\n", RESPONSE_OUTPUT_FILE);
    
    // ✅ 新增：打开发送数据输出文件（覆盖模式，二进制写入）
    FILE *send_file = fopen(SEND_OUTPUT_FILE, "wb");
    if (send_file == NULL) {
        perror("[Error] 无法创建发送数据输出文件");
        fclose(output_file);
        close(sockfd);
        return -1;
    }
    printf("[Client] 发送数据将保存到: %s\n\n", SEND_OUTPUT_FILE);
    
    // 分配缓冲区（每条命令最多约2KB，预留足够空间）
    char *big_buf = (char*)malloc(command_count * 2048 + 4);
    if (!big_buf) {
        printf("[Error] 内存分配失败\n");
        fclose(output_file);
        fclose(send_file);
        close(sockfd);
        return -1;
    }
    
    // 前4字节预留用于总长度头
    uint32_t offset = 4;
    
    // 根据模式构建命令
    printf("[构建命令] 开始构建 %d 条 %s 命令...\n", command_count, get_mode_name(send_mode));
    
    for (int i = 1; i <= command_count; i++) {
        char cmd_buf[BUF_CMD];
        char key[BUF_KEY];
        char value[BUF_VALUE];
        int cmd_len = 0;
        
        sprintf(key, "zz%d", i);
        
        switch (send_mode) {
            case MODE_RSET: {
                sprintf(value, "zzzgw%d", i);
                cmd_len = build_resp_command(cmd_buf, "RSET", key, value);
                break;
            }
            case MODE_RGET: {
                cmd_len = build_resp_command(cmd_buf, "RGET", key, NULL);
                break;
            }
            case MODE_RMOD: {
                sprintf(value, "yjx%d", i);
                cmd_len = build_resp_command(cmd_buf, "RMOD", key, value);
                break;
            }
            case MODE_RDEL: {
                cmd_len = build_resp_command(cmd_buf, "RDEL", key, NULL);
                break;
            }
            case MODE_REXIST: {
                cmd_len = build_resp_command(cmd_buf, "REXIST", key, NULL);
                break;
            }
            default: {
                printf("[Error] 未知的模式: %d\n", send_mode);
                free(big_buf);
                fclose(output_file);
                fclose(send_file);
                close(sockfd);
                return -1;
            }
        }
        
        // 将命令追加到缓冲区
        memcpy(big_buf + offset, cmd_buf, cmd_len);
        offset += cmd_len;
        
        // // 每1000条打印一次进度
        // if (i % 1000 == 0) {
        //     printf("[构建进度] %d/%d\n", i, command_count);
        // }
    }
    
    // 计算总长度（不包括4字节头）
    uint32_t total_len = offset - 4;
    
    // 写入4字节长度头（网络字节序）
    uint32_t net_total_len = htonl(total_len);
    memcpy(big_buf, &net_total_len, 4);
    
    printf("\n[构建完成] 总包长度: %u 字节（含4字节头）\n", offset);
    printf("[构建完成] 命令总长度: %u 字节\n", total_len);
    printf("\n[发送] 开始发送数据...\n");

    // ✅ 新增：发送前记录开始时间
    gettimeofday(&start_time, NULL);
    
    // ✅ 使用 send_all_and_save 函数，发送并保存
    send_all_and_save(sockfd, big_buf, offset, send_file);
    
    printf("[发送] 发送完成，等待响应...\n");
    
    // 接收响应
    uint32_t resp_total_len = 0;
    if (recv(sockfd, &resp_total_len, 4, 0) == 4) {
        uint32_t resp_len = ntohl(resp_total_len);
        printf("[接收] 收到响应头，总长度: %u 字节\n", resp_len);
        
        if (resp_len > 0) {
            char *resp_buf = (char*)malloc(resp_len + 1);
            if (resp_buf) {
                uint32_t received = 0;
                while (received < resp_len) {
                    int n = recv(sockfd, resp_buf + received, resp_len - received, 0);
                    if (n <= 0) {
                        printf("[Error] 接收响应数据失败\n");
                        break;
                    }
                    received += n;
                }
                
                if (received == resp_len) {
                    resp_buf[resp_len] = '\0';
                    printf("\n[解析] 开始解析响应...\n");
                    // 解析并保存响应内容到文件
                    parse_and_save_response(resp_buf, resp_len, output_file);
                    printf("\n[保存] 所有响应已保存到 %s\n", RESPONSE_OUTPUT_FILE);

                    // ✅ 新增：在完整收发一轮后记录结束时间并计算QPS
                    gettimeofday(&end_time, NULL);
                    elapsed_ms = (end_time.tv_sec - start_time.tv_sec) * 1000L +
                                 (end_time.tv_usec - start_time.tv_usec) / 1000L;
                    if (elapsed_ms <= 0) elapsed_ms = 1; // 防止除零

                    double seconds = elapsed_ms / 1000.0;
                    double qps = (double)command_count * 1000.0 / (double)elapsed_ms;

                    printf("\n[统计] 批量命令总耗时: %ld 毫秒 (%.2f 秒)\n", elapsed_ms, seconds);
                    printf("[统计] 命令条数: %d\n", command_count);
                    printf("[统计] 平均每条命令耗时: %.4f 毫秒\n", (double)elapsed_ms / (double)command_count);
                    printf("[统计] QPS: %.2f\n", qps);

                } else {
                    printf("[Error] 接收响应数据不完整（期望 %u 字节，实际 %u 字节）\n", 
                           resp_len, received);
                }
                
                free(resp_buf);
            }
        }
    } else {
        printf("[Error] 接收响应头失败\n");
    }
    
    // ========== 最后发送 RSAVE 命令 ==========
    printf("\n========================================\n");
    printf("[RSAVE] 开始发送 RSAVE 命令...\n");
    
    // 构建 RSAVE 命令
    char rsave_cmd_buf[BUF_RSAVE_CMD];
    int rsave_cmd_len = build_resp_command(rsave_cmd_buf, "RSAVE", NULL, NULL);
    
    // 构建发送包（4字节头 + 命令）
    char rsave_packet[BUF_RSAVE_PACKET];
    uint32_t rsave_total_len = (uint32_t)rsave_cmd_len;
    uint32_t net_rsave_len = htonl(rsave_total_len);
    memcpy(rsave_packet, &net_rsave_len, 4);
    memcpy(rsave_packet + 4, rsave_cmd_buf, rsave_cmd_len);
    
    printf("[RSAVE] 命令长度: %d 字节\n", rsave_cmd_len);
    printf("[RSAVE] 发送 RSAVE 命令...\n");
    
    // ✅ 使用 send_all_and_save 函数，发送并保存
    send_all_and_save(sockfd, rsave_packet, 4 + rsave_cmd_len, send_file);
    
    printf("[RSAVE] 发送完成，等待响应...\n");
    
    // 接收 RSAVE 响应
    uint32_t rsave_resp_total_len = 0;
    if (recv(sockfd, &rsave_resp_total_len, 4, 0) == 4) {
        uint32_t rsave_resp_len = ntohl(rsave_resp_total_len);
        printf("[RSAVE] 收到响应头，总长度: %u 字节\n", rsave_resp_len);
        
        if (rsave_resp_len > 0) {
            char *rsave_resp_buf = (char*)malloc(rsave_resp_len + 1);
            if (rsave_resp_buf) {
                uint32_t rsave_received = 0;
                while (rsave_received < rsave_resp_len) {
                    int n = recv(sockfd, rsave_resp_buf + rsave_received, rsave_resp_len - rsave_received, 0);
                    if (n <= 0) {
                        printf("[RSAVE Error] 接收响应数据失败\n");
                        break;
                    }
                    rsave_received += n;
                }
                
                if (rsave_received == rsave_resp_len) {
                    rsave_resp_buf[rsave_resp_len] = '\0';
                    printf("[RSAVE] 开始解析响应...\n");
                    // 解析并保存 RSAVE 响应内容到文件
                    parse_and_save_response(rsave_resp_buf, rsave_resp_len, output_file);
                    printf("[RSAVE] RSAVE 响应已保存到 %s\n", RESPONSE_OUTPUT_FILE);
                } else {
                    printf("[RSAVE Error] 接收响应数据不完整（期望 %u 字节，实际 %u 字节）\n", 
                           rsave_resp_len, rsave_received);
                }
                
                free(rsave_resp_buf);
            }
        }
    } else {
        printf("[RSAVE Error] 接收响应头失败\n");
    }
    
    printf("========================================\n");
    
    printf("\n[Client] 完成\n");
    printf("========================================\n");
    
    // ✅ 新增：关闭发送数据文件
    fclose(send_file);
    printf("[Client] 所有发送数据已保存到: %s\n", SEND_OUTPUT_FILE);
    
    free(big_buf);
    fclose(output_file);
    close(sockfd);
    return 0;
}