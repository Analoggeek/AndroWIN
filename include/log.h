/*
 * log.h - tiny leveled logger.
 *
 * Why not printf(): a VMM mixes long-lived host threads with guest-triggered
 * error paths. One choke point means we can later add timestamps, file output
 * or rate limiting without touching call sites.
 */
#ifndef VMMON_LOG_H
#define VMMON_LOG_H

#include <stdarg.h>

enum log_level {
	LOG_ERROR = 0,
	LOG_WARN  = 1,
	LOG_INFO  = 2,
	LOG_DEBUG = 3,
	LOG_TRACE = 4,
};

/* 0 = errors only, 2 = default, 4 = everything. Levels above are masked out. */
void log_set_level(int level);
int  log_get_level(void);

/* All output goes to stderr so stdout stays usable for machine-readable data. */
void log_msg(enum log_level level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

void log_vmsg(enum log_level level, const char *fmt, va_list ap);

#define log_error(...) log_msg(LOG_ERROR, __VA_ARGS__)
#define log_warn(...)  log_msg(LOG_WARN, __VA_ARGS__)
#define log_info(...)  log_msg(LOG_INFO, __VA_ARGS__)
#define log_debug(...) log_msg(LOG_DEBUG, __VA_ARGS__)

#endif /* VMMON_LOG_H */
