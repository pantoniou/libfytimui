/*
 * test_fytim_scheme.c - the terminal reports a change of colour scheme.
 *
 * With fytim_cfg.scheme_reports the library enables mode 2031 and turns
 * CSI ? 997 ; 1|2 n into FYTIM_EVENT_SCHEME. Without it the mode stays off.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "libfytimui.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "test_pty.h"

static int failures;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if(!(cond)) {                                                       \
            ++failures;                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                   \
    } while(0)

struct pty_h {
    struct fytim *ft;
    int master;
    int slave;
    pthread_t drainer;
    int drainer_live;
    volatile int stop;
    char log[1 << 16];          /* all output; read after the drainer stops */
    size_t log_len;
};

/* The drainer keeps the pty from filling and records what was written. */
static void *drain_thread(void *arg)
{
    struct pty_h *h = arg;
    char buf[4096];

    while(!h->stop){
        struct pollfd pfd;
        pfd.fd = h->master; pfd.events = POLLIN; pfd.revents = 0;
        if(poll(&pfd, 1, 20) <= 0) continue;
        for(;;){
            ssize_t n = read(h->master, buf, sizeof buf);
            if(n <= 0) break;
            if(h->log_len + (size_t)n < sizeof h->log - 1){
                memcpy(h->log + h->log_len, buf, (size_t)n);
                h->log_len += (size_t)n;
            }
        }
    }
    return NULL;
}

static void drain_stop(struct pty_h *h)
{
    if(!h->drainer_live) return;
    h->stop = 1;
    pthread_join(h->drainer, NULL);
    h->drainer_live = 0;
    /* The thread can leave on the stop flag before it reads what was written
     * last, such as the restore at destroy: take the rest here. */
    for(;;){
        ssize_t n = read(h->master, h->log + h->log_len,
                         sizeof h->log - 1 - h->log_len);
        if(n <= 0) break;
        h->log_len += (size_t)n;
    }
    h->log[h->log_len] = 0;
}

static int h_open(struct pty_h *h, const char *name, bool reports)
{
    struct fytim_cfg cfg;
    struct winsize ws;

    memset(h, 0, sizeof *h);
    if(!timui_test_open_pty_pair(name, &h->master, &h->slave)) return 0;
    memset(&ws, 0, sizeof ws);
    ws.ws_row = 24;
    ws.ws_col = 80;
    CHECK(ioctl(h->master, TIOCSWINSZ, &ws) == 0);
    fcntl(h->master, F_SETFL, O_NONBLOCK);
    fytim_cfg_default(&cfg);
    cfg.input_fd  = h->slave;
    cfg.output_fd = h->slave;
    cfg.scheme_reports = reports;
    h->ft = fytim_create(&cfg);
    if(!h->ft){ close(h->master); close(h->slave); return 0; }
    h->drainer_live = pthread_create(&h->drainer, NULL, drain_thread, h) == 0;
    CHECK(h->drainer_live);
    return 1;
}

static void h_close(struct pty_h *h)
{
    drain_stop(h);
    fytim_destroy(h->ft);
    close(h->master);
    close(h->slave);
}

/* Pump, then return the scheme events seen as a string of d (dark) and l
 * (light), in order. */
static const char *pump_schemes(struct pty_h *h)
{
    static char out[32];
    struct fytim_event ev;
    size_t n = 0;

    CHECK(fytim_pump(h->ft) == FYTIM_OK);
    while(fytim_next_event(h->ft, &ev))
        if(ev.type == FYTIM_EVENT_SCHEME && n + 1 < sizeof out)
            out[n++] = ev.light ? 'l' : 'd';
    out[n] = 0;
    return out;
}

static void send_bytes(struct pty_h *h, const char *s)
{
    CHECK(write(h->master, s, strlen(s)) == (ssize_t)strlen(s));
}

static void test_reports_become_events(void)
{
    struct pty_h h;

    if(!h_open(&h, "scheme_events", true)) return;
    CHECK(!strcmp(pump_schemes(&h), ""));
    send_bytes(&h, "\x1b[?997;2n");
    CHECK(!strcmp(pump_schemes(&h), "l"));
    send_bytes(&h, "\x1b[?997;1n");
    CHECK(!strcmp(pump_schemes(&h), "d"));
    /* no event for other private replies, and none from a plain feed */
    send_bytes(&h, "\x1b[?996;1n\x1b[?997;3n");
    CHECK(!strcmp(pump_schemes(&h), ""));
    h_close(&h);
}

static void test_two_reports_in_one_read_keep_order(void)
{
    struct pty_h h;

    if(!h_open(&h, "scheme_order", true)) return;
    CHECK(!strcmp(pump_schemes(&h), ""));
    send_bytes(&h, "\x1b[?997;2n\x1b[?997;1n\x1b[?997;2n");
    CHECK(!strcmp(pump_schemes(&h), "ldl"));
    h_close(&h);
}

static void test_mode_is_enabled_and_restored(void)
{
    struct pty_h h;

    if(!h_open(&h, "scheme_mode", true)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    fytim_destroy(h.ft);
    h.ft = NULL;
    drain_stop(&h);
    CHECK(strstr(h.log, "\x1b[?2031h") != NULL);
    CHECK(strstr(h.log, "\x1b[?2031l") != NULL);
    CHECK(strstr(h.log, "\x1b[?2031h") < strstr(h.log, "\x1b[?2031l"));
    close(h.master);
    close(h.slave);
}

static void test_mode_is_off_by_default(void)
{
    struct pty_h h;

    if(!h_open(&h, "scheme_off", false)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    fytim_destroy(h.ft);
    h.ft = NULL;
    drain_stop(&h);
    CHECK(strstr(h.log, "?2031") == NULL);
    close(h.master);
    close(h.slave);
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    { "reports_become_events", test_reports_become_events },
    { "two_reports_keep_order", test_two_reports_in_one_read_keep_order },
    { "mode_is_enabled_and_restored", test_mode_is_enabled_and_restored },
    { "mode_is_off_by_default", test_mode_is_off_by_default },
};

int main(int argc, char **argv)
{
    size_t i;

    if(argc > 1 && strcmp(argv[1], "--list") == 0){
        for(i = 0; i < sizeof cases / sizeof cases[0]; i++)
            printf("%s\n", cases[i].name);
        return 0;
    }
    for(i = 0; i < sizeof cases / sizeof cases[0]; i++){
        if(argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        printf("== %s\n", cases[i].name);
        cases[i].fn();
    }
    return failures ? 1 : 0;
}
