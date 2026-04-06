#include "kvs_log.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* kvs_log_level_name(kvs_loglevel_t level) {
    switch (level) {
        case KVS_LOG_DEBUG: return "DEBUG";
        case KVS_LOG_VERBOSE: return "VERBOSE";
        case KVS_LOG_NOTICE:  return "NOTICE";
        case KVS_LOG_WARNING: return "WARNING";
        default:            return "UNKNOWN";
    }
}

static FILE* kvs_log_stream(kvs_loglevel_t level) {
    return (level >= KVS_LOG_WARNING) ? stderr : stdout;
}

static void kvs_log_timestamp(char* buf, size_t buflen) {
    time_t now = time(NULL);
    struct tm tm_now;
#if defined(_WIN32)
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    strftime(buf, buflen, "%Y-%m-%d %H:%M:%S", &tm_now);
}

void kvs_log_emit(kvs_loglevel_t level, const char* tag, const char* fmt, ...) {
    if (level < g_kvs_config.loglevel) {
        return;
    }

    char ts[32];
    kvs_log_timestamp(ts, sizeof(ts));

    FILE* out = kvs_log_stream(level);
    fprintf(out, "[%s] %s", ts, kvs_log_level_name(level));
    if (tag && tag[0] != '\0') {
        fprintf(out, " [%s]", tag);
    }
    fputc(' ', out);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);

    fputc('\n', out);
    fflush(out);
}

void kvs_log_emit_errno(kvs_loglevel_t level, const char* tag, const char* msg) {
    int e = errno;
    if (level < g_kvs_config.loglevel) {
        return;
    }

    char ts[32];
    kvs_log_timestamp(ts, sizeof(ts));

    FILE* out = kvs_log_stream(level);
    fprintf(out, "[%s] %s", ts, kvs_log_level_name(level));
    if (tag && tag[0] != '\0') {
        fprintf(out, " [%s]", tag);
    }
    fprintf(out, " %s: %s (%d)\n", msg ? msg : "errno", strerror(e), e);
    fflush(out);
}
