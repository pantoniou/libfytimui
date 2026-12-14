/*
 * test_fytim_sgr.c - SGR stream -> styled runs.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fytim_sgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if(!(cond)) {                                                       \
            ++failures;                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                   \
    } while(0)

#define MAX_RUNS 16
struct capture {
    char text[MAX_RUNS][256];
    struct fytim_sgr_style style[MAX_RUNS];
    /* The link of each run, copied: the parser reuses its storage. */
    char link[MAX_RUNS][128];
    size_t link_len[MAX_RUNS];      /* 0 for a run outside a link */
    int n;
};

static bool cap_run(void *user, const char *text, size_t len,
                    const struct fytim_sgr_style *style)
{
    struct capture *c = (struct capture *)user;
    if(c->n >= MAX_RUNS) return false;
    if(len >= sizeof c->text[0]) len = sizeof c->text[0] - 1;
    memcpy(c->text[c->n], text, len);
    c->text[c->n][len] = '\0';
    c->style[c->n] = *style;
    c->link[c->n][0] = '\0';
    c->link_len[c->n] = 0;
    if(style->link){
        c->link_len[c->n] = strlen(style->link);
        snprintf(c->link[c->n], sizeof c->link[0], "%s", style->link);
    }
    ++c->n;
    return true;
}

static void feed(struct capture *c, struct fytim_sgr_parser *p, const char *s)
{
    fytim_sgr_feed(p, s, strlen(s), cap_run, c);
}

/* Plain text with no escapes is one default-styled run. */
static void test_plain_text(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "hello world");
    CHECK(c.n == 1);
    CHECK(strcmp(c.text[0], "hello world") == 0);
    CHECK(c.style[0].attrs == 0);
    CHECK(c.style[0].fg == FYTIM_COLOR_DEFAULT);
    CHECK(!p.disallowed_seen);
}

/* Escapes must not leak into the text, and must change the style of what
 * follows them. */
static void test_bold_run(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "a\x1b[1mb\x1b[0mc");
    CHECK(c.n == 3);
    CHECK(strcmp(c.text[0], "a") == 0 && c.style[0].attrs == 0);
    CHECK(strcmp(c.text[1], "b") == 0 && (c.style[1].attrs & FYTIM_ATTR_BOLD));
    CHECK(strcmp(c.text[2], "c") == 0 && c.style[2].attrs == 0);
}

