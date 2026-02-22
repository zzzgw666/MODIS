#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* ================== 配置 ================== */
#define SERVER_IP           "127.0.0.1"
#define SERVER_PORT         2000
#define MAX_CMD_LEN         256
#define MAX_KEY_LEN         128
#define MAX_VALUE_LEN       1024
#define RESPONSE_OUTPUT_FILE "last_response.txt"  // 响应输出文件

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

// 构建RESP格式的块字符串：$<length>\r\n<content>\r\n
int build_resp_bulk_string(char *buf, const char *str, int str_len) {
    int offset = 0;
    buf[offset++] = '$';
    
    // 将长度转为字符串
    char len_str[32];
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
    char count_str[32];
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
// 返回解析出的内容长度，通过指针更新 current_respp 和 remaining
int parse_resp_bulk_string(char** current_respp, int* remaining, int res_count) {
    char* current_resp = *current_respp;

    if ((*remaining) < 4 || current_resp[0] != '$') {
        return -1;
    }

    // 跳过 '$'
    current_resp++;
    (*remaining)--;

    // 解析长度数字
    int length = 0;
    while ((*remaining) > 0 && *current_resp >= '0' && *current_resp <= '9') {
        length = length * 10 + (*current_resp - '0');
        current_resp++;
        (*remaining)--;
    }

    // 跳过 \r\n
    if ((*remaining) < 2 || *current_resp != '\r' || *(current_resp + 1) != '\n') {
        return -1;
    }
    current_resp += 2;
    (*remaining) -= 2;

    // 检查是否有足够的内容
    if ((*remaining) < length + 2) {
        return -1;
    }

    // 打印或保存内容
    if (length < MAX_VALUE_LEN) {
        printf("[响应 %d]: [%.*s]\n", res_count, length, current_resp);
    } else {
        char output_str[64];
        sprintf(output_str, "response_%d.txt", res_count);

        FILE* output_file = fopen(output_str, "wb");
        if (output_file == NULL) {
            perror("fopen failed");
            return -1;
        }

        size_t write_len = fwrite(current_resp, 1, length, output_file);
        if (write_len != (size_t)length) {
            perror("fwrite failed");
            fclose(output_file);
            return -1;
        }
        printf("[响应 %d]: 长度超过 %d，成功写入 %zu 字节到文件 %s\n", 
               res_count, MAX_VALUE_LEN, write_len, output_str);
        fclose(output_file);
    }

    // ✅ 修复：移动指针，而不是修改指针指向的值
    current_resp += length + 2;
    (*remaining) -= (length + 2);
    
    // 更新外部指针
    *current_respp = current_resp;

    return length;
}

// ✅ 提取最后一个 RESP 块字符串的纯净内容（去掉 $<length>\r\n 和结尾的 \r\n）
char* extract_last_content(const char *resp_buf, uint32_t resp_len, int *content_len) {
    if (resp_buf == NULL || resp_len == 0) {
        *content_len = 0;
        return NULL;
    }
    
    // 从后往前查找最后一个 '$'
    const char *last_dollar = NULL;
    for (int i = resp_len - 1; i >= 0; i--) {
        if (resp_buf[i] == '$') {
            last_dollar = resp_buf + i;
            break;
        }
    }
    
    if (last_dollar == NULL) {
        *content_len = 0;
        return NULL;
    }
    
    // 手动解析最后一个 RESP 块字符串
    if (resp_len - (last_dollar - resp_buf) < 4 || last_dollar[0] != '$') {
        *content_len = 0;
        return NULL;
    }
    
    // 跳过 '$'
    const char *p = last_dollar + 1;
    int length = 0;
    
    // 解析长度数字
    while (p < resp_buf + resp_len && *p >= '0' && *p <= '9') {
        length = length * 10 + (*p - '0');
        p++;
    }
    
    // 跳过 \r\n
    if (p + 1 >= resp_buf + resp_len || *p != '\r' || *(p + 1) != '\n') {
        *content_len = 0;
        return NULL;
    }
    p += 2;
    
    // 检查是否有足够的内容
    if (p + length + 2 > resp_buf + resp_len) {
        *content_len = 0;
        return NULL;
    }
    
    // 分配内存并复制纯净内容（不含 RESP 格式）
    char *result = (char*)malloc(length);
    if (result) {
        memcpy(result, p, length);
        *content_len = length;
        return result;
    }
    
    *content_len = 0;
    return NULL;
}

// 解析响应：查找所有块字符串并提取内容
void parse_and_print_response(char *resp_buf, uint32_t resp_len) {
    printf("\n[响应解析] 总长度: %u 字节\n", resp_len);
    printf("========================================\n");
    
    char *current_resp = resp_buf;
    int remaining = resp_len;
    int response_count = 0;
    
    while (remaining > 0) {
        // 查找块字符串开始标记 '$'
        while (remaining > 0 && *current_resp != '$') {
            current_resp++;
            remaining--;
        }
        
        if (remaining == 0) break;
        
        // 解析块字符串（函数内部会更新 current_resp 和 remaining）
        int content_len = parse_resp_bulk_string(&current_resp, &remaining, response_count);
        
        if (content_len > 0) {
            response_count++;
        } else {
            // 解析失败，跳过当前字符继续
            current_resp++;
            remaining--;
        }
    }
    
    if (response_count == 0) {
        printf("[响应解析] 未找到有效的响应内容\n");
    }
    printf("========================================\n");
}

// 判断命令需要几个参数
int get_cmd_arg_count(const char *cmd) {
    if (strcmp(cmd, "RSET") == 0 || strcmp(cmd, "RMOD") == 0) {
        return 2;  // 需要 key 和 value
    } else if (strcmp(cmd, "RGET") == 0 || strcmp(cmd, "RDEL") == 0 || strcmp(cmd, "REXIST") == 0) {
        return 1;  // 只需要 key
    } else if (strcmp(cmd, "RSAVE") == 0) {
        return 0;  // 不需要参数
    }
    return -1;  // 未知命令
}

// 读取一行输入，去除换行符
void read_line(char *buf, int size) {
    if (fgets(buf, size, stdin) == NULL) {
        buf[0] = '\0';
        return;
    }
    // 去除换行符
    int len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') {
        buf[len - 1] = '\0';
    }
}

