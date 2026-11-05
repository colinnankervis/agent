/* Local time, the program name, then the message.
   flockfile keeps one line whole when several threads write.
   The stamp is local time, "%Y-%m-%d %H:%M:%S".
   log_set_game and log_set_who add fields before the colon.
   An empty name is omitted. */
#ifndef AGENT_LOG_LINE_H
#define AGENT_LOG_LINE_H

#include <stdarg.h>
#include <stdio.h>

void log_set_game(const char *name);
void log_set_who(const char *name);

void log_linev(FILE *fp, const char *program, const char *fmt, va_list ap);

__attribute__((format(printf, 3, 4)))
void log_line(FILE *fp, const char *program, const char *fmt, ...);

__attribute__((format(printf, 1, 2)))
void worker_note(const char *fmt, ...);

#endif
