/*
 * test_fytim_clipboard.c - read the clipboard of the terminal (OSC 5522).
 *
 * The request goes out as one OSC string, and the answer, in as many strings
 * as the terminal chooses, comes back as one FYTIM_EVENT_CLIPBOARD.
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

static int h_open(struct pty_h *h, const char *name, bool reads)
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
    cfg.clipboard_read = reads;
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


#define PNG_B64 "aW1hZ2UvcG5n"

static void send_bytes(struct pty_h *h, const char *s)
{
    CHECK(write(h->master, s, strlen(s)) == (ssize_t)strlen(s));
}

/* Pump and return the first clipboard event, with its data copied to @data
 * (NUL terminated). The status is FYTIM_CLIPBOARD_NONE for none. */
static enum fytim_clipboard_status pump_clip(struct pty_h *h, char *data,
                                             size_t cap, size_t *len)
{
    struct fytim_event ev;
    enum fytim_clipboard_status st = FYTIM_CLIPBOARD_NONE;

    data[0] = 0;
    *len = 0;
    CHECK(fytim_pump(h->ft) == FYTIM_OK);
    while(fytim_next_event(h->ft, &ev)){
        if(ev.type != FYTIM_EVENT_CLIPBOARD || st != FYTIM_CLIPBOARD_NONE)
            continue;
        st = ev.clipboard;
        if(ev.text && ev.text_len < cap){
            memcpy(data, ev.text, ev.text_len);
            data[ev.text_len] = 0;
            *len = ev.text_len;
        }
        CHECK((ev.text != NULL) == (st == FYTIM_CLIPBOARD_OK));
    }
    return st;
}

