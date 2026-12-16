/*
 * test_fytim_surface_keys.c - keys handed to a surface.
 *
 * A surface holding the keys turns what the user types back into the bytes a
 * terminal would send, so the host can write them to the program it drives.
 * These cases pin the encoding and, as much, that the prompt stops seeing the
 * keys while a surface holds them.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "libfytimui.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if(!(cond)) {                                                       \
            ++failures;                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                   \
    } while(0)

struct harness {
    struct fytim *ft;
    int in[2];
    int out[2];
};

static int h_open_cfg(struct harness *h, bool intr_signal)
{
    struct fytim_cfg cfg;
    memset(h, 0, sizeof *h);
    if(pipe(h->in) != 0) return 0;
    if(pipe(h->out) != 0){ close(h->in[0]); close(h->in[1]); return 0; }
    fcntl(h->out[0], F_SETFL, O_NONBLOCK);
    fytim_cfg_default(&cfg);
    cfg.input_fd  = h->in[0];
    cfg.output_fd = h->out[1];
    cfg.intr_signal = intr_signal;
    h->ft = fytim_create(&cfg);
    return h->ft != NULL;
}

static int h_open(struct harness *h)
{
    return h_open_cfg(h, false);
}

static void h_close(struct harness *h)
{
    fytim_destroy(h->ft);
    close(h->in[0]); close(h->in[1]);
    close(h->out[0]); close(h->out[1]);
}

static void h_keys(struct harness *h, const char *bytes, size_t len)
{
    CHECK(write(h->in[1], bytes, len) == (ssize_t)len);
}

static void h_drain(struct harness *h)
{
    char buf[65536];
    while(read(h->out[0], buf, sizeof buf) > 0)
        ;
}

/*
 * Type @in, pump, and collect every byte the surface was given. Returns the
 * length; @out is NUL terminated for the printable cases.
 */
static size_t type(struct harness *h, struct fytim_surface *s,
                   const char *in, size_t in_len, char *out, size_t cap)
{
    struct fytim_event ev;
    size_t n = 0;
    h_keys(h, in, in_len);
    CHECK(fytim_pump(h->ft) == FYTIM_OK);
    h_drain(h);
    while(fytim_next_event(h->ft, &ev)){
        if(ev.type != FYTIM_EVENT_SURFACE_KEYS) continue;
        CHECK(ev.surface == s);
        if(n + ev.text_len < cap){
            memcpy(out + n, ev.text, ev.text_len);
            n += ev.text_len;
        }
    }
    out[n] = '\0';
    return n;
}

