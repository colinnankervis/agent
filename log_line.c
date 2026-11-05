#include "log_line.h"

#include <string.h>
#include <time.h>

static char game_field[64];
static char who_field[64];

static void copy_field(char *dst, size_t n, const char *name)
{
    if (n == 0) {
        return;
    }
    if (!name) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, n, "%s", name);
}

void log_set_game(const char *name)
{
    copy_field(game_field, sizeof game_field, name);
}

void log_set_who(const char *name)
{
    copy_field(who_field, sizeof who_field, name);
}

void log_linev(FILE *fp, const char *program, const char *fmt, va_list ap)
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
    fprintf(fp, "%s %s", stamp, program);
    if (game_field[0]) {
        fprintf(fp, " %s", game_field);
    }
    if (who_field[0]) {
        fprintf(fp, " %s", who_field);
    }
    fprintf(fp, ": ");
    vfprintf(fp, fmt, ap);
    funlockfile(fp);
}

void log_line(FILE *fp, const char *program, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    log_linev(fp, program, fmt, ap);
    va_end(ap);
}

void worker_note(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    log_linev(stderr, "agentworker", fmt, ap);
    va_end(ap);
}
