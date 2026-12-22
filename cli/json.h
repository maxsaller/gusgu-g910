/* json.h - tiny JSON line builder for the gusgu CLI (a port of the helper's jb/jstr/jemit). */
#ifndef GUSGU_CLI_JSON_H
#define GUSGU_CLI_JSON_H

#include <stddef.h>

#if defined(__GNUC__)
#define GUSGU_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define GUSGU_PRINTF(a, b)
#endif

void jb(const char *fmt, ...) GUSGU_PRINTF(1, 2);   /* append to the line buffer */
void jstr(const char *s);                           /* append a JSON string (non-ASCII as \u00xx, like the helper) */
void jreset(void);                                  /* start a new line */
void jemit(void);                                   /* write the line + '\n' to stdout and flush */
const char *ts_now(void);                           /* wall clock HH:MM:SS.mmm (static buffer) */
double mono_ms(void);                               /* CLOCK_MONOTONIC in ms */

#endif