/* Multiple parameters in one sequence all apply. */
static void test_combined_params(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b[1;3;4mx");
    CHECK(c.n == 1);
    CHECK((c.style[0].attrs & FYTIM_ATTR_BOLD));
    CHECK((c.style[0].attrs & FYTIM_ATTR_ITALIC));
    CHECK((c.style[0].attrs & FYTIM_ATTR_UNDERLINE));
}

static void test_truecolor(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b[38;2;18;52;86mx");
    CHECK(c.n == 1);
    CHECK(c.style[0].fg == 0x123456u);
}

static void test_indexed_color(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b[38;5;42mx");
    CHECK(c.n == 1);
    CHECK(c.style[0].fg == (FYTIM_COLOR_INDEXED | 42u));
}

/* State persists across feeds: a style set in one chunk still applies to the
 * next, since a pane is appended to incrementally. */
static void test_style_persists_across_feeds(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b[1ma");
    feed(&c, &p, "b");
    CHECK(c.n == 2);
    CHECK((c.style[1].attrs & FYTIM_ATTR_BOLD));
}

/* Negative: an escape sequence split across feeds must not emit its bytes as
 * text, and must still take effect once completed. */
static void test_escape_split_across_feeds(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    int i;
    fytim_sgr_init(&p);
    feed(&c, &p, "a\x1b");
    feed(&c, &p, "[1");
    feed(&c, &p, "mb");
    for(i = 0; i < c.n; ++i)
        CHECK(strchr(c.text[i], '\x1b') == NULL && strchr(c.text[i], '[') == NULL);
    CHECK(c.n == 2);
    CHECK(strcmp(c.text[0], "a") == 0);
    CHECK(strcmp(c.text[1], "b") == 0 && (c.style[1].attrs & FYTIM_ATTR_BOLD));
}

/* Negative: cursor/erase/screen-mode controls are not styling. They must be
 * swallowed rather than rendered, and flagged so the caller can reject the
 * content outright. */
static void test_disallowed_sequences_flagged(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "a\x1b[2Jb\x1b[10;5Hc");
    CHECK(p.disallowed_seen);
    CHECK(c.n == 3);
    CHECK(strcmp(c.text[0], "a") == 0);
    CHECK(strcmp(c.text[1], "b") == 0);
    CHECK(strcmp(c.text[2], "c") == 0);
}

/* OSC 8 hyperlinks are the ONE non-SGR escape that passes: they carry no
 * cursor/erase semantics, and committed lines keep their links clickable
 * in native scrollback (libfymd4c emits them for markdown links). The
 * link bytes are swallowed, never rendered as text. */
static void test_osc8_hyperlink_allowed(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    int i;
    fytim_sgr_init(&p);
    feed(&c, &p, "a\x1b]8;;http://x.y\x1b\\link\x1b]8;;\x1b\\b");
    CHECK(!p.disallowed_seen);
    for(i = 0; i < c.n; ++i)
        CHECK(strstr(c.text[i], "http") == NULL);
    CHECK(c.n == 3);
    CHECK(strcmp(c.text[0], "a") == 0);
    CHECK(strcmp(c.text[1], "link") == 0);
    CHECK(strcmp(c.text[2], "b") == 0);

    /* BEL-terminated form too */
    feed(&c, &p, "\x1b]8;;http://z\x07t\x1b]8;;\x07");
    CHECK(!p.disallowed_seen);

    /* split across feeds */
    feed(&c, &p, "\x1b]8;;ht");
    feed(&c, &p, "tp://q\x1b");
    feed(&c, &p, "\\ok");
    CHECK(!p.disallowed_seen);
    CHECK(strcmp(c.text[c.n - 1], "ok") == 0);
}

/* A hyperlink URL is unbounded: the parser must not require the sequence to fit
 * a carry buffer. A real OAuth authorization URL is ~470 bytes, well past both
 * pending[64] and the 256-byte feed chunk, and rejecting it made libfytimui drop
 * the whole row - a login link vanished from the transcript. */
static void test_osc8_long_url_allowed(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    static const char open_seq[] = "\x1b]8;;https://auth.example.com/oauth/authorize?";
    static const char close_seq[] = "\x1b\\sign in\x1b]8;;\x1b\\";
    char big[900];
    size_t n = 0, i;

    fytim_sgr_init(&p);
    memcpy(big, open_seq, sizeof open_seq - 1);
    n = sizeof open_seq - 1;
    for(i = 0; i < 700; ++i) big[n++] = 'a' + (char)(i % 26);
    memcpy(big + n, close_seq, sizeof close_seq - 1);
    n += sizeof close_seq - 1;
    fytim_sgr_feed(&p, big, n, cap_run, &c);
    CHECK(!p.disallowed_seen);
    /* the label is text; not one byte of the URL is */
    CHECK(c.n == 1);
    CHECK(strcmp(c.text[0], "sign in") == 0);

    /* and the state survives a split anywhere inside that payload */
    fytim_sgr_init(&p);
    c.n = 0;
    fytim_sgr_feed(&p, big, 300, cap_run, &c);
    fytim_sgr_feed(&p, big + 300, n - 300, cap_run, &c);
    CHECK(!p.disallowed_seen);
    CHECK(c.n == 1);
    CHECK(strcmp(c.text[0], "sign in") == 0);
}

/* A parser that keeps links gives each run the URI of its link. */
static void test_osc8_link_kept(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;

    fytim_sgr_init(&p);
    p.keep_links = true;
    feed(&c, &p, "a\x1b]8;;https://x.y/1\x1b\\b\x1b]8;id=7;https://x.y/2\a"
                 "c\x1b]8;;\x1b\\d");
    CHECK(!p.disallowed_seen);
    CHECK(c.n == 4);
    CHECK(c.link_len[0] == 0);
    CHECK(strcmp(c.link[1], "https://x.y/1") == 0);
    CHECK(strcmp(c.link[2], "https://x.y/2") == 0);
    CHECK(c.link_len[3] == 0);
    fytim_sgr_fini(&p);
}

/* The link survives a payload split at any byte, and an SGR reset: a link is
 * not a style attribute. */
static void test_osc8_link_split_and_reset(void)
{
    static const char s[] = "\x1b]8;;https://q.r/s\x1b\\x\x1b[0my\x1b]8;;\x1b\\z";
    struct capture c = {0};
    struct fytim_sgr_parser p;
    size_t i;

    fytim_sgr_init(&p);
    p.keep_links = true;
    for(i = 0; i < sizeof s - 1; i++)
        fytim_sgr_feed(&p, s + i, 1, cap_run, &c);
    CHECK(!p.disallowed_seen);
    CHECK(c.n == 3);
    CHECK(strcmp(c.text[0], "x") == 0 &&
          strcmp(c.link[0], "https://q.r/s") == 0);
    CHECK(strcmp(c.text[1], "y") == 0 &&
          strcmp(c.link[1], "https://q.r/s") == 0);
    CHECK(strcmp(c.text[2], "z") == 0 && c.link_len[2] == 0);
    fytim_sgr_fini(&p);
}

/* A long URI is kept whole; one past the bound leaves its text unlinked
 * rather than linked to a cut URI. */
static void test_osc8_link_long(void)
{
    static const size_t lens[] = { 4000, FYTIM_SGR_LINK_MAX + 1 };
    struct capture c = {0};
    struct fytim_sgr_parser p;
    size_t n, len, k;
    char *s;

    for(k = 0; k < sizeof lens / sizeof lens[0]; k++){
        len = lens[k];
        s = malloc(len + 32);
        CHECK(s != NULL);
        if(!s) return;
        memcpy(s, "\x1b]8;;", 5);
        memset(s + 5, 'u', len);
        memcpy(s + 5 + len, "\x1b\\t", 3);
        n = 5 + len + 3;
        fytim_sgr_init(&p);
        p.keep_links = true;
        c.n = 0;
        fytim_sgr_feed(&p, s, n, cap_run, &c);
        CHECK(!p.disallowed_seen);
        CHECK(c.n == 1 && strcmp(c.text[0], "t") == 0);
        if(len <= FYTIM_SGR_LINK_MAX)
            CHECK(c.link_len[0] == len);
        else
            CHECK(c.link_len[0] == 0);
        fytim_sgr_fini(&p);
        free(s);
    }
}

/* A malformed link payload links nothing, and a parser that did not ask for
 * links allocates nothing. */
static void test_osc8_link_malformed_and_opt_in(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;

    fytim_sgr_init(&p);
    p.keep_links = true;
    feed(&c, &p, "\x1b]8;https://no.params\a" "a");
    CHECK(c.n == 1 && c.link_len[0] == 0);
    fytim_sgr_fini(&p);

    fytim_sgr_init(&p);
    c.n = 0;
    feed(&c, &p, "\x1b]8;;https://x.y\x1b\\a");
    CHECK(c.n == 1 && c.link_len[0] == 0);
    CHECK(p.osc_buf == NULL && p.link == NULL);
}

/* Every OTHER OSC stays disallowed: titles, clipboard, palette. */
static void test_other_osc_still_disallowed(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "a\x1b]0;title\x07z");
    CHECK(p.disallowed_seen);
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b]52;c;aGk=\x07");    /* OSC 52 clipboard */
    CHECK(p.disallowed_seen);
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b]88;;x\x07");        /* 8-prefixed but not OSC 8 */
    CHECK(p.disallowed_seen);
}

