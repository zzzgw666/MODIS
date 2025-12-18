#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <sys/time.h>
#define MAX_MSG_LENGTH 1024

#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

int send_msg(int connfd, char *msg, int length){
    int res = send(connfd, msg, length, 0);
    if (res < 0) {
        perror("send error\n");
        exit(0);
    }
    return res;
}

int recv_msg(int connfd, char *msg, int length){
    int res = recv(connfd, msg, length, 0);
    if (res < 0) {
        perror("send error\n");
        exit(0);
    }
    return res;
}



void testcase(int connfd, char *msg, char *pattern, char *casename){
    if(!msg || !pattern || !casename) return;
    // printf("@@\n");
    send_msg(connfd, msg, strlen(msg));
    char result[MAX_MSG_LENGTH] = {0};
    recv_msg(connfd, result, MAX_MSG_LENGTH);
    if(strcmp(result, pattern) == 0){
        // printf("==>PASS -> %s\n", casename);
    }else{
        printf("==> FAILED -> %s, '%s' != '%s'\n", casename, result, pattern);  
    }
}

int connect_tcpserver(const char *ip, unsigned short port){

    int connfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server_addr;

    memset(&server_addr, 0, sizeof(struct sockaddr_in));

    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(ip);
    server_addr.sin_port = htons(port);

    if(connect(connfd, (struct sockaddr *)&server_addr, sizeof(struct sockaddr_in))){
        perror("connect error\n");
        return -1;
    }
    return connfd;
}


void array_testcase_w(int connfd, int count){
    // int count = 10000;
    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    for (int i = 0; i < count; i++) {

        testcase(connfd,    "SET Teacher zzzgw",         "OK\r\n",            "SET-Teacher");
        testcase(connfd,    "GET Teacher",               "zzzgw\r\n",         "GET-Teacher");
        testcase(connfd,    "MOD Teacher zzzgw666",      "OK\r\n",            "MOD-Teacher");
        testcase(connfd,    "GET Teacher",               "zzzgw666\r\n",      "GET-Teacher");
        testcase(connfd,    "EXIST Teacher",             "EXIST\r\n",         "EXIST-Teacher");
        testcase(connfd,    "DEL Teacher",               "DEL OK\r\n",        "DEL-Teacher");
        testcase(connfd,    "EXIST Teacher",             "NO EXIST\r\n",      "EXIST-Teacher");
        
    }
     struct timeval tv_end;
     gettimeofday(&tv_end, NULL);
     int time_used = TIME_SUB_MS(tv_end, tv_begin);
     printf("array testcase --> time_used: %d, qps %d\n", time_used, 9 * count * 1000 / time_used);
}


void rbtree_testcase(int connfd){
    testcase(connfd, "RSET Teacher zzzgw", "OK\r\n", "RSET-Teacher");
    testcase(connfd, "RGET Teacher", "zzzgw\r\n", "RGET-Teacher");
    testcase(connfd, "RMOD Teacher zzzgw666", "OK\r\n", "RMOD-Teacher");
    testcase(connfd, "RGET Teacher", "zzzgw666\r\n", "RGET-Teacher");
    testcase(connfd, "REXIST Teacher", "EXIST\r\n", "REXIST-Teacher");
    testcase(connfd, "RDEL Teacher", "DEL OK\r\n", "RDEL-Teacher");
    testcase(connfd, "REXIST Teacher", "NO EXIST\r\n", "REXIST-Teacher");
}




void rbtree_testcase_w(int connfd, int count){
    // int count = 10000;
    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    for (int i = 0; i < count; i++) {
        testcase(connfd, "RSET Teacher zzzgw", "OK\r\n", "RSET-Teacher");
        testcase(connfd, "RGET Teacher", "zzzgw\r\n", "RGET-Teacher");
        testcase(connfd, "RMOD Teacher zzzgw666", "OK\r\n", "RMOD-Teacher");
        testcase(connfd, "RGET Teacher", "zzzgw666\r\n", "RGET-Teacher");
        testcase(connfd, "REXIST Teacher", "EXIST\r\n", "REXIST-Teacher");
        testcase(connfd, "RDEL Teacher", "DEL OK\r\n", "RDEL-Teacher");
        testcase(connfd, "REXIST Teacher", "NO EXIST\r\n", "REXIST-Teacher");
    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);
    printf("rbtree testcase --> time_used: %d, qps %d\n", time_used, 9 * count * 1000 / time_used);
}


void rbtree_testcase_w_2(int connfd, int count){
    // int count = 10000;
    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);

    for (int i = 0; i < count; i++) {

        char cmd[128] = {0};
        snprintf(cmd, 128, "RSET Teacher%d zzzgw%d", i, i);

        testcase(connfd, cmd, "OK\r\n", "RSET-Teacher");
    }

    for (int i = 0; i < count; i++) {

        char cmd[128] = {0};
        char result[128] = {0};

        snprintf(cmd, 128, "RGET Teacher%d", i);

        snprintf(result, 128, "zzzgw%d\r\n", i);

        testcase(connfd, cmd, result, "RGET-Teacher");
    }

    for (int i = 0; i < count; i++) {
        char cmd[128] = {0};
        snprintf(cmd, 128, "RMOD Teacher%d zzzgw%d", i, i + 1000);
        testcase(connfd, cmd, "OK\r\n", "RMOD-Teacher");
    }

    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);
    printf("rbtree testcase --> time_used: %d, qps %d\n", time_used, 3 * count * 1000 / time_used);
}

void hash_testcase(int connfd){
    testcase(connfd, "HSET Teacher zzzgw", "OK\r\n", "HSET-Teacher");
    testcase(connfd, "HGET Teacher", "zzzgw\r\n", "HGET-Teacher");
    testcase(connfd, "HMOD Teacher zzzgw666", "OK\r\n", "HMOD-Teacher");
    testcase(connfd, "HGET Teacher", "zzzgw666\r\n", "HGET-Teacher");
    testcase(connfd, "HEXIST Teacher", "EXIST\r\n", "HEXIST-Teacher");
    testcase(connfd, "HDEL Teacher", "DEL OK\r\n", "HDEL-Teacher");
    testcase(connfd, "HEXIST Teacher", "NO EXIST\r\n", "HEXIST-Teacher");
}



int main(int argc, char *argv[]){

    if(argc != 3){
        printf("arg error\n");
        return -1;
    }

    char* ip = argv[1];
    int port = atoi(argv[2]);

    int connfd = connect_tcpserver(ip, port);
    //  rbtree_testcase(connfd);
    // array_testcase_10w(connfd);
    // rbtree_testcase_1w(connfd, 10000);
    // array_testcase_w(connfd, 10000);
    // rbtree_testcase_w(connfd, 10000);
    // printf("\n\n");
    // array_testcase_w(connfd, 100000);
    // rbtree_testcase_w(connfd, 100000);


    rbtree_testcase_w_2(connfd, 100000);

    // hash_testcase(connfd);
    return 0;
}