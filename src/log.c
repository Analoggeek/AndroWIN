/*
 * log.c - leveled logger implementation.
 *
 * Deliberately not thread-safe beyond a single fprintf call per message: we
 * log one complete line at a time, which is atomic enough on a pipe/tty for
 * the volume a VMM produces. Revisit if we ever add a hot logging path.
 */
#include <stdio.h>
#include <string.h>

#include "log.h"

static int g_level = LOG_INFO;

void log_set_level(int level)
{
	if (level < LOG_ERROR)
		level = LOG_ERROR;
	if (level > LOG_TRACE)
		level = LOG_TRACE;
	g_level = level;
}

int log_get_level(void)
{
	return g_level;
}

void log_vmsg(enum log_level level, const char *fmt, va_list ap)
{
	static const char *const tags[] = {
		[LOG_ERROR] = "error",
		[LOG_WARN]  = "warn",
		[LOG_INFO]  = "info",
		[LOG_DEBUG] = "debug",
		[LOG_TRACE] = "trace",
	};

	if ((int)level > g_level || fmt == NULL)
		return;

	fprintf(stderr, "%s: ", tags[level]);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	fflush(stderr);
}

void log_msg(enum log_level level, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	log_vmsg(level, fmt, ap);
	va_end(ap);
}