/* Negative: malformed and truncated input must terminate, not run away. */
static void test_malformed_input_safe(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    feed(&c, &p, "\x1b");            /* bare ESC, never completed */
    feed(&c, &p, "\x1b[");           /* truncated CSI */
    feed(&c, &p, "\x1b[999999999m"); /* absurd parameter */
    feed(&c, &p, "\x1b[;;;m");       /* empty parameters */
    feed(&c, &p, "\x1b[38;2;1mx");   /* truncated truecolor */
    CHECK(!0);                        /* reaching here without hanging is the assertion */
}

/* An over-long escape sequence must not overflow the carry buffer. */
static void test_overlong_escape_safe(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    char big[512];
    size_t i;
    fytim_sgr_init(&p);
    big[0] = '\x1b'; big[1] = '[';
    for(i = 2; i < sizeof big - 1; ++i) big[i] = '1';
    big[sizeof big - 1] = 'm';
    fytim_sgr_feed(&p, big, sizeof big, cap_run, &c);
    CHECK(!0);
}

/* Parse -> emit -> parse must reach the same style: the emitter is what
 * re-opens carried state after a per-row reset. */
static void test_style_emit_roundtrip(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p, q;
    char seq[64];
    size_t n;

    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, "\x1b[1;3;38;5;196;48;2;10;20;30mX", 30, cap_run, &c);
    n = fytim_sgr_style_emit(&p.style, seq, sizeof seq);
    CHECK(n > 0 && n == strlen(seq));
    fytim_sgr_init(&q);
    fytim_sgr_feed(&q, seq, n, cap_run, &c);
    CHECK(q.style.attrs == p.style.attrs);
    CHECK(q.style.fg == p.style.fg);
    CHECK(q.style.bg == p.style.bg);
}

