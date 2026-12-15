/*
 * test_fytim_paste.c - the host sees a bracketed paste whole, and may replace it.
 *
 * A paste comes in reads of 256 bytes. The filter gets it in one piece, empty
 * or not, and what it returns goes into the input line in its place.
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
    (void)reads;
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



static int calls;
static size_t last_len;
static char last_text[9000];
static const char *answer;          /* what the filter returns, NULL: leave */

static char *filter(void *user, const char *text, size_t len)
{
    (void)user;
    calls++;
    last_len = len;
    if(len < sizeof last_text){
        memcpy(last_text, text, len);
        last_text[len] = 0;
    }
    return answer ? strdup(answer) : NULL;
}

static void reset(const char *a)
{
    calls = 0;
    last_len = 0;
    last_text[0] = 0;
    answer = a;
}

/* Write @s to the terminal in pieces of @step bytes, a pump after each. */
static void feed_pieces(struct pty_h *h, const char *s, size_t n, size_t step)
{
    size_t off;
    int k;

    for(off = 0; off < n; off += step){
        size_t part = n - off < step ? n - off : step;

        CHECK(write(h->master, s + off, part) == (ssize_t)part);
        for(k = 0; k < 4; k++) CHECK(fytim_pump(h->ft) == FYTIM_OK);
    }
}

static void paste(struct pty_h *h, const char *text, size_t step)
{
    char *buf = malloc(strlen(text) + 16);
    size_t n;

    n = (size_t)sprintf(buf, "\x1b[200~%s\x1b[201~", text);
    feed_pieces(h, buf, n, step);
    free(buf);
}

static void test_no_filter_leaves_the_paste(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_plain", false)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    paste(&h, "hello world", 256);
    CHECK(!strcmp(fytim_input(h.ft), "hello world"));
    h_close(&h);
}

static void test_filter_replaces(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_replace", false)) return;
    reset("[image 1]");
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    paste(&h, "/tmp/a\\ b.png", 256);
    CHECK(calls == 1);
    CHECK(last_len == strlen("/tmp/a\\ b.png") && !strcmp(last_text, "/tmp/a\\ b.png"));
    CHECK(!strcmp(fytim_input(h.ft), "[image 1]"));
    h_close(&h);
}

static void test_filter_keeps_the_paste(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_keep", false)) return;
    reset(NULL);
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    paste(&h, "just words", 256);
    CHECK(calls == 1 && !strcmp(fytim_input(h.ft), "just words"));
    h_close(&h);
}

/* The reads are 256 bytes: a long paste is one call, not one for each. */
static void test_paste_arrives_whole(void)
{
    struct pty_h h;
    char text[1001];

    if(!h_open(&h, "paste_whole", false)) return;
    reset(NULL);
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    memset(text, 'x', 1000);
    text[1000] = 0;
    paste(&h, text, 100);
    CHECK(calls == 1 && last_len == 1000);
    CHECK(strlen(fytim_input(h.ft)) == 1000);
    h_close(&h);
}

static void test_empty_paste_is_seen(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_empty", false)) return;
    reset("[image 1]");
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    paste(&h, "", 256);
    CHECK(calls == 1 && last_len == 0);
    CHECK(!strcmp(fytim_input(h.ft), "[image 1]"));
    h_close(&h);
}

static void test_empty_answer_drops(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_drop", false)) return;
    reset("");
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    paste(&h, "gone", 256);
    CHECK(calls == 1 && !strcmp(fytim_input(h.ft), ""));
    h_close(&h);
}

static void test_replacement_goes_at_the_cursor(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_cursor", false)) return;
    reset("[image 1]");
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    feed_pieces(&h, "see ", 4, 4);
    paste(&h, "/x.png", 256);
    feed_pieces(&h, " now", 4, 4);
    CHECK(!strcmp(fytim_input(h.ft), "see [image 1] now"));
    h_close(&h);
}