static void test_typed_text_reaches_the_surface(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_surface_has_keys(s));
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(type(&h, s, "abc", 3, got, sizeof got) == 3);
    CHECK(strcmp(got, "abc") == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/* Enter is a carriage return, which is what a terminal sends. */
static void test_enter_is_a_return(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(type(&h, s, "\r", 1, got, sizeof got) == 1);
    CHECK(got[0] == '\r');
    fytim_surface_close(s);
    h_close(&h);
}

/* A control chord is its control byte: ^C is 0x03, and it is NOT an
 * interrupt while the surface holds the keys. */
static void test_control_chord_is_a_control_byte(void)
{
    struct fytim_event ev;
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    int interrupts = 0;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    h_keys(&h, "\x03", 1);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    got[0] = '\0';
    while(fytim_next_event(h.ft, &ev)){
        if(ev.type == FYTIM_EVENT_INTERRUPT) interrupts++;
        if(ev.type == FYTIM_EVENT_SURFACE_KEYS && ev.text_len == 1)
            got[0] = ev.text[0];
    }
    CHECK(got[0] == '\x03');
    CHECK(interrupts == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/* Shift-Tab is CSI Z, as a terminal sends it, whether the terminal reported
 * it with the legacy sequence or with the keyboard protocol. */
static void test_shift_tab_is_csi_z(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(type(&h, s, "\x1b[Z", 3, got, sizeof got) == 3);
    CHECK(strcmp(got, "\x1b[Z") == 0);
    CHECK(type(&h, s, "\x1b[9;2u", 6, got, sizeof got) == 3);
    CHECK(strcmp(got, "\x1b[Z") == 0);
    CHECK(type(&h, s, "\t", 1, got, sizeof got) == 1);
    CHECK(got[0] == '\t');
    fytim_surface_close(s);
    h_close(&h);
}

static volatile sig_atomic_t sigints;

static void count_sigint(int signo)
{
    (void)signo;
    sigints++;
}

/* Run @bytes through a library that was asked for ^C as SIGINT, or not, and
 * count the signals and the interrupt events. */
static void intr_run(bool intr_signal, const char *bytes, int *signals,
                     int *events)
{
    struct sigaction sa, old;
    struct fytim_event ev;
    struct harness h;

    *signals = *events = 0;
    if(!h_open_cfg(&h, intr_signal)){ CHECK(0); return; }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = count_sigint;
    sigemptyset(&sa.sa_mask);
    CHECK(sigaction(SIGINT, &sa, &old) == 0);
    sigints = 0;
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    h_keys(&h, bytes, strlen(bytes));
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    while(fytim_next_event(h.ft, &ev))
        if(ev.type == FYTIM_EVENT_INTERRUPT) (*events)++;
    *signals = sigints;
    CHECK(sigaction(SIGINT, &old, NULL) == 0);
    h_close(&h);
}

/* The keyboard protocol reports ^C as a key, so the terminal sends no SIGINT.
 * A host that asked for the signal gets it from the key report, and no
 * interrupt event: that is left to Escape. */
static void test_ctrl_c_key_report_is_sigint(void)
{
    int signals, events;

    intr_run(true, "\x1b[99;5u", &signals, &events);
    CHECK(signals == 1);
    CHECK(events == 0);
    intr_run(true, "\x1b[27u", &signals, &events);
    CHECK(signals == 0);
    CHECK(events == 1);
}

/* Without the request ^C stays an interrupt event, as the host reads it. */
static void test_ctrl_c_key_report_is_an_event(void)
{
    int signals, events;

    intr_run(false, "\x1b[99;5u", &signals, &events);
    CHECK(signals == 0);
    CHECK(events == 1);
}

/* Every control byte reaches the program, not only the letters: ^\ (0x1c) is
 * a key a host reserves for itself, and it must arrive. */
static void test_every_control_byte_arrives(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(type(&h, s, "\x1c", 1, got, sizeof got) == 1);
    CHECK(got[0] == '\x1c');
    CHECK(type(&h, s, "\x01", 1, got, sizeof got) == 1);
    CHECK(got[0] == '\x01');
    fytim_surface_close(s);
    h_close(&h);
}

/* An arrow key is the sequence a terminal sends for it. */
static void test_arrow_is_a_csi_sequence(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    size_t n;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    n = type(&h, s, "\x1b[A", 3, got, sizeof got);
    CHECK(n == 3);
    CHECK(memcmp(got, "\x1b[A", 3) == 0);
    n = type(&h, s, "\x1b[C", 3, got, sizeof got);
    CHECK(n == 3);
    CHECK(memcmp(got, "\x1b[C", 3) == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/* Backspace, tab and delete keep the codes a terminal uses. */
static void test_editing_keys_keep_their_codes(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(type(&h, s, "\x7f", 1, got, sizeof got) == 1);
    CHECK(got[0] == '\x7f');
    CHECK(type(&h, s, "\t", 1, got, sizeof got) == 1);
    CHECK(got[0] == '\t');
    CHECK(type(&h, s, "\x1b[3~", 4, got, sizeof got) == 4);
    CHECK(memcmp(got, "\x1b[3~", 4) == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/*
 * Keys arrive in the order they were typed, even when they land in one frame.
 * A host reserves a key for itself and reads the key after it: with the order
 * reversed, the reserved key is consumed by the program instead.
 */
static void test_keys_keep_their_order(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);

    /* A control byte followed by a letter, in one write. */
    CHECK(type(&h, s, "\x1cq", 2, got, sizeof got) == 2);
    CHECK(got[0] == '\x1c');
    CHECK(got[1] == 'q');

    /* Text, then a named key. */
    CHECK(type(&h, s, "ab\r", 3, got, sizeof got) == 3);
    CHECK(memcmp(got, "ab\r", 3) == 0);

    /* A named key, then text. */
    CHECK(type(&h, s, "\rzy", 3, got, sizeof got) == 3);
    CHECK(memcmp(got, "\rzy", 3) == 0);

    fytim_surface_close(s);
    h_close(&h);
}

/* Two presses of one key in a frame are two presses, not one. */
static void test_repeated_keys_all_arrive(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(type(&h, s, "\x1b[A\x1b[A", 6, got, sizeof got) == 6);
    CHECK(memcmp(got, "\x1b[A\x1b[A", 6) == 0);
    /* Two different keys keep both, and their order. */
    CHECK(type(&h, s, "\x1b[A\x1b[B", 6, got, sizeof got) == 6);
    CHECK(memcmp(got, "\x1b[A\x1b[B", 6) == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/* Text typed while a surface holds the keys must not land in the prompt. */
static void test_prompt_does_not_see_the_keys(void)
{
    struct harness h;
    struct fytim_surface *s;
    char got[64];
    const char *input;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    (void)type(&h, s, "hello", 5, got, sizeof got);
    input = fytim_input(h.ft);
    CHECK(input != NULL);
    CHECK(input[0] == '\0');
    fytim_surface_close(s);
    h_close(&h);
}

/* Giving the keys back restores the prompt. */
static void test_keys_return_to_the_prompt(void)
{
    struct harness h;
    struct fytim_surface *s;
    const char *input;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(fytim_surface_set_keys(s, false) == FYTIM_OK);
    CHECK(!fytim_surface_has_keys(s));
    h_keys(&h, "hi", 2);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    input = fytim_input(h.ft);
    CHECK(input != NULL);
    CHECK(strcmp(input, "hi") == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/* Closing a surface that holds the keys gives them back. */
static void test_close_returns_the_keys(void)
{
    struct harness h;
    struct fytim_surface *s;
    const char *input;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    fytim_surface_close(s);
    h_keys(&h, "ok", 2);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    input = fytim_input(h.ft);
    CHECK(input != NULL);
    CHECK(strcmp(input, "ok") == 0);
    h_close(&h);
}

/* One surface at a time: taking the keys takes them from the other. */
static void test_only_one_surface_holds_the_keys(void)
{
    struct harness h;
    struct fytim_surface *a, *b;
    char got[64];
    if(!h_open(&h)){ CHECK(0); return; }
    a = fytim_surface_open(h.ft, 1, 8);
    b = fytim_surface_open(h.ft, 1, 8);
    CHECK(fytim_surface_set_keys(a, true) == FYTIM_OK);
    CHECK(fytim_surface_set_keys(b, true) == FYTIM_OK);
    CHECK(!fytim_surface_has_keys(a));
    CHECK(fytim_surface_has_keys(b));
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    /* type() checks the surface on every event it sees. */
    CHECK(type(&h, b, "z", 1, got, sizeof got) == 1);
    fytim_surface_close(a);
    fytim_surface_close(b);
    h_close(&h);
}

/* A surface holding the keys is still drawn: taking the keys must not take
 * the frame with them. */
static void test_content_paints_while_holding_keys(void)
{
    struct fytim_cell cells[8];
    struct harness h;
    struct fytim_surface *s;
    char buf[16384];
    size_t n = 0;
    ssize_t r;
    int i;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 3, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    memset(cells, 0, sizeof cells);
    for(i = 0; i < 8; i++){
        cells[i].chars[0] = 'K';
        cells[i].fg = FYTIM_COLOR_DEFAULT;
        cells[i].bg = FYTIM_COLOR_DEFAULT;
        cells[i].width = 1;
    }
    CHECK(fytim_surface_put_row(s, 0, cells, 8) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    while(n < sizeof buf - 1 &&
          (r = read(h.out[0], buf + n, sizeof buf - 1 - n)) > 0)
        n += (size_t)r;
    buf[n] = '\0';
    CHECK(n > 0);
    CHECK(memmem(buf, n, "KKKKKKKK", 8) != NULL);
    fytim_surface_close(s);
    h_close(&h);
}

/*
 * One chunk is one frame of input, so the key a host keeps for itself arrives
 * with what was typed after it. That tail belongs to the prompt once the host
 * releases the keys, and the host gives it back rather than drop it.
 */
static void test_returned_tail_reaches_the_prompt(void)
{
    struct fytim_event ev;
    struct harness h;
    struct fytim_surface *s;
    const char *line = NULL;
    char chunk[64];
    size_t n = 0;
    size_t i;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);

    /* ^] is this host's key: everything after it was typed at the prompt. */
    h_keys(&h, "x\x1d" "abc\r", 6);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    while(fytim_next_event(h.ft, &ev)){
        if(ev.type != FYTIM_EVENT_SURFACE_KEYS) continue;
        if(n + ev.text_len <= sizeof chunk){
            memcpy(chunk + n, ev.text, ev.text_len);
            n += ev.text_len;
        }
    }
    CHECK(n == 6);
    for(i = 0; i < n; i++)
        if(chunk[i] == '\x1d') break;
    CHECK(i < n);
    CHECK(fytim_surface_set_keys(s, false) == FYTIM_OK);
    CHECK(fytim_keys_return(h.ft, chunk + i + 1, n - i - 1) == FYTIM_OK);

    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    while(fytim_next_event(h.ft, &ev))
        if(ev.type == FYTIM_EVENT_LINE) line = ev.text;
    CHECK(line != NULL);
    CHECK(line && strcmp(line, "abc") == 0);
    fytim_surface_close(s);
    h_close(&h);
}

/* The tail can belong to another surface: the host moved the keys on. */
static void test_returned_tail_reaches_a_surface(void)
{
    struct harness h;
    struct fytim_surface *a, *b;
    char got[64];
    struct fytim_event ev;
    size_t n = 0;
    if(!h_open(&h)){ CHECK(0); return; }
    a = fytim_surface_open(h.ft, 2, 8);
    b = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(a, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    CHECK(fytim_surface_set_keys(b, true) == FYTIM_OK);
    CHECK(fytim_keys_return(h.ft, "hi", 2) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    got[0] = '\0';
    while(fytim_next_event(h.ft, &ev)){
        if(ev.type != FYTIM_EVENT_SURFACE_KEYS) continue;
        CHECK(ev.surface == b);
        if(n + ev.text_len < sizeof got){
            memcpy(got + n, ev.text, ev.text_len);
            n += ev.text_len;
        }
    }
    got[n] = '\0';
    CHECK(strcmp(got, "hi") == 0);
    fytim_surface_close(a);
    fytim_surface_close(b);
    h_close(&h);
}

/* A paste filter that leaves every paste as it is, as a host's filter does
 * for text: it makes the parser hold a paste to give it on whole. */
static char *keep_paste(void *user, const char *ptr, size_t len)
{
    (void)user; (void)ptr; (void)len;
    return NULL;
}

/* Text of @len bytes over many lines, with a character of two bytes. */
static char *paste_text(size_t len)
{
    static const char line[] = "pasted line \xc3\xa9 of the text 0123456789\n";
    char *text = malloc(len + 1);
    size_t i;
    if(!text) return NULL;
    for(i = 0; i < len; i++) text[i] = line[i % (sizeof line - 1)];
    text[len] = '\0';
    return text;
}

/*
 * What a host that wraps pastes makes of the chunks: the bytes of the pastes
 * in @paste, the keys outside them in @keys, and the count of pastes and of
 * parts out of order.
 */
struct paste_log {
    char  *paste;
    size_t paste_len, paste_cap;
    char   keys[64];
    size_t keys_len;
    bool   open;
    int    pastes;
    int    bad;
};

static void paste_log_add(struct paste_log *pl, const struct fytim_event *ev)
{
    bool first = ev->paste == FYTIM_PASTE_WHOLE ||
                 ev->paste == FYTIM_PASTE_FIRST;
    bool last = ev->paste == FYTIM_PASTE_WHOLE ||
                ev->paste == FYTIM_PASTE_LAST;

    if(ev->paste == FYTIM_PASTE_NONE){
        if(pl->open) pl->bad++;
        if(pl->keys_len + ev->text_len < sizeof pl->keys){
            memcpy(pl->keys + pl->keys_len, ev->text, ev->text_len);
            pl->keys_len += ev->text_len;
        }
        return;
    }
    if(first == pl->open) pl->bad++;
    if(first) pl->pastes++;
    if(pl->paste_len + ev->text_len <= pl->paste_cap){
        memcpy(pl->paste + pl->paste_len, ev->text, ev->text_len);
        pl->paste_len += ev->text_len;
    }
    pl->open = !last;
}

/*
 * Write @len bytes of input in pieces that a pipe takes, pump between them,
 * and collect what the surface @s was given in @out (@cap bytes), and in @pl
 * when it is not NULL. A frame reads a few hundred bytes, so pump on after the
 * input until @want bytes came, or until twice the frames that read @len
 * bytes at 128 a frame have run. Returns the bytes collected.
 */
static size_t type_long(struct harness *h, struct fytim_surface *s,
                        const char *in, size_t len, size_t want,
                        char *out, size_t cap, struct paste_log *pl)
{
    struct fytim_event ev;
    size_t sent = 0, n = 0, piece;
    int idle = 0;
    while(sent < len || (n < want && idle < (int)(len / 64) + 64)){
        if(sent < len){
            piece = len - sent < 1024 ? len - sent : 1024;
            h_keys(h, in + sent, piece);
            sent += piece;
        } else {
            idle++;
        }
        CHECK(fytim_pump(h->ft) == FYTIM_OK);
        h_drain(h);
        while(fytim_next_event(h->ft, &ev)){
            if(ev.type != FYTIM_EVENT_SURFACE_KEYS) continue;
            CHECK(ev.surface == s);
            if(pl) paste_log_add(pl, &ev);
            if(n + ev.text_len <= cap){
                memcpy(out + n, ev.text, ev.text_len);
                n += ev.text_len;
            }
        }
    }
    return n;
}

/*
 * Paste @len bytes between "a" and "b" into a surface, with a paste filter
 * when @filter: the surface takes all of it, in order, and the markers of the
 * paste stay out. The parts of the paste make one paste, apart from the keys
 * around it.
 */
static void paste_into_surface(size_t len, bool filter)
{
    struct paste_log pl = { 0 };
    struct harness h;
    struct fytim_surface *s;
    char *text, *in, *got, *want;
    size_t in_len, want_len, n;
    if(!h_open(&h)){ CHECK(0); return; }
    if(filter) fytim_set_paste_filter(h.ft, keep_paste, NULL);
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    text = paste_text(len);
    in = malloc(len + 16);
    want = malloc(len + 2);
    got = malloc(len + 64);
    pl.paste = malloc(len + 1);
    pl.paste_cap = len + 1;
    if(!text || !in || !want || !got || !pl.paste){ CHECK(0); goto out; }
    in_len = (size_t)sprintf(in, "a\x1b[200~");
    memcpy(in + in_len, text, len);
    in_len += len;
    memcpy(in + in_len, "\x1b[201~b", 7);
    in_len += 7;
    want[0] = 'a';
    memcpy(want + 1, text, len);
    want[len + 1] = 'b';
    want_len = len + 2;
    n = type_long(&h, s, in, in_len, want_len, got, len + 64, &pl);
    if(n != want_len)
        printf("  got %zu bytes of %zu\n", n, want_len);
    CHECK(n == want_len);
    CHECK(n == want_len && memcmp(got, want, want_len) == 0);
    CHECK(pl.keys_len == 2 && memcmp(pl.keys, "ab", 2) == 0);
    CHECK(pl.paste_len == len && memcmp(pl.paste, text, len) == 0);
    CHECK(pl.pastes == (len ? 1 : 0));
    CHECK(!pl.open);
    CHECK(pl.bad == 0);
out:
    free(text); free(in); free(want); free(got); free(pl.paste);
    fytim_surface_close(s);
    h_close(&h);
}

/* A paste that the parser holds, a few kilobytes, reaches the surface whole:
 * not only the characters that one frame of the input log can name. */
static void test_regression_held_paste_reaches_a_surface(void)
{
    paste_into_surface(4000, true);
}

/* A paste longer than the parser holds goes on in pieces, and no piece is
 * lost when the hold gives way. */
static void test_regression_long_paste_reaches_a_surface(void)
{
    paste_into_surface(40000, true);
}

/* With no paste filter, a paste is not held, and arrives whole too. */
static void test_unheld_paste_reaches_a_surface(void)
{
    paste_into_surface(20000, false);
}

/* An empty paste gives the surface nothing between the keys around it. */
static void test_empty_paste_gives_nothing(void)
{
    paste_into_surface(0, true);
}

/* A terminator split across two reads ends the paste with an empty last
 * part, after the bytes of the paste went as its first. */
static void test_split_terminator_ends_the_paste(void)
{
    struct fytim_event ev;
    struct harness h;
    struct fytim_surface *s;
    enum fytim_paste_part parts[4];
    int n = 0;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    h_keys(&h, "\x1b[200~abc\x1b[2", 12);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_keys(&h, "01~", 3);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    while(fytim_next_event(h.ft, &ev)){
        if(ev.type != FYTIM_EVENT_SURFACE_KEYS) continue;
        if(n < 4) parts[n] = ev.paste;
        if(n == 0) CHECK(ev.text_len == 3 && memcmp(ev.text, "abc", 3) == 0);
        if(n == 1) CHECK(ev.text_len == 0);
        n++;
    }
    CHECK(n == 2);
    CHECK(n == 2 && parts[0] == FYTIM_PASTE_FIRST);
    CHECK(n == 2 && parts[1] == FYTIM_PASTE_LAST);
    fytim_surface_close(s);
    h_close(&h);
}

/* Typed keys are no paste. */
static void test_typed_keys_are_no_paste(void)
{
    struct fytim_event ev;
    struct harness h;
    struct fytim_surface *s;
    int n = 0;
    if(!h_open(&h)){ CHECK(0); return; }
    s = fytim_surface_open(h.ft, 2, 8);
    CHECK(fytim_surface_set_keys(s, true) == FYTIM_OK);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    h_keys(&h, "abc\r", 4);
    CHECK(fytim_pump(h.ft) == FYTIM_OK);
    h_drain(&h);
    while(fytim_next_event(h.ft, &ev)){
        if(ev.type != FYTIM_EVENT_SURFACE_KEYS) continue;
        CHECK(ev.paste == FYTIM_PASTE_NONE);
        n++;
    }
    CHECK(n == 1);
    fytim_surface_close(s);
    h_close(&h);
}

static void test_null_safety(void)
{
    CHECK(fytim_surface_set_keys(NULL, true) == FYTIM_ERR_INVALID);
    CHECK(!fytim_surface_has_keys(NULL));
    CHECK(fytim_keys_return(NULL, "a", 1) == FYTIM_ERR_INVALID);
}

struct case_ent { const char *name; void (*fn)(void); };
static const struct case_ent cases[] = {
    { "typed_text_reaches_the_surface",  test_typed_text_reaches_the_surface },
    { "enter_is_a_return",               test_enter_is_a_return },
    { "control_chord_is_a_control_byte", test_control_chord_is_a_control_byte },
    { "shift_tab_is_csi_z",              test_shift_tab_is_csi_z },
    { "ctrl_c_key_report_is_sigint",     test_ctrl_c_key_report_is_sigint },
    { "ctrl_c_key_report_is_an_event",   test_ctrl_c_key_report_is_an_event },
    { "every_control_byte_arrives",      test_every_control_byte_arrives },
    { "arrow_is_a_csi_sequence",         test_arrow_is_a_csi_sequence },
    { "editing_keys_keep_their_codes",   test_editing_keys_keep_their_codes },
    { "keys_keep_their_order",           test_keys_keep_their_order },
    { "repeated_keys_all_arrive",        test_repeated_keys_all_arrive },
    { "prompt_does_not_see_the_keys",    test_prompt_does_not_see_the_keys },
    { "keys_return_to_the_prompt",       test_keys_return_to_the_prompt },
    { "close_returns_the_keys",          test_close_returns_the_keys },
    { "only_one_surface_holds_the_keys", test_only_one_surface_holds_the_keys },
    { "content_paints_while_holding_keys", test_content_paints_while_holding_keys },
    { "returned_tail_reaches_the_prompt", test_returned_tail_reaches_the_prompt },
    { "returned_tail_reaches_a_surface", test_returned_tail_reaches_a_surface },
    { "regression_held_paste_reaches_a_surface",
      test_regression_held_paste_reaches_a_surface },
    { "regression_long_paste_reaches_a_surface",
      test_regression_long_paste_reaches_a_surface },
    { "unheld_paste_reaches_a_surface",  test_unheld_paste_reaches_a_surface },
    { "empty_paste_gives_nothing",       test_empty_paste_gives_nothing },
    { "split_terminator_ends_the_paste",
      test_split_terminator_ends_the_paste },
    { "typed_keys_are_no_paste",         test_typed_keys_are_no_paste },
    { "null_safety",                     test_null_safety },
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