static void test_style_emit_default_and_tiny(void)
{
    struct fytim_sgr_parser p;
    char seq[64];
    fytim_sgr_init(&p);
    /* the default state emits nothing */
    CHECK(fytim_sgr_style_emit(&p.style, seq, sizeof seq) == 0);
    /* a would-truncate cap emits nothing rather than a broken escape */
    p.style.attrs = FYTIM_ATTR_BOLD | FYTIM_ATTR_UNDERLINE;
    CHECK(fytim_sgr_style_emit(&p.style, seq, 4) == 0);
    CHECK(fytim_sgr_style_emit(&p.style, NULL, 0) == 0);
    CHECK(fytim_sgr_style_emit(NULL, seq, sizeof seq) == 0);
    /* and with room it round-trips the attrs */
    CHECK(fytim_sgr_style_emit(&p.style, seq, sizeof seq) > 0);
    CHECK(strcmp(seq, "\x1b[1;4m") == 0);
}

/* Runs must never split a UTF-8 sequence: the internal chunking (256
 * bytes per pass) previously cut a 3-byte box-drawing glyph mid-sequence
 * and the consumer drew the torn bytes as garbage cells. Every delivered
 * run must start on a lead byte and end on a complete codepoint. */
static bool utf8_run(void *user, const char *text, size_t len,
                     const struct fytim_sgr_style *style)
{
    int *bad = user;
    size_t i = 0;
    (void)style;
    if(len && ((unsigned char)text[0] & 0xC0) == 0x80) (*bad)++;
    while(i < len){
        unsigned char c = (unsigned char)text[i];
        size_t need = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2
                    : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if(i + need > len){ (*bad)++; break; }
        i += need;
    }
    return true;
}

static void test_runs_never_split_utf8(void)
{
    struct fytim_sgr_parser p;
    char buf[1024];
    size_t o = 0;
    int i, bad = 0;
    /* a rule row: escapes plus 300 U+2500, crossing several 256-byte
     * chunk boundaries at every possible phase */
    o += (size_t)snprintf(buf + o, sizeof buf - o, "\x1b[2m");
    for(i = 0; i < 300 && o + 3 < sizeof buf; i++){
        memcpy(buf + o, "\xe2\x94\x80", 3);
        o += 3;
    }
    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, buf, o, utf8_run, &bad);
    CHECK(bad == 0);
}

static bool count_run(void *user, const char *text, size_t len,
                      const struct fytim_sgr_style *style)
{
    (void)text; (void)len; (void)style;
    ++*(int *)user;
    return true;
}

/*
 * The cells of a kitty graphics placeholder row are a base and two marks,
 * and the next mark is not told apart from the next cell by its bytes: a run
 * cut between them draws the mark as a cell of its own. A row of one style is
 * one run, however long.
 */
static void test_text_run_is_not_cut(void)
{
    struct fytim_sgr_parser p;
    char buf[1024];
    size_t o = 0;
    int i, runs = 0;

    o += (size_t)snprintf(buf + o, sizeof buf - o, "\x1b[38;2;1;2;3m");
    for(i = 0; i < 40; i++){
        memcpy(buf + o, "\xf4\x8e\xbb\xae\xcc\x85\xcc\x8d", 8);
        o += 8;
    }
    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, buf, o, count_run, &runs);
    CHECK(runs == 1);
}

