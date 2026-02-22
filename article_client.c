#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* ================== 配置宏定义 ================== */
#define SERVER_IP           "127.0.0.1"
#define SERVER_PORT         2000
#define INPUT_FILE           "test_article.txt"      // 输入文章文件（value值）
#define OUTPUT_FILE          "last_response.txt"  // 接收到的文章保存文件
#define SEND_OUTPUT_FILE     "article_send_data.txt"  // 发送数据保存文件
// #define KEY_TEMPLATE         "Article Key\nWith SpacesAnd\nSpecial Chars!@#$"  // Key模板
#define KEY_TEMPLATE         "zz"  // Key模板

/* ========================================= */

// 可靠发送并保存到文件（每次打开文件追加写入）
void send_all_and_save(int sockfd, const char *buf, uint32_t len) {
    // 先保存到文件（追加模式）
    FILE *send_file = fopen(SEND_OUTPUT_FILE, "ab");
    if (send_file) {
        fwrite(buf, 1, len, send_file);
        fflush(send_file);
        fclose(send_file);
    }
    // 再发送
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
int build_resp_command(char *buf, const char *cmd, const char *key, int key_len, const char *value, int value_len) {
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
        offset += build_resp_bulk_string(buf + offset, key, key_len);
    }
    
    // 添加value（如果有）
    if (value != NULL) {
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

// 读取文件内容（二进制模式，返回实际文件大小）
char* read_file_binary(const char* filename, size_t* file_size) {
    FILE* file = fopen(filename, "rb");
    if (file == NULL) {
        perror("[Error] 无法打开输入文件");
        return NULL;
    }
    
    // 获取文件大小
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    
    if (size < 0) {
        fclose(file);
        return NULL;
    }
    
    // 直接根据文件大小分配内存
    char* content = (char*)malloc((size_t)size);
    if (content == NULL) {
        fclose(file);
        return NULL;
    }
    
    // 读取文件内容
    size_t read_size = fread(content, 1, (size_t)size, file);
    fclose(file);
    
    if (read_size != (size_t)size) {
        free(content);
        return NULL;
    }
    
    *file_size = (size_t)size;
    return content;
}

// 生成不规则的key（含空格、回车等）
char* generate_irregular_key(int* key_len) {
    printf("key_template: %s\n", KEY_TEMPLATE);
    int len = (int)strlen(KEY_TEMPLATE);
    char* key = (char*)malloc((size_t)len);
    if (key) {
        memcpy(key, KEY_TEMPLATE, (size_t)len);
        *key_len = len;
    }
    return key;
}

// 创建输出文件（如果不存在）
int create_output_file(const char* filename) {
    FILE* file = fopen(filename, "wb");
    if (file == NULL) {
        perror("[Error] 无法创建输出文件");
        return -1;
    }
    fclose(file);
    printf("[创建] 输出文件已创建: %s\n", filename);
    return 0;
}

// 写入文件内容（二进制模式）
int write_file_binary(const char* filename, const char* content, size_t content_len) {
    FILE* file = fopen(filename, "wb");
    if (file == NULL) {
        perror("[Error] 无法打开输出文件进行写入");
        return -1;
    }
    
    size_t written = fwrite(content, 1, content_len, file);
    fclose(file);
    
    if (written != content_len) {
        printf("[Error] 写入文件不完整（期望 %zu 字节，实际 %zu 字节）\n", content_len, written);
        return -1;
    }
    
    return 0;
}

int main() {
    printf("========================================\n");
    printf("[Client] 长文章测试客户端\n");
    printf("========================================\n\n");
    
    // ✅ 修改：程序开始时清空发送数据文件（覆盖模式）
    FILE *send_file = fopen(SEND_OUTPUT_FILE, "wb");
    if (send_file == NULL) {
        perror("[Error] 无法创建发送数据输出文件");
        return -1;
    }
    fclose(send_file);  // 立即关闭，清空文件
    printf("[Client] 发送数据将保存到: %s（已清空）\n", SEND_OUTPUT_FILE);
    
    // 0. 创建输出文件（如果不存在）
    if (create_output_file(OUTPUT_FILE) != 0) {
        printf("[Error] 创建输出文件失败\n");
        return -1;
    }
    
    // 1. 读取输入文件（value值）
    printf("[读取] 正在读取文件: %s\n", INPUT_FILE);
    size_t file_size = 0;
    char* file_content = read_file_binary(INPUT_FILE, &file_size);
    if (file_content == NULL) {
        printf("[Error] 读取文件失败\n");
        return -1;
    }
    printf("[读取] 文件大小: %zu 字节\n", file_size);
    
    // 2. 生成不规则的key
    int key_len = 0;
    char* irregular_key = generate_irregular_key(&key_len);
    if (irregular_key == NULL) {
        printf("[Error] 生成key失败\n");
        free(file_content);
        return -1;
    }
    printf("[Key] Key长度: %d 字节\n", key_len);
    
    // 3. 创建socket
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("[Error] Socket creation failed");
        free(file_content);
        free(irregular_key);
        return -1;
    }
    
    // 4. 连接服务器
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    if (inet_pton(AF_INET, SERVER_IP, &addr.sin_addr) <= 0) {
        perror("[Error] Invalid address");
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }
    
    if (connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("[Error] Connection failed");
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }
    
    printf("[连接] 已连接到服务器 %s:%d\n\n", SERVER_IP, SERVER_PORT);
    
    // 5. 构建并发送 RSET 命令
    printf("[发送] 构建 RSET 命令...\n");
    
    // 计算所需缓冲区大小：命令头部 + key + value + RESP格式开销
    int rset_buf_size = 512 + key_len + (int)file_size + 256;
    char* rset_cmd_buf = (char*)malloc((size_t)rset_buf_size);
    if (rset_cmd_buf == NULL) {
        printf("[Error] 分配RSET命令缓冲区失败\n");
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }
    
    int rset_cmd_len = build_resp_command(rset_cmd_buf, "RSET", irregular_key, key_len, file_content, (int)file_size);
    
    if (rset_cmd_len <= 0 || rset_cmd_len >= rset_buf_size) {
        printf("[Error] RSET命令构建失败\n");
        free(rset_cmd_buf);
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }
    
    // 构建发送包（4字节头 + 命令）
    char* rset_packet = (char*)malloc(4 + (size_t)rset_cmd_len);
    if (rset_packet == NULL) {
        printf("[Error] 分配发送包缓冲区失败\n");
        free(rset_cmd_buf);
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }
    
    uint32_t rset_total_len = (uint32_t)rset_cmd_len;
    uint32_t net_rset_len = htonl(rset_total_len);
    memcpy(rset_packet, &net_rset_len, 4);
    memcpy(rset_packet + 4, rset_cmd_buf, (size_t)rset_cmd_len);
    
    printf("[发送] RSET命令长度: %d 字节\n", rset_cmd_len);
    printf("[发送] 发送 RSET 命令...\n");
    // ✅ 修改：使用 send_all_and_save 函数（不再传递文件指针）
    send_all_and_save(sockfd, rset_packet, 4 + rset_cmd_len);
    printf("[发送] RSET 命令发送完成\n");
    
    free(rset_cmd_buf);
    free(rset_packet);
    
    // 6. 接收 RSET 响应
    printf("[接收] 等待 RSET 响应...\n");
    uint32_t rset_resp_total_len = 0;
    if (recv(sockfd, &rset_resp_total_len, 4, 0) == 4) {
        uint32_t rset_resp_len = ntohl(rset_resp_total_len);
        printf("[接收] RSET响应长度: %u 字节\n", rset_resp_len);
        
        if (rset_resp_len > 0 && rset_resp_len < 4096) {
            char *rset_resp_buf = (char*)malloc(rset_resp_len + 1);
            if (rset_resp_buf) {
                uint32_t received = 0;
                while (received < rset_resp_len) {
                    int n = recv(sockfd, rset_resp_buf + received, rset_resp_len - received, 0);
                    if (n <= 0) break;
                    received += n;
                }
                if (received == rset_resp_len) {
                    rset_resp_buf[rset_resp_len] = '\0';
                    char content[4096];
                    int consumed = 0;
                    int content_len = parse_resp_bulk_string(rset_resp_buf, rset_resp_len, content, sizeof(content), &consumed);
                    if (content_len > 0) {
                        printf("[响应] RSET: %s\n", content);
                    }
                }
                free(rset_resp_buf);
            }
        }
    }
    
    printf("\n");
    
    // 7. 构建并发送 RGET 命令
    printf("[发送] 构建 RGET 命令...\n");
    char rget_cmd_buf[10240];
    int rget_cmd_len = build_resp_command(rget_cmd_buf, "RGET", irregular_key, key_len, NULL, 0);
    
    char rget_packet[10240 + 4];
    uint32_t rget_total_len = (uint32_t)rget_cmd_len;
    uint32_t net_rget_len = htonl(rget_total_len);
    memcpy(rget_packet, &net_rget_len, 4);
    memcpy(rget_packet + 4, rget_cmd_buf, (size_t)rget_cmd_len);
    
    printf("[发送] RGET命令长度: %d 字节\n", rget_cmd_len);
    printf("[发送] 发送 RGET 命令...\n");
    // ✅ 修改：使用 send_all_and_save 函数（不再传递文件指针）
    send_all_and_save(sockfd, rget_packet, 4 + rget_cmd_len);
    printf("[发送] RGET 命令发送完成\n");
    
    // 8. 接收 RGET 响应并保存到文件
    printf("[接收] 等待 RGET 响应...\n");
    uint32_t rget_resp_total_len = 0;
    if (recv(sockfd, &rget_resp_total_len, 4, 0) == 4) {
        uint32_t rget_resp_len = ntohl(rget_resp_total_len);
        printf("[接收] RGET响应长度: %u 字节\n", rget_resp_len);
        
        if (rget_resp_len > 0) {
            char *rget_resp_buf = (char*)malloc(rget_resp_len + 1);
            if (rget_resp_buf == NULL) {
                printf("[Error] 分配响应缓冲区失败\n");
                close(sockfd);
                free(file_content);
                free(irregular_key);
                return -1;
            }
            
            uint32_t received = 0;
            while (received < rget_resp_len) {
                int n = recv(sockfd, rget_resp_buf + received, rget_resp_len - received, 0);
                if (n <= 0) {
                    printf("[Error] 接收响应数据失败\n");
                    break;
                }
                received += n;
            }
            
            if (received == rget_resp_len) {
                rget_resp_buf[rget_resp_len] = '\0';
                
                // 解析响应
                const char *p = rget_resp_buf;
                uint32_t remaining = rget_resp_len;
                
                while (remaining > 0) {
                    // 查找块字符串开始标记 '$'
                    while (remaining > 0 && *p != '$') {
                        p++;
                        remaining--;
                    }
                    
                    if (remaining == 0) break;
                    
                    // 先解析长度
                    const char *len_start = p + 1;
                    int content_length = 0;
                    while (len_start < p + remaining && *len_start >= '0' && *len_start <= '9') {
                        content_length = content_length * 10 + (*len_start - '0');
                        len_start++;
                    }
                    
                    // 根据解析出的长度分配内存
                    char* content_buf = (char*)malloc((size_t)content_length);
                    if (content_buf == NULL) {
                        printf("[Error] 分配内容缓冲区失败（需要 %d 字节）\n", content_length);
                        break;
                    }
                    
                    int consumed = 0;
                    int parsed_len = parse_resp_bulk_string(p, remaining, content_buf, content_length + 1, &consumed);
                    
                    if (parsed_len > 0) {
                        printf("[解析] 接收到内容长度: %d 字节\n", parsed_len);
                        
                        // 保存到文件（使用宏定义的文件名）
                        if (write_file_binary(OUTPUT_FILE, content_buf, (size_t)parsed_len) == 0) {
                            printf("[保存] 内容已保存到: %s\n", OUTPUT_FILE);
                            printf("[保存] 保存大小: %d 字节\n", parsed_len);
                        } else {
                            printf("[Error] 保存文件失败\n");
                        }
                        
                        p += consumed;
                        remaining -= consumed;
                    } else {
                        p++;
                        remaining--;
                    }
                    
                    free(content_buf);
                }
            } else {
                printf("[Error] 接收响应数据不完整\n");
            }
            
            free(rget_resp_buf);
        }
    } else {
        printf("[Error] 接收响应头失败\n");
    }
    
    printf("\n[完成] 测试完成\n");
    printf("========================================\n");
    
    // ✅ 修改：不再需要关闭文件，因为每次都是打开-写入-关闭
    printf("[Client] 所有发送数据已保存到: %s\n", SEND_OUTPUT_FILE);
    
    // 清理
    free(file_content);
    free(irregular_key);
    close(sockfd);
    return 0;
}