static void test_request_is_written(void)
{
    struct pty_h h;

    if(!h_open(&h, "clip_req", true)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    CHECK(!fytim_clipboard_pending(h.ft));
    CHECK(fytim_clipboard_request(h.ft, "image/png", 1000) == FYTIM_OK);
    CHECK(fytim_clipboard_pending(h.ft));
    /* one at a time */
    CHECK(fytim_clipboard_request(h.ft, "image/png", 1000) ==
          FYTIM_ERR_INVALID);
    fytim_destroy(h.ft);
    h.ft = NULL;
    drain_stop(&h);
    CHECK(strstr(h.log, "\x1b]5522;type=read;" PNG_B64 "\x1b\\") != NULL);
    close(h.master);
    close(h.slave);
}

static void test_off_by_default(void)
{
    struct pty_h h;

    if(!h_open(&h, "clip_off", false)) return;
    CHECK(fytim_clipboard_request(h.ft, "image/png", 1000) ==
          FYTIM_ERR_UNSUPPORTED);
    CHECK(!fytim_clipboard_pending(h.ft));
    fytim_destroy(h.ft);
    h.ft = NULL;
    drain_stop(&h);
    CHECK(strstr(h.log, "5522") == NULL);
    close(h.master);
    close(h.slave);
}

static void test_answer_is_one_event(void)
{
    struct pty_h h;
    char data[64];
    size_t n;

    if(!h_open(&h, "clip_answer", true)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    CHECK(fytim_clipboard_request(h.ft, "image/png", 1000) == FYTIM_OK);
    send_bytes(&h, "\x1b]5522;type=read:status=OK\x1b\\");
    send_bytes(&h, "\x1b]5522;type=read:status=DATA:mime=" PNG_B64
                   ";aGVs\x1b\\");
    send_bytes(&h, "\x1b]5522;type=read:status=DATA:mime=" PNG_B64
                   ";bG8=\x07");           /* BEL ends a string, as ST */
    CHECK(pump_clip(&h, data, sizeof data, &n) == FYTIM_CLIPBOARD_NONE);
    send_bytes(&h, "\x1b]5522;type=read:status=DONE\x1b\\");
    CHECK(pump_clip(&h, data, sizeof data, &n) == FYTIM_CLIPBOARD_OK);
    CHECK(n == 5 && !strcmp(data, "hello"));
    CHECK(!fytim_clipboard_pending(h.ft));
    h_close(&h);
}

/* A whole screenshot comes as many strings, some of them in one read. */
static void test_many_chunks(void)
{
    struct pty_h h;
    struct fytim_event ev;
    char chunk[4200], line[4300];
    size_t i, k, off, total = 0;
    int got = 0;

    if(!h_open(&h, "clip_many", true)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    CHECK(fytim_clipboard_request(h.ft, "image/png", 1 << 20) == FYTIM_OK);
    memset(chunk, 'A', 4096);       /* 3072 bytes of zero in each */
    chunk[4096] = 0;
    send_bytes(&h, "\x1b]5522;type=read:status=OK\x1b\\");
    for(i = 0; i < 20; i++){
        snprintf(line, sizeof line,
                 "\x1b]5522;type=read:status=DATA:mime=" PNG_B64 ";%s\x1b\\",
                 chunk);
        /* The input queue of a tty is small (1 KiB on macOS) and a frame
         * reads 256 bytes: send 200 at a time, and pump between. */
        for(off = 0; off < strlen(line); off += 200){
            size_t part = strlen(line) - off < 200 ? strlen(line) - off : 200;

            CHECK(write(h.master, line + off, part) == (ssize_t)part);
            for(k = 0; k < 2; k++)
                CHECK(fytim_pump(h.ft) == FYTIM_OK);
        }
    }
    send_bytes(&h, "\x1b]5522;type=read:status=DONE\x1b\\");
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    while(fytim_next_event(h.ft, &ev)){
        if(ev.type != FYTIM_EVENT_CLIPBOARD) continue;
        got++;
        CHECK(ev.clipboard == FYTIM_CLIPBOARD_OK);
        total = ev.text_len;
        CHECK(ev.text && ev.text[0] == 0 && ev.text[total - 1] == 0);
    }
    CHECK(got == 1);
    CHECK(total == 20 * 3072);
    h_close(&h);
}

static void test_failures_are_events(void)
{
    static const struct { const char *s; enum fytim_clipboard_status st; } t[] = {
        { "\x1b]5522;type=read:status=EPERM\x1b\\", FYTIM_CLIPBOARD_DENIED },
        { "\x1b]5522;type=read:status=ENOSYS\x1b\\", FYTIM_CLIPBOARD_UNSUPPORTED },
        { "\x1b]5522;type=read:status=DONE\x1b\\", FYTIM_CLIPBOARD_EMPTY },
        { "\x1b]5522;type=read:status=EIO\x1b\\", FYTIM_CLIPBOARD_FAILED },
    };
    struct pty_h h;
    char data[16];
    size_t i, n;

    if(!h_open(&h, "clip_fail", true)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    for(i = 0; i < sizeof t / sizeof t[0]; i++){
        CHECK(fytim_clipboard_request(h.ft, "image/png", 1000) == FYTIM_OK);
        send_bytes(&h, t[i].s);
        CHECK(pump_clip(&h, data, sizeof data, &n) == t[i].st);
        CHECK(!fytim_clipboard_pending(h.ft));
    }
    CHECK(fytim_clipboard_request(h.ft, "image/png", 4) == FYTIM_OK);
    send_bytes(&h, "\x1b]5522;type=read:status=DATA:mime=" PNG_B64
                   ";aGVsbG8=\x1b\\");
    CHECK(pump_clip(&h, data, sizeof data, &n) == FYTIM_CLIPBOARD_TOO_BIG);
    h_close(&h);
}

/* An answer that nobody asked for, and one that was cancelled, are no event
 * and no keys: the next line the user types is what they typed. */
static void test_unasked_answer_is_silent(void)
{
    struct pty_h h;
    struct fytim_event ev;
    char data[16];
    size_t n;
    int lines = 0;

    if(!h_open(&h, "clip_silent", true)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    send_bytes(&h, "\x1b]5522;type=read:status=DATA:mime=" PNG_B64
                   ";aGVsbG8=\x1b\\\x1b]5522;type=read:status=DONE\x1b\\");
    CHECK(pump_clip(&h, data, sizeof data, &n) == FYTIM_CLIPBOARD_NONE);
    CHECK(fytim_clipboard_request(h.ft, "image/png", 1000) == FYTIM_OK);
    fytim_clipboard_cancel(h.ft);
    CHECK(!fytim_clipboard_pending(h.ft));
    send_bytes(&h, "\x1b]5522;type=read:status=DONE\x1b\\hi\r");
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    while(fytim_next_event(h.ft, &ev)){
        CHECK(ev.type != FYTIM_EVENT_CLIPBOARD);
        if(ev.type == FYTIM_EVENT_LINE){
            lines++;
            CHECK(ev.text_len == 2 && !memcmp(ev.text, "hi", 2));
        }
    }
    CHECK(lines == 1);
    h_close(&h);
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    { "request_is_written", test_request_is_written },
    { "off_by_default", test_off_by_default },
    { "answer_is_one_event", test_answer_is_one_event },
    { "many_chunks", test_many_chunks },
    { "failures_are_events", test_failures_are_events },
    { "unasked_answer_is_silent", test_unasked_answer_is_silent },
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
