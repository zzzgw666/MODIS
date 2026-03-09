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
#define INPUT_FILE          "test_article.txt"        // 输入文章文件（value值）
#define OUTPUT_FILE         "last_response.txt"       // 接收到的文章保存文件
#define SEND_OUTPUT_FILE    "article_send_data.txt"   // 发送数据保存文件
#define KEY_TEMPLATE        "zz"                      // Key模板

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

// 可靠发送（不保存）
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

/* ================== RESP 构建与解析 ================== */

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

// 构建RESP格式的数组命令：*argc\r\n$len\r\narg...\r\n...
int build_resp_command(char *buf, const char *cmd, const char *key, int key_len,
                       const char *value, int value_len) {
    int offset = 0;

    // 计算参数个数
    int argc = 1;  // 至少包含命令本身
    if (key != NULL)   argc++;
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
    int cmd_len = (int)strlen(cmd);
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
// 返回 content 长度，*consumed 返回整条报文长度（含$len\r\n 和 末尾 \r\n）
int parse_resp_bulk_string(const char *buf, int buf_len,
                           char *content_buf, int content_buf_size,
                           int *consumed) {
    if (buf_len < 4 || buf[0] != '$') {
        return -1;
    }

    const char *p = buf + 1;   // 跳过 '$'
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
    p += 2; // 指向内容开始

    // 检查缓冲区是否足够
    if (length > content_buf_size - 1) { // 预留 '\0'
        return -1;
    }

    // 检查是否有足够的内容（包括末尾 \r\n）
    if (p + length + 2 > buf + buf_len) {
        return -1;
    }

    // 复制内容
    memcpy(content_buf, p, length);
    content_buf[length] = '\0';

    // 计算消耗的字节数：$ + 数字 + \r\n + 内容 + \r\n
    int header_len = (int)(p - buf);  // 从 buf 到 内容开始 的长度
    *consumed = header_len + length + 2;

    return length;
}

/* ======== 判断服务端回复是否完整（类似 Judgment_complete，但针对回复） ======== */
/*
 * 返回值：
 *   >0 : 一条完整回复的总长度
 *    0 : 目前数据不够，回复不完整
 *   -1 : 协议错误
 *
 * 目前主要按 $bulk string 回复来处理（$len\r\nvalue\r\n），
 * 如果需要也可以扩展支持 +OK / -ERR 等简单字符串。
 */
int resp_reply_complete(const char *buf, int buf_len) {
    if (buf_len < 3) return 0;

    // 简单字符串：+OK\r\n / -ERR...\r\n
    if (buf[0] == '+' || buf[0] == '-') {
        for (int i = 1; i < buf_len - 1; i++) {
            if (buf[i] == '\r' && buf[i + 1] == '\n') {
                return i + 2; // 含末尾 \r\n
            }
        }
        return 0; // 没找到 \r\n，数据还不完整
    }

    // Bulk string：$<len>\r\n<content>\r\n
    if (buf[0] != '$') {
        // 这里可以视为协议错误
        return -1;
    }

    int i = 1;
    int bulk_len = 0;

    // 解析数字
    while (i < buf_len && buf[i] >= '0' && buf[i] <= '9') {
        bulk_len = bulk_len * 10 + (buf[i] - '0');
        i++;
    }

    // 至少要有 \r\n
    if (i + 1 >= buf_len) return 0;
    if (buf[i] != '\r' || buf[i + 1] != '\n') {
        return -1;
    }

    int header_len = i + 2; // "$123\r\n" 总长度
    int total_len = header_len + bulk_len + 2;

    if (buf_len < total_len) {
        // 目前还没收完
        return 0;
    }

    // 再检查末尾的 \r\n
    if (buf[header_len + bulk_len] != '\r' ||
        buf[header_len + bulk_len + 1] != '\n') {
        return -1;
    }

    return total_len;
}

/* 从 socket 读取一条完整的 RESP 回复（自动扩容缓冲区） */
int recv_full_reply(int sockfd, char **out_buf, int *out_len) {
    int alloc_len = 4096;
    int used_len = 0;
    char *buf = (char *)malloc(alloc_len);
    if (!buf) {
        return -1;
    }

    while (1) {
        // 先看看当前缓冲区里是否已经构成完整回复
        int complete_len = resp_reply_complete(buf, used_len);
        if (complete_len > 0) {
            *out_buf = buf;
            *out_len = complete_len;
            return 0;
        } else if (complete_len < 0) {
            free(buf);
            return -1;
        }

        // 不完整，需要继续 recv
        if (used_len == alloc_len) {
            // 扩容
            int new_len = alloc_len * 2;
            char *new_buf = (char *)realloc(buf, new_len);
            if (!new_buf) {
                free(buf);
                return -1;
            }
            buf = new_buf;
            alloc_len = new_len;
        }

        int n = recv(sockfd, buf + used_len, alloc_len - used_len, 0);
        if (n < 0) {
            perror("[Error] recv failed");
            free(buf);
            return -1;
        } else if (n == 0) {
            // 连接关闭
            free(buf);
            return -1;
        }

        used_len += n;
    }
}

/* ================== 文件相关 ================== */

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

    // 分配内存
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

// 生成不规则的key（可以含空格、回车等）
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

// 写入文件内容（二进制模式，覆盖写）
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

/* ================== 主逻辑 ================== */

int main() {
    printf("========================================\n");
    printf("[Client] 长文章测试客户端 (RESP + SET/GET，无4字节头)\n");
    printf("========================================\n\n");

    // 程序开始时清空发送数据文件（覆盖模式）
    FILE *send_file = fopen(SEND_OUTPUT_FILE, "wb");
    if (send_file == NULL) {
        perror("[Error] 无法创建发送数据输出文件");
        return -1;
    }
    fclose(send_file);
    printf("[Client] 发送数据将保存到: %s（已清空）\n", SEND_OUTPUT_FILE);

    // 创建输出文件（如果不存在）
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

    /* ========== 5. 构建并发送 SET 命令（替代原来的 RSET） ========== */
    printf("[发送] 构建 SET 命令...\n");

    // 计算所需缓冲区大小：命令头部 + key + value + RESP格式开销
    int set_buf_size = 512 + key_len + (int)file_size + 256;
    char* set_cmd_buf = (char*)malloc((size_t)set_buf_size);
    if (set_cmd_buf == NULL) {
        printf("[Error] 分配SET命令缓冲区失败\n");
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }

    int set_cmd_len = build_resp_command(
        set_cmd_buf,
        "SET",              // ✅ 改为标准 SET 命令
        irregular_key,
        key_len,
        file_content,
        (int)file_size
    );

    if (set_cmd_len <= 0 || set_cmd_len >= set_buf_size) {
        printf("[Error] SET命令构建失败\n");
        free(set_cmd_buf);
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }

    printf("[发送] SET命令长度: %d 字节\n", set_cmd_len);
    printf("[发送] 发送 SET 命令...\n");

    // ✅ 不再带4字节长度头，直接发送 RESP 正文
    send_all_and_save(sockfd, set_cmd_buf, (uint32_t)set_cmd_len);
    printf("[发送] SET 命令发送完成\n");

    free(set_cmd_buf);

    /* ========== 6. 接收 SET 响应（无4字节头，判定完整 RESP） ========== */
    printf("[接收] 等待 SET 响应...\n");
    char *set_resp_buf = NULL;
    int set_resp_len = 0;

    if (recv_full_reply(sockfd, &set_resp_buf, &set_resp_len) == 0) {
        printf("[接收] SET响应长度: %d 字节\n", set_resp_len);
        // 直接打印原始 RESP（可能是+OK\r\n 或者 $2\r\nOK\r\n 等）
        printf("[响应][RAW] SET: ");
        fwrite(set_resp_buf, 1, set_resp_len, stdout);
        printf("\n");

        free(set_resp_buf);
    } else {
        printf("[Error] 接收 SET 响应失败\n");
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }

    printf("\n");

    /* ========== 7. 构建并发送 GET 命令（替代原来的 RGET） ========== */
    printf("[发送] 构建 GET 命令...\n");
    char get_cmd_buf[10240];
    int get_cmd_len = build_resp_command(
        get_cmd_buf,
        "GET",              // ✅ 改为标准 GET 命令
        irregular_key,
        key_len,
        NULL,
        0
    );

    printf("[发送] GET命令长度: %d 字节\n", get_cmd_len);
    printf("[发送] 发送 GET 命令...\n");

    // 同样不加4字节头，直接发RESP命令
    send_all_and_save(sockfd, get_cmd_buf, (uint32_t)get_cmd_len);
    printf("[发送] GET 命令发送完成\n");

    /* ========== 8. 接收 GET 响应并保存到文件（大文本） ========== */
    printf("[接收] 等待 GET 响应...\n");
    char *get_resp_buf = NULL;
    int get_resp_len = 0;

    if (recv_full_reply(sockfd, &get_resp_buf, &get_resp_len) != 0) {
        printf("[Error] 接收 GET 响应失败\n");
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }

    printf("[接收] GET响应长度: %d 字节\n", get_resp_len);

    // 这里假设服务器返回的是 $len\r\n<value>\r\n
    // 根据整个报文长度动态分配 content 缓冲区
    char *content_buf = (char *)malloc((size_t)get_resp_len + 1);
    if (content_buf == NULL) {
        printf("[Error] 分配内容缓冲区失败\n");
        free(get_resp_buf);
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }

    int consumed = 0;
    int value_len = parse_resp_bulk_string(
        get_resp_buf,
        get_resp_len,
        content_buf,
        get_resp_len + 1,
        &consumed
    );

    if (value_len < 0) {
        printf("[Error] 解析 GET 响应失败（不是合法的 $bulk string？）\n");
        free(content_buf);
        free(get_resp_buf);
        close(sockfd);
        free(file_content);
        free(irregular_key);
        return -1;
    }

    printf("[解析] GET 返回内容长度: %d 字节\n", value_len);

    // 保存到文件
    if (write_file_binary(OUTPUT_FILE, content_buf, (size_t)value_len) == 0) {
        printf("[保存] 内容已保存到: %s\n", OUTPUT_FILE);
        printf("[保存] 保存大小: %d 字节\n", value_len);
    } else {
        printf("[Error] 保存文件失败\n");
    }

    free(content_buf);
    free(get_resp_buf);

    printf("\n[完成] 测试完成\n");
    printf("========================================\n");
    printf("[Client] 所有发送数据已保存到: %s\n", SEND_OUTPUT_FILE);

    // 清理
    free(file_content);
    free(irregular_key);
    close(sockfd);
    return 0;
}