static void test_null_and_empty_safe(void)
{
    struct capture c = {0};
    struct fytim_sgr_parser p;
    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, NULL, 0, cap_run, &c);
    fytim_sgr_feed(&p, "", 0, cap_run, &c);
    fytim_sgr_feed(&p, "x", 1, NULL, &c);
    CHECK(c.n == 0);
}

/* A comment grey over a diff red is moved until it reads; a colour that reads,
 * a default colour and an ANSI 0-15 are left as they are. */
static void test_legible_fg(void)
{
    uint32_t red = 0x4a1c1c, grey = 0x585f66, out;

    out = fytim_sgr_legible_fg(0x5c4a4a, red, 0);
    CHECK(out != 0x5c4a4a);
    out = fytim_sgr_legible_fg(grey, red, 0);
    CHECK(out != grey);
    CHECK(out > grey);                       /* lighter on a dark ground */
    CHECK(fytim_sgr_legible_fg(0xffffff, red, 0) == 0xffffff);
    CHECK(fytim_sgr_legible_fg(FYTIM_COLOR_DEFAULT, red, 0) ==
          FYTIM_COLOR_DEFAULT);
    CHECK(fytim_sgr_legible_fg(grey, FYTIM_COLOR_DEFAULT, 0) == grey);
    CHECK(fytim_sgr_legible_fg(FYTIM_COLOR_INDEXED | 8, red, 0) ==
          (FYTIM_COLOR_INDEXED | 8));
    CHECK(fytim_sgr_legible_fg(grey, red, FYTIM_ATTR_REVERSE) == grey);
    /* dark text over a light wash gets darker */
    out = fytim_sgr_legible_fg(0xb0b0b0, 0xd0f0d0, 0);
    CHECK(out < 0xb0b0b0);
    /* an indexed colour stays indexed */
    out = fytim_sgr_legible_fg(FYTIM_COLOR_INDEXED | 240,
                               FYTIM_COLOR_INDEXED | 52, 0);
    CHECK(out & FYTIM_COLOR_INDEXED);
}

static void test_legible_setting(void)
{
    uint32_t red = 0x4a1c1c, grey = 0x585f66;

    CHECK(fytim_sgr_legible_min() == FYTIM_LEGIBLE_MIN);
    fytim_sgr_legible_set_min(0);
    CHECK(fytim_sgr_legible_fg(grey, red, 0) == grey);   /* off */
    fytim_sgr_legible_set_min(1.2);
    CHECK(fytim_sgr_legible_fg(grey, red, 0) == grey);   /* a low bar */
    fytim_sgr_legible_set_min(99);
    CHECK(fytim_sgr_legible_min() == 21);
    fytim_sgr_legible_set_min(FYTIM_LEGIBLE_MIN);
    CHECK(fytim_sgr_legible_fg(grey, red, 0) != grey);
}

static void test_legible_filter(void)
{
    struct fytim_sgr_legible l;
    size_t n = 0;
    char *out;
    const char *ok = "\x1b[38;2;255;255;255;48;2;74;28;28mhi\x1b[0m\n";
    const char *bad = "\x1b[48;2;74;28;28m\x1b[38;2;88;95;102m# c\x1b[0m"
                      "\x1b[38;2;88;95;102mafter\n";

    fytim_sgr_legible_init(&l);
    CHECK(fytim_sgr_legible_filter(&l, ok, strlen(ok), &n) == NULL);
    CHECK(fytim_sgr_legible_filter(&l, "plain\n", 6, &n) == NULL);
    out = fytim_sgr_legible_filter(&l, bad, strlen(bad), &n);
    CHECK(out != NULL);
    if(out){
        /* the text and the original escapes survive; a correction follows the
         * grey, and the grey after the reset (no background) is left alone */
        CHECK(strstr(out, "\x1b[38;2;88;95;102m\x1b[38;2;") != NULL);
        CHECK(strstr(out, "# c") != NULL);
        CHECK(strstr(out, "\x1b[38;2;88;95;102mafter") != NULL);
        CHECK(strlen(out) == n);
        free(out);
    }
    /* the background ends and the fg returns to what the text said */
    fytim_sgr_legible_init(&l);
    {
        const char *s2 = "\x1b[48;2;74;28;28m\x1b[38;2;88;95;102mA"
                         "\x1b[49mB";
        out = fytim_sgr_legible_filter(&l, s2, strlen(s2), &n);
    }
    CHECK(out != NULL);
    if(out){
        CHECK(strstr(out, "\x1b[49m\x1b[38;2;88;95;102mB") != NULL);
        free(out);
    }
}

