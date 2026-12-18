#include "log.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

static pthread_once_t log_once = PTHREAD_ONCE_INIT;
static _Atomic nv_log_level log_level = NV_LOG_WARN;

static const char *log_level_name(nv_log_level level)
{
    switch (level) {
    case NV_LOG_ERROR:
        return "error";
    case NV_LOG_WARN:
        return "warn";
    case NV_LOG_INFO:
        return "info";
    case NV_LOG_DEBUG:
        return "debug";
    case NV_LOG_NONE:
    default:
        return "none";
    }
}

static nv_log_level parse_log_level(const char *value)
{
    if (!value || !*value) {
        return NV_LOG_WARN;
    }
    if (strcasecmp(value, "0") == 0 || strcasecmp(value, "none") == 0 ||
        strcasecmp(value, "off") == 0) {
        return NV_LOG_NONE;
    }
    if (strcasecmp(value, "1") == 0 || strcasecmp(value, "all") == 0 ||
        strcasecmp(value, "verbose") == 0) {
        return NV_LOG_DEBUG;
    }
    if (strcasecmp(value, "error") == 0) {
        return NV_LOG_ERROR;
    }
    if (strcasecmp(value, "warn") == 0 || strcasecmp(value, "warning") == 0) {
        return NV_LOG_WARN;
    }
    if (strcasecmp(value, "info") == 0) {
        return NV_LOG_INFO;
    }
    if (strcasecmp(value, "debug") == 0) {
        return NV_LOG_DEBUG;
    }
    return NV_LOG_WARN;
}

static void log_configure(void)
{
    atomic_store_explicit(&log_level, parse_log_level(getenv("NV_LOG")),
                          memory_order_relaxed);
}

void nv_log_init(void)
{
    pthread_once(&log_once, log_configure);
}

bool nv_log_enabled(nv_log_level level)
{
    nv_log_init();
    return level != NV_LOG_NONE &&
           (int)level <= (int)atomic_load_explicit(&log_level,
                                                   memory_order_relaxed);
}

void nv_log_write(nv_log_level level, const char *function,
                  const char *format, ...)
{
    va_list args;
    va_start(args, format);
    flockfile(stderr);
    fprintf(stderr, "nv-va: %s: %s: ", log_level_name(level),
            function ? function : "?");
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    funlockfile(stderr);
    va_end(args);
}
