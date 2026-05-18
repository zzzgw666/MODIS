#include "kvs_config.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

kvs_config_t g_kvs_config;

/* -------------------------------------------------------------------------- */
/* 小工具 */
/* -------------------------------------------------------------------------- */

static void trim_inplace(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[n - 1] = '\0';
        n--;
    }
}

static int tokenize(char *line, char **argv, int maxargc) {
    int n = 0;
    char *saveptr = NULL;
    char *p = strtok_r(line, " \t\r\n", &saveptr);
    while (p != NULL && n < maxargc) {
        argv[n++] = p;
        p = strtok_r(NULL, " \t\r\n", &saveptr);
    }
    return n;
}

static int parse_loglevel(const char *s, kvs_loglevel_t *out) {
    if (strcasecmp(s, "debug") == 0) {
        *out = KVS_LOG_DEBUG;
        return 0;
    }
    if (strcasecmp(s, "verbose") == 0) {
        *out = KVS_LOG_VERBOSE;
        return 0;
    }
    if (strcasecmp(s, "notice") == 0) {
        *out = KVS_LOG_NOTICE;
        return 0;
    }
    if (strcasecmp(s, "warning") == 0) {
        *out = KVS_LOG_WARNING;
        return 0;
    }
    return -1;
}

static int parse_yesno(const char *s, int *out) {
    if (strcasecmp(s, "yes") == 0) {
        *out = 1;
        return 0;
    }
    if (strcasecmp(s, "no") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int parse_network_mode(const char *s, kvs_network_mode_t *out) {
    if (strcasecmp(s, "reactor") == 0) {
        *out = KVS_NETWORK_REACTOR;
        return 0;
    }
    if (strcasecmp(s, "proactor") == 0) {
        *out = KVS_NETWORK_PROACTOR;
        return 0;
    }
    if (strcasecmp(s, "ntyco") == 0) {
        *out = KVS_NETWORK_NTYCO;
        return 0;
    }
    return -1;
}

static int parse_data_structure(const char *s, kvs_data_structure_t *out) {
    if (strcasecmp(s, "array") == 0) {
        *out = KVS_DS_ARRAY;
        return 0;
    }
    if (strcasecmp(s, "rbtree") == 0) {
        *out = KVS_DS_RBTREE;
        return 0;
    }
    if (strcasecmp(s, "hash") == 0) {
        *out = KVS_DS_HASH;
        return 0;
    }
    return -1;
}

static int parse_rep_sync(const char *s, kvs_rep_sync_t *out) {
    if (strcasecmp(s, "ebpf") == 0) {
        *out = KVS_REP_SYNC_EBPF;
        return 0;
    }
    if (strcasecmp(s, "tcp") == 0) {
        *out = KVS_REP_SYNC_TCP;
        return 0;
    }
    return -1;
}

static void copy_str(char *dst, size_t dstsz, const char *src) {
    strncpy(dst, src, dstsz - 1);
    dst[dstsz - 1] = '\0';
}

/* -------------------------------------------------------------------------- */
/* defaults：与当前 kvstore.h 里常见默认宏一致 */
/* -------------------------------------------------------------------------- */

static void kvs_config_set_defaults(void) {
    copy_str(g_kvs_config.bind, sizeof(g_kvs_config.bind), "0.0.0.0");
    g_kvs_config.port = 2000;

    g_kvs_config.loglevel = KVS_LOG_NOTICE;

    g_kvs_config.appendonly = 0;
    g_kvs_config.aof_async_queue = 0;

    copy_str(g_kvs_config.log_file, sizeof(g_kvs_config.log_file), "server_commands.txt");
    copy_str(g_kvs_config.log_file_full_persistence, sizeof(g_kvs_config.log_file_full_persistence),
             "full_persistence/full_persistence.txt");

    g_kvs_config.mem_leak_check = 0;
    g_kvs_config.mem_pool = 0;
    g_kvs_config.max_message_size = 10000000;

    g_kvs_config.max_msg_buffer_length = 102400;

    g_kvs_config.data_structure = KVS_DS_RBTREE;
    g_kvs_config.network_mode = KVS_NETWORK_REACTOR;

    g_kvs_config.replica_is_master = 1;
    copy_str(g_kvs_config.master_host, sizeof(g_kvs_config.master_host), "127.0.0.1");
    g_kvs_config.master_port = 2000;
    copy_str(g_kvs_config.replica_announce_ip, sizeof(g_kvs_config.replica_announce_ip), "127.0.0.1");
    g_kvs_config.rep_sync = KVS_REP_SYNC_EBPF;
    g_kvs_config.recv_chunk = 1024;
    g_kvs_config.recv_length = 2048;
    g_kvs_config.server_raw_echo = 0;
}

/* -------------------------------------------------------------------------- */
/* 各 directive：argc/argv，argv[0] 为指令名 */
/* -------------------------------------------------------------------------- */

typedef int (*kvs_cfg_handler_fn)(int argc, char **argv);

static int h_bind(int argc, char **argv) {
    if (argc < 2)
        return -1;
    copy_str(g_kvs_config.bind, sizeof(g_kvs_config.bind), argv[1]);
    return 0;
}

static int h_port(int argc, char **argv) {
    if (argc < 2)
        return -1;
    int p = atoi(argv[1]);
    if (p <= 0 || p > 65535)
        return -1;
    g_kvs_config.port = p;
    return 0;
}

static int h_loglevel(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_loglevel(argv[1], &g_kvs_config.loglevel);
}

static int h_appendonly(int argc, char **argv) {
    if (argc < 2)
        return -1;
    if (parse_yesno(argv[1], &g_kvs_config.appendonly) != 0)
        return -1;
    return 0;
}


static int h_aof_async_queue(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_yesno(argv[1], &g_kvs_config.aof_async_queue);
}


static int h_log_file(int argc, char **argv) {
    if (argc < 2)
        return -1;
    copy_str(g_kvs_config.log_file, sizeof(g_kvs_config.log_file), argv[1]);
    return 0;
}

static int h_full_persistence_file(int argc, char **argv) {
    if (argc < 2)
        return -1;
    copy_str(g_kvs_config.log_file_full_persistence, sizeof(g_kvs_config.log_file_full_persistence),
              argv[1]);
    return 0;
}

static int h_mem_leak_check(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_yesno(argv[1], &g_kvs_config.mem_leak_check);
}

static int h_mem_pool(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_yesno(argv[1], &g_kvs_config.mem_pool);
}

static int h_max_message_size(int argc, char **argv) {
    if (argc < 2)
        return -1;
    g_kvs_config.max_message_size = atoi(argv[1]);
    if (g_kvs_config.max_message_size <= 0)
        return -1;
    return 0;
}

static int h_max_msg_buffer_length(int argc, char **argv) {
    if (argc < 2)
        return -1;
    g_kvs_config.max_msg_buffer_length = atoi(argv[1]);
    if (g_kvs_config.max_msg_buffer_length <= 0)
        return -1;
    return 0;
}



static int h_data_structure(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_data_structure(argv[1], &g_kvs_config.data_structure);
}

static int h_network_mode(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_network_mode(argv[1], &g_kvs_config.network_mode);
}

static int h_replicaof(int argc, char **argv) {
    if (argc < 3)
        return -1;
    if (strcasecmp(argv[1], "no") == 0 && strcasecmp(argv[2], "one") == 0) {
        g_kvs_config.replica_is_master = 1;
        return 0;
    }
    g_kvs_config.replica_is_master = 0;
    copy_str(g_kvs_config.master_host, sizeof(g_kvs_config.master_host), argv[1]);
    int mp = atoi(argv[2]);
    if (mp <= 0 || mp > 65535)
        return -1;
    g_kvs_config.master_port = mp;
    return 0;
}

static int h_replica_announce_ip(int argc, char **argv) {
    if (argc < 2)
        return -1;
    copy_str(g_kvs_config.replica_announce_ip, sizeof(g_kvs_config.replica_announce_ip), argv[1]);
    return 0;
}

static int h_rep_sync(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_rep_sync(argv[1], &g_kvs_config.rep_sync);
}

static int recv_chunk(int argc, char **argv) {
    if (argc < 2)
        return -1;
    int n = atoi(argv[1]);
    if (n <= 0 || n > (16 * 1024 * 1024))
        return -1;
    g_kvs_config.recv_chunk = n;
    return 0;
}

static int h_buffer_length(int argc, char **argv) {
    if (argc < 2)
        return -1;
    int n = atoi(argv[1]);
    if (n <= 0 || n > (16 * 1024 * 1024))
        return -1;
    g_kvs_config.recv_length = n;
    return 0;
}

static int h_server_raw_echo(int argc, char **argv) {
    if (argc < 2)
        return -1;
    return parse_yesno(argv[1], &g_kvs_config.server_raw_echo);
}

static const struct {
    const char *name;
    kvs_cfg_handler_fn fn;
} kvs_cfg_handlers[] = {
    {"bind", h_bind},
    {"port", h_port},
    {"loglevel", h_loglevel},
    {"appendonly", h_appendonly},
    {"aof-async-queue", h_aof_async_queue},
    {"log-file", h_log_file},
    {"full-persistence-file", h_full_persistence_file},
    {"mem-leak-check", h_mem_leak_check},
    {"mem-pool", h_mem_pool},
    {"max-message-size", h_max_message_size},
    {"max-msg-buffer-length", h_max_msg_buffer_length},
    {"data-structure", h_data_structure},
    {"network-mode", h_network_mode},
    {"replicaof", h_replicaof},
    {"replica-announce-ip", h_replica_announce_ip},
    {"rep-sync", h_rep_sync},
    {"recv-chunk", recv_chunk},
    {"buffer-length", h_buffer_length},
    {"server-raw-echo", h_server_raw_echo},
};

static int dispatch_cfg_line(int argc, char **argv) {
    if (argc < 1)
        return 0;

    size_t i;
    for (i = 0; i < sizeof(kvs_cfg_handlers) / sizeof(kvs_cfg_handlers[0]); i++) {
        if (strcasecmp(argv[0], kvs_cfg_handlers[i].name) == 0)
            return kvs_cfg_handlers[i].fn(argc, argv);
    }
    return 0;
}

/* -------------------------------------------------------------------------- */

int kvs_config_load(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "kvs_config_load: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }

    kvs_config_set_defaults();

    char line[1024];
    char work[1024];
    char *argv[32];

    while (fgets(line, sizeof(line), fp)) {
        trim_inplace(line);
        if (line[0] == '\0' || line[0] == '#')
            continue;

        copy_str(work, sizeof(work), line);
        int argc = tokenize(work, argv, (int)(sizeof(argv) / sizeof(argv[0])));
        if (argc < 1)
            continue;

        if (dispatch_cfg_line(argc, argv) != 0) {
            fprintf(stderr, "config: error at directive '%s'\n", argv[0]);
            fclose(fp);
            return -1;
        }
    }

    fclose(fp);
    return 0;
}

static const char *str_loglevel(kvs_loglevel_t v) {
    switch (v) {
    case KVS_LOG_DEBUG:
        return "debug";
    case KVS_LOG_VERBOSE:
        return "verbose";
    case KVS_LOG_NOTICE:
        return "notice";
    case KVS_LOG_WARNING:
        return "warning";
    default:
        return "?";
    }
}

static const char *str_network(kvs_network_mode_t v) {
    switch (v) {
    case KVS_NETWORK_REACTOR:
        return "reactor";
    case KVS_NETWORK_PROACTOR:
        return "proactor";
    case KVS_NETWORK_NTYCO:
        return "ntyco";
    default:
        return "?";
    }
}

static const char *str_ds(kvs_data_structure_t v) {
    switch (v) {
    case KVS_DS_ARRAY:
        return "array";
    case KVS_DS_RBTREE:
        return "rbtree";
    case KVS_DS_HASH:
        return "hash";
    default:
        return "?";
    }
}

static const char *str_rep_sync(kvs_rep_sync_t v) {
    switch (v) {
    case KVS_REP_SYNC_EBPF:
        return "ebpf";
    case KVS_REP_SYNC_TCP:
        return "tcp";
    default:
        return "?";
    }
}




void kvs_config_dump(FILE *fp) {
    (void)fp;
    kvs_log(KVS_LOG_NOTICE, "[kvs_config]\n");
    kvs_log(KVS_LOG_NOTICE, "  bind                      = %s\n", g_kvs_config.bind);
    kvs_log(KVS_LOG_NOTICE, "  port                      = %d\n", g_kvs_config.port);
    kvs_log(KVS_LOG_NOTICE, "  loglevel                  = %d (%s)\n", (int)g_kvs_config.loglevel,
            str_loglevel(g_kvs_config.loglevel));
    kvs_log(KVS_LOG_NOTICE, "  appendonly                = %d\n", g_kvs_config.appendonly);
    kvs_log(KVS_LOG_NOTICE, "  aof_async_queue           = %d\n", g_kvs_config.aof_async_queue);
    kvs_log(KVS_LOG_NOTICE, "  log_file                  = %s\n", g_kvs_config.log_file);
    kvs_log(KVS_LOG_NOTICE, "  log_file_full_persistence= %s\n", g_kvs_config.log_file_full_persistence);
    kvs_log(KVS_LOG_NOTICE, "  mem_leak_check            = %d\n", g_kvs_config.mem_leak_check);
    kvs_log(KVS_LOG_NOTICE, "  mem_pool                  = %d\n", g_kvs_config.mem_pool);
    kvs_log(KVS_LOG_NOTICE, "  max_message_size          = %d\n", g_kvs_config.max_message_size);
    kvs_log(KVS_LOG_NOTICE, "  max_msg_buffer_length     = %d\n", g_kvs_config.max_msg_buffer_length);
    kvs_log(KVS_LOG_NOTICE, "  data_structure            = %d (%s)\n", (int)g_kvs_config.data_structure,
            str_ds(g_kvs_config.data_structure));
    kvs_log(KVS_LOG_NOTICE, "  network_mode              = %d (%s)\n", (int)g_kvs_config.network_mode,
            str_network(g_kvs_config.network_mode));
    kvs_log(KVS_LOG_NOTICE, "  replica_is_master         = %d\n", g_kvs_config.replica_is_master);
    kvs_log(KVS_LOG_NOTICE, "  master_host               = %s\n", g_kvs_config.master_host);
    kvs_log(KVS_LOG_NOTICE, "  master_port               = %d\n", g_kvs_config.master_port);
    kvs_log(KVS_LOG_NOTICE, "  replica_announce_ip       = %s\n", g_kvs_config.replica_announce_ip);
    kvs_log(KVS_LOG_NOTICE, "  rep_sync                  = %d (%s)\n", (int)g_kvs_config.rep_sync,
            str_rep_sync(g_kvs_config.rep_sync));
    kvs_log(KVS_LOG_NOTICE, "  recv_chunk                = %d\n", g_kvs_config.recv_chunk);
    kvs_log(KVS_LOG_NOTICE, "  recv_length               = %d\n", g_kvs_config.recv_length);
    kvs_log(KVS_LOG_NOTICE, "  server_raw_echo           = %d\n", g_kvs_config.server_raw_echo);
}

void kvs_log(kvs_loglevel_t level, const char *fmt, ...) {
    if (level < g_kvs_config.loglevel)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