int main() {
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
    printf("\n");
    
    // 输入命令个数
    int command_count = 0;
    printf("请输入要发送的命令个数: ");
    scanf("%d", &command_count);
    getchar();  // 清除换行符
    
    if (command_count <= 0) {
        printf("[Error] 命令个数必须大于0\n");
        close(sockfd);
        return -1;
    }
    
    printf("\n支持的命令: RSET, RGET, RDEL, RMOD, REXIST, RSAVE\n");
    printf("========================================\n");
    
    // 分配缓冲区（每条命令最多约2KB，预留足够空间）
    char *big_buf = (char*)malloc(command_count * 2048 + 4);
    if (!big_buf) {
        printf("[Error] 内存分配失败\n");
        close(sockfd);
        return -1;
    }
    
    // 前4字节预留用于总长度头
    uint32_t offset = 4;
    
    // 循环输入每条命令
    for (int i = 0; i < command_count; i++) {
        printf("\n[命令 %d/%d]\n", i + 1, command_count);
        
        char cmd[MAX_CMD_LEN];
        char key[MAX_KEY_LEN] = {0};
        char value[MAX_VALUE_LEN] = {0};
        
        // 输入命令类型
        printf("请输入命令类型: ");
        read_line(cmd, sizeof(cmd));
        
        // 检查命令是否有效
        int arg_count = get_cmd_arg_count(cmd);
        if (arg_count < 0) {
            printf("[Error] 无效的命令: %s\n", cmd);
            i--;  // 重新输入
            continue;
        }
        
        // 根据命令类型输入参数
        if (arg_count >= 1) {
            printf("请输入 key: ");
            read_line(key, sizeof(key));
        }
        
        if (arg_count >= 2) {
            printf("请输入 value: ");
            read_line(value, sizeof(value));
        }
        
        // 构建RESP命令
        char cmd_buf[2048];
        const char *key_ptr = (strlen(key) > 0) ? key : NULL;
        const char *value_ptr = (strlen(value) > 0) ? value : NULL;
        int cmd_len = build_resp_command(cmd_buf, cmd, key_ptr, value_ptr);
        
        printf("构建命令: %s", cmd);
        if (key_ptr) printf(" %s", key_ptr);
        if (value_ptr) printf(" %s", value_ptr);
        printf(" (RESP长度: %d 字节)\n", cmd_len);
        
        // 将命令追加到缓冲区
        memcpy(big_buf + offset, cmd_buf, cmd_len);
        offset += cmd_len;
    }
    
    // 计算总长度（不包括4字节头）
    uint32_t total_len = offset - 4;
    
    // 写入4字节长度头（网络字节序）
    uint32_t net_total_len = htonl(total_len);
    memcpy(big_buf, &net_total_len, 4);
    
    printf("\n========================================\n");
    printf("[发送] 总包长度: %u 字节（含4字节头）\n", offset);
    printf("[发送] 命令总长度: %u 字节\n", total_len);
    printf("[发送] 开始发送...\n");
    
    // 发送数据
    send_all(sockfd, big_buf, offset);
    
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
                    
                    // ✅ 提取最后一个 RESP 块字符串的纯净内容并保存到文件
                    int last_content_len = 0;
                    char *last_content = extract_last_content(resp_buf, resp_len, &last_content_len);
                    
                    if (last_content && last_content_len > 0) {
                        FILE *output_file = fopen(RESPONSE_OUTPUT_FILE, "wb"); // 使用 wb 覆盖写入
                        if (output_file) {
                            fwrite(last_content, 1, last_content_len, output_file);
                            fclose(output_file);
                            printf("[保存] 最后一个响应内容已保存到: %s (%d 字节)\n", 
                                   RESPONSE_OUTPUT_FILE, last_content_len);
                        } else {
                            printf("[警告] 无法保存响应到文件: %s\n", RESPONSE_OUTPUT_FILE);
                        }
                        free(last_content);
                    } else {
                        printf("[警告] 无法提取响应内容\n");
                    }
                    
                    // 解析并打印响应内容
                    parse_and_print_response(resp_buf, resp_len);
                } else {
                    printf("[Error] 接收响应数据不完整\n");
                }
                
                free(resp_buf);
            }
        }
    } else {
        printf("[Error] 接收响应头失败\n");
    }
    
    printf("\n[Client] 完成\n");
    
    free(big_buf);
    close(sockfd);
    return 0;
}