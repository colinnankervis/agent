/* Local time, the program name, then the message.
   flockfile keeps one line whole when several threads write.
   The stamp is local time, "%Y-%m-%d %H:%M:%S". */
#ifndef AGENT_LOG_LINE_H
#define AGENT_LOG_LINE_H

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

static inline void log_linev(FILE *fp, const char *program, const char *fmt, va_list ap)
{
    char stamp[32];
    time_t now;
    struct tm tm;

    now = time(NULL);
    if (localtime_r(&now, &tm) == NULL ||
        strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm) == 0) {
        snprintf(stamp, sizeof stamp, "0000-00-00 00:00:00");
    }
    flockfile(fp);
    fprintf(fp, "%s %s: ", stamp, program);
    vfprintf(fp, fmt, ap);
    funlockfile(fp);
}

__attribute__((format(printf, 3, 4)))
static inline void log_line(FILE *fp, const char *program, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    log_linev(fp, program, fmt, ap);
    va_end(ap);
}

__attribute__((format(printf, 1, 2)))
static inline void worker_note(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    log_linev(stderr, "worker", fmt, ap);
    va_end(ap);
}

#endif
