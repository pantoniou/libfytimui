/*
 * fytim_sgr.h - SGR escape stream -> styled text runs (internal).
 *
 * libfymd4c emits Markdown as text carrying SGR styling escapes only; cursor,
 * erase, and screen-mode control belongs to the compositor. This splits such a
 * stream into runs of plain text each carrying a resolved style, so a pane can
 * be converted to cells once and retained rather than re-parsed per frame.
 *
 * Non-SGR CSI sequences are recognised so they can be skipped rather than
 * leaking their bytes into the text, and are reported as disallowed.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FYTIM_SGR_H
#define FYTIM_SGR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The colours and attributes are the public ones: content given as SGR text
 * and content given as cells must mean the same thing by them. */
#include <libfytimui/libfytimui-style.h>

/* The longest OSC 8 URI a parser keeps. A longer link leaves its text
 * unlinked: a cut URI names another resource. */
#define FYTIM_SGR_LINK_MAX (64u * 1024u)

struct fytim_sgr_style {
    uint32_t fg;
    uint32_t bg;
    uint32_t attrs;
    /* The URI of the open OSC 8 link, or NULL. Set only by a parser with
     * keep_links; it names the storage of that parser and is valid until the
     * next feed or fytim_sgr_fini(). */
    const char *link;
};

/* Called for each run of plain text sharing one style. text is not NUL
 * terminated. Return false to stop parsing. */
typedef bool (*fytim_sgr_run_fn)(void *user, const char *text, size_t len,
                                 const struct fytim_sgr_style *style);

struct fytim_sgr_parser {
    struct fytim_sgr_style style;
    /* Set when input contained a non-SGR control sequence (cursor movement,
     * erase, screen mode). Those are not permitted in pane content. */
    bool disallowed_seen;
    /* Carry for an escape sequence split across feeds. */
    char   pending[64];
    size_t pending_len;
    /*
     * An OSC carries a payload of arbitrary length - an OSC 8 hyperlink holds a
     * whole URL - so it cannot be carried in a bounded buffer. Once its
     * introducer has been seen it is tracked as state instead: skip bytes until
     * the terminator arrives, however many feeds that takes.
     */
    bool   in_osc;
    bool   osc_is_link;
    bool   osc_saw_esc;      /* the ESC of a possible ST split across feeds */
    unsigned osc_seen;       /* bytes seen, to classify OSC 8 across a split */
    /*
     * Set by the caller after fytim_sgr_init() to receive OSC 8 links in the
     * style of each run. Such a parser allocates, and its owner must call
     * fytim_sgr_fini(). Without it the parser allocates nothing.
     */
    bool   keep_links;
    bool   osc_overflow;     /* the payload passed FYTIM_SGR_LINK_MAX */
    char  *osc_buf;          /* the OSC 8 payload being read */
    size_t osc_len, osc_cap;
    char  *link;             /* the URI of the open link */
    size_t link_cap;
};

void fytim_sgr_init(struct fytim_sgr_parser *p);
/* Release what a parser with keep_links allocated. Safe on any parser. */
void fytim_sgr_fini(struct fytim_sgr_parser *p);

/* Feed bytes; runs are delivered via cb. Safe across arbitrary chunk
 * boundaries, including an escape sequence split mid-way. */
void fytim_sgr_feed(struct fytim_sgr_parser *p, const char *buf, size_t len,
                    fytim_sgr_run_fn cb, void *user);

/* Write the escape sequence that re-opens `style` from the default state
 * into out (NUL-terminated). Returns the length, 0 when the style IS the
 * default (nothing to re-open) or when cap cannot hold it. 64 bytes always
 * suffice. Used to keep SGR carry-over alive across per-row resets. */
size_t fytim_sgr_style_emit(const struct fytim_sgr_style *style,
                            char *out, size_t cap);

/* The default lowest contrast ratio (WCAG-like, 1 to 21) a foreground keeps
 * against a background that is not the terminal default. */
#define FYTIM_LEGIBLE_MIN 2.5

/* The ratio in force; 0 turns the correction off. It is process-wide, as the
 * terminal is. Values below 0 or above 21 are clamped. */
void fytim_sgr_legible_set_min(double ratio);
double fytim_sgr_legible_min(void);

/*
 * A placeholder cell of the kitty graphics protocol (U+10EEEE) takes its
 * image from its foreground colour, so the legibility correction must not
 * change that colour. True when the UTF-8 text at @s, of @len bytes, starts
 * with one.
 */
bool fytim_sgr_is_placeholder(const char *s, size_t len);
/*
 * The foreground @fg as it is drawn over @bg: @fg itself when it reads on @bg,
 * else @fg moved toward white or black, whichever reaches the ratio, until it
 * does. A colour is only judged when its value is known: 0xRRGGBB, or an
 * indexed colour of the xterm cube and grey ramp (16-255). The default colours,
 * the ANSI 0-15 that the terminal theme defines, and a reversed cell are
 * returned as they are. An RGB @fg stays RGB and an indexed one stays indexed.
 */
uint32_t fytim_sgr_legible_fg(uint32_t fg, uint32_t bg, uint32_t attrs);

/*
 * A stream filter that applies fytim_sgr_legible_fg() to SGR text: after each
 * SGR sequence whose state is not legible it adds the sequence that corrects
 * the foreground, and one that restores it when the state is legible again.
 * The filter keeps its state across calls, as the stream does.
 */
struct fytim_sgr_legible {
    struct fytim_sgr_parser p;
    bool corrected;      /* the terminal holds a foreground this added */
};

void fytim_sgr_legible_init(struct fytim_sgr_legible *l);

/*
 * Filter @buf. Returns a malloc'd copy with the corrections, with *out_len
 * set, or NULL when the text needs none (or memory ran out): the caller then
 * uses @buf as it is.
 */
char *fytim_sgr_legible_filter(struct fytim_sgr_legible *l, const char *buf,
                               size_t len, size_t *out_len);

#endif /* FYTIM_SGR_H */