/* More than the library holds is not filtered, and still reaches the input. */
static void test_long_paste_is_not_filtered(void)
{
    struct pty_h h;
    static char text[9001];

    if(!h_open(&h, "paste_long", false)) return;
    reset("[image 1]");
    fytim_set_paste_filter(h.ft, filter, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    memset(text, 'y', 9000);
    paste(&h, text, 300);
    CHECK(calls == 0);
    CHECK(strchr(fytim_input(h.ft), 'y') != NULL);
    CHECK(strstr(fytim_input(h.ft), "[image") == NULL);
    h_close(&h);
}

static void test_filter_can_be_removed(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_off", false)) return;
    reset("[image 1]");
    fytim_set_paste_filter(h.ft, filter, NULL);
    fytim_set_paste_filter(h.ft, NULL, NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    paste(&h, "text", 256);
    CHECK(calls == 0 && !strcmp(fytim_input(h.ft), "text"));
    h_close(&h);
}

static void test_insert_at_the_cursor(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_insert", false)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    feed_pieces(&h, "ab cd", 5, 5);
    CHECK(fytim_input_insert(h.ft, "[image 1] ") == FYTIM_OK);
    CHECK(!strcmp(fytim_input(h.ft), "ab cd[image 1] "));
    /* the cursor is after it: the next key follows the text */
    feed_pieces(&h, "X", 1, 1);
    CHECK(!strcmp(fytim_input(h.ft), "ab cd[image 1] X"));
    CHECK(fytim_input_insert(h.ft, "") == FYTIM_ERR_INVALID);
    CHECK(fytim_input_insert(h.ft, NULL) == FYTIM_ERR_INVALID);
    h_close(&h);
}

static void test_insert_that_does_not_fit(void)
{
    struct pty_h h;
    static char big[1 << 19];

    if(!h_open(&h, "paste_insert_big", false)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    feed_pieces(&h, "keep", 4, 4);
    memset(big, 'z', sizeof big - 1);
    CHECK(fytim_input_insert(h.ft, big) == FYTIM_ERR_NOMEM);
    CHECK(!strcmp(fytim_input(h.ft), "keep"));
    h_close(&h);
}

/* A line of many kilobytes, as an editor gives it back, is kept whole. */
static void test_long_text_is_kept(void)
{
    struct pty_h h;
    static char text[100001];
    size_t i;

    if(!h_open(&h, "paste_set_long", false)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    for(i = 0; i < sizeof text - 1; i++) text[i] = i % 80 == 79 ? '\n' : 'a' + i % 26;
    CHECK(fytim_set_input(h.ft, text) == FYTIM_OK);
    CHECK(strlen(fytim_input(h.ft)) == sizeof text - 1);
    CHECK(!strcmp(fytim_input(h.ft), text));
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    CHECK(!strcmp(fytim_input(h.ft), text));
    h_close(&h);
}

/* A paste of many kilobytes reaches the input whole. */
static void test_long_paste_reaches_the_input_whole(void)
{
    struct pty_h h;
    static char text[30001];
    size_t i;

    if(!h_open(&h, "paste_long_whole", false)) return;
    fytim_set_paste_filter(h.ft, filter, NULL);
    reset(NULL);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    for(i = 0; i < sizeof text - 1; i++) text[i] = i % 64 == 63 ? '\n' : 'a' + i % 26;
    paste(&h, text, 300);
    CHECK(strlen(fytim_input(h.ft)) == sizeof text - 1);
    CHECK(!strcmp(fytim_input(h.ft), text));
    h_close(&h);
}

/* A terminal pastes as plain keys unless mode 2004 is on. */
static void test_mode_is_enabled_and_restored(void)
{
    struct pty_h h;

    if(!h_open(&h, "paste_mode", false)) return;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    fytim_destroy(h.ft);
    h.ft = NULL;
    drain_stop(&h);
    CHECK(strstr(h.log, "\x1b[?2004h") != NULL);
    CHECK(strstr(h.log, "\x1b[?2004l") != NULL);
    close(h.master);
    close(h.slave);
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    { "mode_is_enabled_and_restored", test_mode_is_enabled_and_restored },
    { "insert_at_the_cursor", test_insert_at_the_cursor },
    { "insert_that_does_not_fit", test_insert_that_does_not_fit },
    { "no_filter_leaves_the_paste", test_no_filter_leaves_the_paste },
    { "filter_replaces", test_filter_replaces },
    { "filter_keeps_the_paste", test_filter_keeps_the_paste },
    { "paste_arrives_whole", test_paste_arrives_whole },
    { "empty_paste_is_seen", test_empty_paste_is_seen },
    { "empty_answer_drops", test_empty_answer_drops },
    { "replacement_goes_at_the_cursor", test_replacement_goes_at_the_cursor },
    { "long_paste_is_not_filtered", test_long_paste_is_not_filtered },
    { "filter_can_be_removed", test_filter_can_be_removed },
    { "long_text_is_kept", test_long_text_is_kept },
    { "long_paste_reaches_the_input_whole", test_long_paste_reaches_the_input_whole },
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
