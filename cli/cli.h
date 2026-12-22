/* cli.h - shared declarations of the gusgu command-line tool. Uses only the public API (gusgu.h). */
#ifndef GUSGU_CLI_H
#define GUSGU_CLI_H

#include <signal.h>

#include "gusgu.h"
#include "json.h"

#define CLI_IMPL "gusgu " GUSGU_VERSION_STRING

typedef struct cli_opts {
    const char *prog;           /* argv[0] */
    int sim, json, raw, ungated;
    int once;                   /* watch --once */
    int linear, duty_space;     /* light level/ramp: --linear, --duty */
    int has_gamma; double gamma;
    int has_step; int step;
    double slow_limit_ms;       /* GUSGU_SLOW_LIMIT_MS / LIGHTLAB_WATCHDOG_MS, 0 = library default */
} cli_opts;

/* main.c */
extern volatile sig_atomic_t g_stop;          /* set (to the signal number) by SIGINT / SIGTERM / SIGHUP */
void cli_install_signals(void);               /* handlers without SA_RESTART, SIGPIPE ignored */
void cli_open_opts(gusgu_open_opts *o, const cli_opts *c, unsigned flags, double lock_wait_s);
int cli_open_errcode(int err);                /* exit code of a failed gusgu_open() */
int cli_err_exit(int err, const gusgu_result *res);   /* contract mapping of a library code to an exit code */

/* emit.c: the light lab line protocol's JSON building blocks (ports of the helper's j* functions). d may be NULL
 * (before the device is open). */
void emit_stream(const gusgu_dev *d);                         /* ,"stream":{...} */
void emit_device(const gusgu_dev *d);                         /* ,"device":{...} */
void emit_req(const gusgu_result *res, const gusgu_dev *d);   /* ,"req":{...} and the fail objects */
void emit_regs_age(const gusgu_dev *d, int fresh);            /* ,"regs_fresh":..,"regs_ts":..,"regs_age_ms":.. */
void emit_jstate(const gusgu_dev *d, const gusgu_light_state *s, int full);   /* ,"regs":{..},"mode":..,"can":{..} (nothing if !valid) */
void emit_can(const gusgu_dev *d, const gusgu_light_state *s);/* ,"can":{..}; s NULL: no state read */
void emit_writes(const gusgu_result *res);                    /* ,"writes":[..] */
void emit_info(const gusgu_dev *d);                           /* ,"info":{..} */
/* One response line. id < 0: no "id" key (one-shot commands); exit >= 0: adds "exit". dur_ms is measured by the caller. */
void emit_response(const gusgu_dev *d, long id, const char *name, const gusgu_result *res, double dur_ms,
                   int has_info, int exit_code);
/* {"event":"exit",...} before any light command ran. res may be NULL. Returns nothing; the caller picks the code. */
void emit_exit_line(const gusgu_dev *d, const char *reason, const char *err, const gusgu_result *res);
void emit_progress(const gusgu_dev *d, long id, const gusgu_progress *p);   /* id < 0: no "id" */
const char *startup_reason(const gusgu_result *res);          /* "usb-error" if a request failed, else "no-device" */

/* serve.c */
int cmd_serve(const cli_opts *o);

/* watch.c */
int cmd_stream_state(const cli_opts *o);
int cmd_stream_watch(const cli_opts *o, int interval_ms);   /* the helper's lines; used by stream-watch and watch --json */
int cmd_watch(const cli_opts *o, int interval_ms);          /* text by default, helper lines with --json */
int cmd_watch_once(const cli_opts *o);
void emit_stream_event(const gusgu_stream_info *si, int hb);

/* cmds.c: one-shot commands. args = the words after the command. */
int cmd_status(const cli_opts *o);
int cmd_light(const cli_opts *o, int argc, char **argv);
int cmd_cam(const cli_opts *o, int argc, char **argv);

#endif