/* A placeholder of the kitty graphics protocol takes its image from its
 * foreground colour: the filter leaves that colour as it is, on a ground it
 * would otherwise move it, and corrects the text that follows as before. */
static void test_legible_placeholder(void)
{
    static const char ph[] = "\xf4\x8e\xbb\xae";
    char bad[128];
    struct fytim_sgr_legible l;
    size_t n = 0;
    char *out;

    CHECK(fytim_sgr_is_placeholder(ph, 4));
    CHECK(!fytim_sgr_is_placeholder(ph, 3));
    CHECK(!fytim_sgr_is_placeholder("a\xf4\x8e\xbb\xae", 5));
    CHECK(!fytim_sgr_is_placeholder("\xf4\x8e\xbb\xaf", 4));

    /* The colour 5c4a4a on 4a1c1c is corrected for text, not for a cell. */
    snprintf(bad, sizeof bad, "\x1b[48;2;74;28;28m\x1b[38;2;92;74;74m%s", ph);
    fytim_sgr_legible_init(&l);
    CHECK(fytim_sgr_legible_filter(&l, bad, strlen(bad), &n) == NULL);
    snprintf(bad, sizeof bad, "\x1b[48;2;74;28;28m\x1b[38;2;92;74;74mtext");
    fytim_sgr_legible_init(&l);
    out = fytim_sgr_legible_filter(&l, bad, strlen(bad), &n);
    CHECK(out != NULL);
    free(out);
}

int main(int argc, char **argv)
{
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "plain_text", test_plain_text },
        { "bold_run", test_bold_run },
        { "combined_params", test_combined_params },
        { "truecolor", test_truecolor },
        { "indexed_color", test_indexed_color },
        { "style_persists_across_feeds", test_style_persists_across_feeds },
        { "escape_split_across_feeds", test_escape_split_across_feeds },
        { "disallowed_sequences_flagged", test_disallowed_sequences_flagged },
        { "osc8_hyperlink_allowed", test_osc8_hyperlink_allowed },
        { "osc8_long_url_allowed", test_osc8_long_url_allowed },
        { "other_osc_still_disallowed", test_other_osc_still_disallowed },
        { "osc8_link_kept", test_osc8_link_kept },
        { "osc8_link_split_and_reset", test_osc8_link_split_and_reset },
        { "osc8_link_long", test_osc8_link_long },
        { "osc8_link_malformed_and_opt_in", test_osc8_link_malformed_and_opt_in },
        { "malformed_input_safe", test_malformed_input_safe },
        { "overlong_escape_safe", test_overlong_escape_safe },
        { "null_and_empty_safe", test_null_and_empty_safe },
        { "runs_never_split_utf8", test_runs_never_split_utf8 },
        { "text_run_is_not_cut", test_text_run_is_not_cut },
        { "style_emit_roundtrip", test_style_emit_roundtrip },
        { "style_emit_default_and_tiny", test_style_emit_default_and_tiny },
        { "legible_fg", test_legible_fg },
        { "legible_setting", test_legible_setting },
        { "legible_filter", test_legible_filter },
        { "legible_placeholder", test_legible_placeholder },
    };
    size_t i, n = sizeof(tests) / sizeof(tests[0]);

    if(argc == 2 && strcmp(argv[1], "--list") == 0){
        for(i = 0; i < n; ++i) printf("%s\n", tests[i].name);
        return 0;
    }
    if(argc == 2){
        for(i = 0; i < n; ++i)
            if(strcmp(argv[1], tests[i].name) == 0){ tests[i].fn(); return failures ? 1 : 0; }
        fprintf(stderr, "no such test: %s\n", argv[1]);
        return 2;
    }
    for(i = 0; i < n; ++i) tests[i].fn();
    printf(failures ? "%d failure(s)\n" : "all %d ok\n", failures ? failures : (int)n);
    return failures ? 1 : 0;
}
