#ifndef KVS_LOG_H
#define KVS_LOG_H

#include "kvs_config.h"

#ifdef __cplusplus
extern "C" {
#endif

void kvs_log_set_level(kvs_loglevel_t level);
kvs_loglevel_t kvs_log_get_level(void);

void kvs_log_emit(kvs_loglevel_t level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

void kvs_log_emit_errno(kvs_loglevel_t level, const char* tag, const char* msg);

#define KVS_LOGD(tag, fmt, ...) kvs_log_emit(KVS_LOG_DEBUG, (tag), (fmt), ##__VA_ARGS__)
#define KVS_LOGV(tag, fmt, ...) kvs_log_emit(KVS_LOG_VERBOSE, (tag), (fmt), ##__VA_ARGS__)
#define KVS_LOGN(tag, fmt, ...) kvs_log_emit(KVS_LOG_NOTICE,  (tag), (fmt), ##__VA_ARGS__)
#define KVS_LOGW(tag, fmt, ...) kvs_log_emit(KVS_LOG_WARNING, (tag), (fmt), ##__VA_ARGS__)

/* 为了不大改现有调用点：I/E 映射到 Redis 风格 NOTICE/WARNING */
#define KVS_LOGI(tag, fmt, ...) KVS_LOGN((tag), (fmt), ##__VA_ARGS__)
#define KVS_LOGE(tag, fmt, ...) KVS_LOGW((tag), (fmt), ##__VA_ARGS__)

#define KVS_LOGW_ERRNO(tag, msg) kvs_log_emit_errno(KVS_LOG_WARNING, (tag), (msg))
#define KVS_LOGE_ERRNO(tag, msg) KVS_LOGW_ERRNO((tag), (msg))

#ifdef __cplusplus
}
#endif

#endif /* KVS_LOG_H */
