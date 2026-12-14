/*
 * fytim_sgr.c - SGR escape stream -> styled text runs.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fytim_sgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PARAMS 32

void fytim_sgr_init(struct fytim_sgr_parser *p)
{
    if(!p) return;
    memset(p, 0, sizeof *p);
    p->style.fg = FYTIM_COLOR_DEFAULT;
    p->style.bg = FYTIM_COLOR_DEFAULT;
    p->style.attrs = 0;
}

void fytim_sgr_fini(struct fytim_sgr_parser *p)
{
    if(!p) return;
    free(p->osc_buf);
    free(p->link);
    p->osc_buf = p->link = NULL;
    p->osc_len = p->osc_cap = p->link_cap = 0;
    p->style.link = NULL;
}

/* Apply one SGR sequence's parameters. Colour parameters consume following
 * parameters, so this walks the list rather than switching per element. */
static void apply_sgr(struct fytim_sgr_style *st, const unsigned int *par, size_t n)
{
    size_t i;

    /* "ESC [ m" with no parameters means reset, as does "0". */
    if(n == 0){
        st->fg = st->bg = FYTIM_COLOR_DEFAULT;
        st->attrs = 0;
        return;
    }

    for(i = 0; i < n; ++i){
        unsigned int v = par[i];
        switch(v){
            case 0:  st->fg = st->bg = FYTIM_COLOR_DEFAULT; st->attrs = 0; break;
            case 1:  st->attrs |= FYTIM_ATTR_BOLD; break;
            case 2:  st->attrs |= FYTIM_ATTR_DIM; break;
            case 3:  st->attrs |= FYTIM_ATTR_ITALIC; break;
            case 4:  st->attrs |= FYTIM_ATTR_UNDERLINE; break;
            case 7:  st->attrs |= FYTIM_ATTR_REVERSE; break;
            case 9:  st->attrs |= FYTIM_ATTR_STRIKE; break;
            case 21:
            case 22: st->attrs &= ~(unsigned)(FYTIM_ATTR_BOLD | FYTIM_ATTR_DIM); break;
            case 23: st->attrs &= ~(unsigned)FYTIM_ATTR_ITALIC; break;
            case 24: st->attrs &= ~(unsigned)FYTIM_ATTR_UNDERLINE; break;
            case 27: st->attrs &= ~(unsigned)FYTIM_ATTR_REVERSE; break;
            case 29: st->attrs &= ~(unsigned)FYTIM_ATTR_STRIKE; break;
            case 39: st->fg = FYTIM_COLOR_DEFAULT; break;
            case 49: st->bg = FYTIM_COLOR_DEFAULT; break;
            case 38:
            case 48: {
                /* 38/48 ; 5 ; idx   or   38/48 ; 2 ; r ; g ; b
                 * A truncated form is ignored rather than guessed at. */
                uint32_t *slot = (v == 38) ? &st->fg : &st->bg;
                if(i + 2 < n && par[i + 1] == 5){
                    *slot = FYTIM_COLOR_INDEXED | (par[i + 2] & 0xFFu);
                    i += 2;
                }else if(i + 4 < n && par[i + 1] == 2){
                    *slot = ((par[i + 2] & 0xFFu) << 16) |
                            ((par[i + 3] & 0xFFu) << 8) |
                             (par[i + 4] & 0xFFu);
                    i += 4;
                }else{
                    i = n;   /* malformed: stop, do not misread later params */
                }
                break;
            }
            default:
                if(v >= 30 && v <= 37)       st->fg = FYTIM_COLOR_INDEXED | (v - 30);
                else if(v >= 40 && v <= 47)  st->bg = FYTIM_COLOR_INDEXED | (v - 40);
                else if(v >= 90 && v <= 97)  st->fg = FYTIM_COLOR_INDEXED | (v - 90 + 8);
                else if(v >= 100 && v <= 107) st->bg = FYTIM_COLOR_INDEXED | (v - 100 + 8);
                /* anything else is ignored rather than treated as an error */
                break;
        }
    }
}

/* Parse a complete CSI sequence body (between "ESC [" and the final byte).
 * Only 'm' is styling; every other final byte is a control we must not honour
 * and must not render. */
static void handle_csi(struct fytim_sgr_parser *p, const char *body, size_t len,
                       char final_byte)
{
    unsigned int par[MAX_PARAMS];
    size_t n = 0;
    size_t i;
    unsigned int cur = 0;
    bool have_digit = false;

    if(final_byte != 'm'){
        p->disallowed_seen = true;
        return;
    }

    /* Private-parameter sequences (ESC [ ? ... m) are not plain styling. */
    if(len > 0 && (body[0] == '?' || body[0] == '<' || body[0] == '>' || body[0] == '=')){
        p->disallowed_seen = true;
        return;
    }

    for(i = 0; i <= len; ++i){
        char ch = (i < len) ? body[i] : ';';   /* virtual trailing separator */
        if(ch >= '0' && ch <= '9'){
            if(cur < 100000000u) cur = cur * 10 + (unsigned)(ch - '0');
            have_digit = true;
        }else if(ch == ';' || ch == ':'){
            /* An empty parameter defaults to 0, per ECMA-48. */
            if(n < MAX_PARAMS) par[n++] = have_digit ? cur : 0;
            cur = 0;
            have_digit = false;
        }else{
            /* Unexpected byte inside the parameter area. */
            p->disallowed_seen = true;
            return;
        }
    }

    /* The virtual separator above always pushes a final parameter; an entirely
     * empty body therefore yields one zero, which is the reset we want. */
    apply_sgr(&p->style, par, n);
}

/* Scan buf for a complete escape sequence starting at offset 0 (buf[0] is
 * ESC). Returns the number of bytes consumed, or 0 if the sequence is
 * incomplete and should be carried to the next feed. */
/*
 * Consume bytes belonging to an OSC already in progress (p->in_osc). Returns the
 * number consumed; the sequence ends at BEL or ST (ESC \), and only then is the
 * verdict recorded: OSC 8 (hyperlink) is permitted, every other OSC - title,
 * clipboard, palette - is not. An OSC payload is unbounded (a hyperlink carries
 * a URL), which is why this is state rather than a carried buffer.
 */
/* Keep one byte of an OSC 8 payload for a parser that keeps links. */
static void osc_keep(struct fytim_sgr_parser *p, char ch)
{
    size_t cap;
    char *nb;

    if(!p->keep_links || !p->osc_is_link || p->osc_overflow) return;
    /* "8;" and the parameters come before the URI. */
    if(p->osc_len >= FYTIM_SGR_LINK_MAX + 256){
        p->osc_overflow = true;
        return;
    }
    if(p->osc_len + 2 > p->osc_cap){
        cap = p->osc_cap ? p->osc_cap * 2 : 128;
        nb = realloc(p->osc_buf, cap);
        if(!nb){
            p->osc_overflow = true;
            return;
        }
        p->osc_buf = nb;
        p->osc_cap = cap;
    }
    p->osc_buf[p->osc_len++] = ch;
}

/*
 * An OSC 8 ended: "8;params;URI" opens a link to URI, an empty URI closes it.
 * A payload the parser could not keep, or a malformed one, closes the link:
 * text is never linked to a URI other than the one it was given.
 */
static void osc_link_end(struct fytim_sgr_parser *p)
{
    const char *uri;
    size_t n, cap;
    char *nb;

    if(!p->keep_links) return;
    p->style.link = NULL;
    if(p->osc_overflow || !p->osc_buf || p->osc_len < 2) return;
    p->osc_buf[p->osc_len] = '\0';
    uri = memchr(p->osc_buf + 2, ';', p->osc_len - 2);
    if(!uri) return;
    uri++;
    n = strlen(uri);
    if(!n || n > FYTIM_SGR_LINK_MAX) return;
    if(n + 1 > p->link_cap){
        cap = n + 1 < 128 ? 128 : n + 1;
        nb = realloc(p->link, cap);
        if(!nb) return;
        p->link = nb;
        p->link_cap = cap;
    }
    memcpy(p->link, uri, n + 1);
    p->style.link = p->link;
}

/* An OSC ended at its terminator. */
static void osc_end(struct fytim_sgr_parser *p)
{
    if(!p->osc_is_link) p->disallowed_seen = true;
    else osc_link_end(p);
    p->in_osc = false;
}

static size_t consume_osc_tail(struct fytim_sgr_parser *p, const char *buf,
                               size_t len)
{
    size_t i;

    for(i = 0; i < len; ++i){
        if(p->osc_saw_esc){
            p->osc_saw_esc = false;
            if(buf[i] == '\\'){                     /* ST: ESC backslash */
                osc_end(p);
                return i + 1;
            }
            /* not an ST after all; the ESC was payload, keep scanning */
            osc_keep(p, '\x1b');
        }
        if(p->osc_seen < 2){
            /* The two bytes after "ESC ]" decide whether this is OSC 8. */
            if(p->osc_seen == 0) p->osc_is_link = buf[i] == '8';
            else if(!(buf[i] == ';')) p->osc_is_link = false;
            p->osc_seen++;
        }
        if(buf[i] == '\a'){
            osc_end(p);
            return i + 1;
        }
        if(buf[i] == '\x1b'){
            p->osc_saw_esc = true;
            continue;
        }
        osc_keep(p, buf[i]);
    }
    return len;                                   /* still inside the OSC */
}

static size_t consume_escape(struct fytim_sgr_parser *p, const char *buf, size_t len)
{
    size_t i;

    if(len < 2) return 0;

    if(buf[1] != '['){
        /* A two-byte escape (or the start of OSC/other). Not styling. */
        if(buf[1] == ']'){
            /* OSC: terminated by BEL or ST (ESC \). OSC 8 (hyperlink) is
             * the one non-SGR escape that passes -- it has no cursor/erase
             * semantics and keeps committed links clickable in scrollback.
             * Every other OSC (title, clipboard, palette) stays rejected. */
            /* Hand the payload to the OSC state machine: it spans feeds. */
            p->in_osc = true;
            p->osc_is_link = true;      /* until a byte says otherwise */
            p->osc_saw_esc = false;
            p->osc_seen = 0;
            p->osc_len = 0;
            p->osc_overflow = false;
            return 2 + consume_osc_tail(p, buf + 2, len - 2);
        }
        p->disallowed_seen = true;
        return 2;
    }

    /* CSI: parameter/intermediate bytes then a final byte in 0x40..0x7E. */
    for(i = 2; i < len; ++i){
        unsigned char ch = (unsigned char)buf[i];
        if(ch >= 0x40 && ch <= 0x7E){
            handle_csi(p, buf + 2, i - 2, (char)ch);
            return i + 1;
        }
        /* Parameter (0x30-0x3F) and intermediate (0x20-0x2F) bytes continue. */
        if(!((ch >= 0x20 && ch <= 0x3F))){
            /* Illegal byte inside a CSI: abandon the sequence here rather than
             * scanning forever, and do not render the bytes. */
            p->disallowed_seen = true;
            return i;
        }
    }
    return 0;   /* incomplete */
}

void fytim_sgr_feed(struct fytim_sgr_parser *p, const char *buf, size_t len,
                    fytim_sgr_run_fn cb, void *user)
{
    /* Joined view of any carried partial escape plus the new bytes. Using a
     * bounded stack buffer for the carry keeps the parser allocation-free. */
    const char *cur;
    size_t curlen;
    size_t run_start;
    size_t i;
    char joined[sizeof p->pending + 256];
    size_t chunk;

    if(!p || !cb) return;
    if(!buf || len == 0) return;

    while(len > 0){
        /*
         * Only a carried partial escape needs the bounded copy: the new bytes
         * are joined to it, at most 256 at a time. Without one the input is
         * read where it is, whole, so a run of text is never cut at a byte
         * count. A cut between a character and its marks hands the marks to
         * the consumer as a cell of their own, and the cells of a kitty
         * graphics placeholder row, which are all marks, come apart.
         */
        chunk = (p->pending_len > 0 && len > 256) ? 256 : len;
        /* Never end a chunk inside a UTF-8 sequence: the split run would
         * hand torn bytes to the consumer, which draws them as garbage
         * cells. Back off to the straddling lead byte -- it opens the next
         * chunk instead. */
        if(chunk < len){
            size_t back = chunk;
            while(back > 0 && ((unsigned char)buf[back] & 0xC0) == 0x80)
                back--;
            if(back > 0) chunk = back;
        }

        if(p->pending_len > 0){
            memcpy(joined, p->pending, p->pending_len);
            memcpy(joined + p->pending_len, buf, chunk);
            cur = joined;
            curlen = p->pending_len + chunk;
            p->pending_len = 0;
        }else{
            cur = buf;
            curlen = chunk;
        }

        run_start = 0;
        i = 0;
        if(p->in_osc){
            i = consume_osc_tail(p, cur, curlen);
            run_start = i;
        }
        while(i < curlen){
            if(cur[i] != '\x1b'){ ++i; continue; }

            /* Flush the plain-text run before the escape. */
            if(i > run_start)
                if(!cb(user, cur + run_start, i - run_start, &p->style)) return;

            {
                size_t used = consume_escape(p, cur + i, curlen - i);
                if(used == 0){
                    /* Incomplete: carry the tail to the next feed. If it is too
                     * long to be a real sequence, drop it rather than overflow. */
                    size_t tail = curlen - i;
                    if(tail <= sizeof p->pending){
                        memcpy(p->pending, cur + i, tail);
                        p->pending_len = tail;
                    }else{
                        p->disallowed_seen = true;
                    }
                    run_start = curlen;
                    i = curlen;
                    break;
                }
                i += used;
                run_start = i;
            }
        }

        if(i > run_start)
            if(!cb(user, cur + run_start, i - run_start, &p->style)) return;

        buf += chunk;
        len -= chunk;
    }
}

size_t fytim_sgr_style_emit(const struct fytim_sgr_style *style,
                            char *out, size_t cap)
{
    static const struct { uint32_t attr; unsigned code; } attrs[] = {
        { FYTIM_ATTR_BOLD, 1 },      { FYTIM_ATTR_DIM, 2 },
        { FYTIM_ATTR_ITALIC, 3 },    { FYTIM_ATTR_UNDERLINE, 4 },
        { FYTIM_ATTR_REVERSE, 7 },   { FYTIM_ATTR_STRIKE, 9 },
    };
    char seq[64];
    size_t o = 0, i;
    int n;
    uint32_t v;

    if(!style || !out) return 0;
    if(style->attrs == 0 && style->fg == FYTIM_COLOR_DEFAULT &&
       style->bg == FYTIM_COLOR_DEFAULT)
        return 0;                          /* the default: nothing to re-open */

    for(i = 0; i < sizeof attrs / sizeof attrs[0]; i++)
        if(style->attrs & attrs[i].attr)
            o += (size_t)snprintf(seq + o, sizeof seq - o, ";%u",
                                  attrs[i].code);
    v = style->fg;
    if(v != FYTIM_COLOR_DEFAULT)
        o += (v & FYTIM_COLOR_INDEXED)
           ? (size_t)snprintf(seq + o, sizeof seq - o, ";38;5;%u", v & 0xFFu)
           : (size_t)snprintf(seq + o, sizeof seq - o, ";38;2;%u;%u;%u",
                              (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);
    v = style->bg;
    if(v != FYTIM_COLOR_DEFAULT)
        o += (v & FYTIM_COLOR_INDEXED)
           ? (size_t)snprintf(seq + o, sizeof seq - o, ";48;5;%u", v & 0xFFu)
           : (size_t)snprintf(seq + o, sizeof seq - o, ";48;2;%u;%u;%u",
                              (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);

    /* seq holds ";p;p;..."; the leading ';' is dropped below */
    n = snprintf(out, cap, "\x1b[%sm", seq + 1);
    if(n < 0 || (size_t)n >= cap){         /* would truncate: emit nothing */
        if(cap) out[0] = '\0';
        return 0;
    }
    return (size_t)n;
}

/* ---- legibility of a foreground over a background ------------------------ */

static double legible_min = FYTIM_LEGIBLE_MIN;

void fytim_sgr_legible_set_min(double ratio)
{
    legible_min = ratio < 0 ? 0 : ratio > 21 ? 21 : ratio;
}

double fytim_sgr_legible_min(void)
{
    return legible_min;
}

/* The RGB of a colour whose value is known, or false. */
static bool legible_rgb(uint32_t c, uint32_t *rgb)
{
    unsigned i;

    if(c == FYTIM_COLOR_DEFAULT || c == FYTIM_COLOR_REVERSED) return false;
    if(!(c & FYTIM_COLOR_INDEXED)){
        if(c & 0xFF000000u) return false;
        *rgb = c;
        return true;
    }
    i = c & 0xFFu;
    if(i < 16) return false;                /* the theme of the terminal */
    if(i >= 232){
        unsigned v = 8 + (i - 232) * 10;
        *rgb = (v << 16) | (v << 8) | v;
    }else{
        static const unsigned lvl[6] = { 0, 95, 135, 175, 215, 255 };
        i -= 16;
        *rgb = (lvl[i / 36] << 16) | (lvl[(i / 6) % 6] << 8) | lvl[i % 6];
    }
    return true;
}

/* Relative luminance, with the gamma of sRGB taken as 2. */
static double legible_lum(uint32_t rgb)
{
    double r = (double)((rgb >> 16) & 0xFFu) / 255.0;
    double g = (double)((rgb >> 8) & 0xFFu) / 255.0;
    double b = (double)(rgb & 0xFFu) / 255.0;

    return 0.2126 * r * r + 0.7152 * g * g + 0.0722 * b * b;
}

static double legible_ratio(uint32_t a, uint32_t b)
{
    double la = legible_lum(a), lb = legible_lum(b), t;

    if(la < lb){ t = la; la = lb; lb = t; }
    return (la + 0.05) / (lb + 0.05);
}

static uint32_t legible_lerp(uint32_t a, uint32_t b, unsigned t /* 0-256 */)
{
    uint32_t out = 0;
    int s;

    for(s = 16; s >= 0; s -= 8){
        unsigned x = (a >> s) & 0xFFu, y = (b >> s) & 0xFFu;
        out |= ((x * (256 - t) + y * t) / 256) << s;
    }
    return out;
}

/* The xterm 16-255 entry nearest @rgb. */
static uint32_t legible_nearest(uint32_t rgb)
{
    uint32_t best = 16, i, c, bd = 0xFFFFFFFFu;

    for(i = 16; i < 256; i++){
        int dr, dg, db;
        uint32_t d;

        if(!legible_rgb(FYTIM_COLOR_INDEXED | i, &c)) continue;
        dr = (int)((rgb >> 16) & 0xFF) - (int)((c >> 16) & 0xFF);
        dg = (int)((rgb >> 8) & 0xFF) - (int)((c >> 8) & 0xFF);
        db = (int)(rgb & 0xFF) - (int)(c & 0xFF);
        d = (uint32_t)(dr * dr + dg * dg + db * db);
        if(d < bd){ bd = d; best = i; }
    }
    return best;
}

/* @c with each channel times @g / 256, clipped. */
static uint32_t legible_gain(uint32_t c, unsigned g)
{
    uint32_t out = 0;
    int s;

    for(s = 16; s >= 0; s -= 8){
        unsigned v = (((c >> s) & 0xFFu) * g) / 256;

        out |= (v > 255 ? 255u : v) << s;
    }
    return out;
}

bool fytim_sgr_is_placeholder(const char *s, size_t len)
{
    return len >= 4 && (unsigned char)s[0] == 0xF4 &&
           (unsigned char)s[1] == 0x8E && (unsigned char)s[2] == 0xBB &&
           (unsigned char)s[3] == 0xAE;
}

uint32_t fytim_sgr_legible_fg(uint32_t fg, uint32_t bg, uint32_t attrs)
{
    uint32_t f, b, target, lo, hi, out;
    unsigned t_lo, t_hi, mid;

    if(legible_min <= 0 || (attrs & FYTIM_ATTR_REVERSE)) return fg;
    if(!legible_rgb(fg, &f) || !legible_rgb(bg, &b)) return fg;
    if(legible_ratio(f, b) >= legible_min) return fg;

    /* Toward the end of the range that stands farther from the background. */
    target = legible_ratio(0xFFFFFFu, b) >= legible_ratio(0x000000u, b)
           ? 0xFFFFFFu : 0x000000u;
    /*
     * First scale the channels, which keeps the hue and the saturation: a
     * brighter red is still red. Only what scaling cannot reach (a channel
     * clips at 255) is finished by a step toward the target.
     */
    lo = f;
    if(target == 0xFFFFFFu){
        unsigned g_lo = 256, g_hi = 1024, g;     /* gain, 256 = 1.0 */
        uint32_t c;

        while(g_hi - g_lo > 1){
            g = (g_lo + g_hi) / 2;
            c = legible_gain(f, g);
            if(legible_ratio(c, b) >= legible_min) g_hi = g;
            else g_lo = g;
        }
        lo = legible_gain(f, g_hi);
    }else{
        unsigned g_lo = 0, g_hi = 256, g;

        while(g_hi - g_lo > 1){
            g = (g_lo + g_hi) / 2;
            if(legible_ratio(legible_gain(f, g), b) >= legible_min)
                g_lo = g;
            else
                g_hi = g;
        }
        lo = legible_gain(f, g_lo);
    }
    hi = target;
    t_lo = 0;
    t_hi = 256;
    if(legible_ratio(lo, b) >= legible_min){
        t_hi = 0;
    }else{
        while(t_hi - t_lo > 1){
            mid = (t_lo + t_hi) / 2;
            if(legible_ratio(legible_lerp(lo, hi, mid), b) >=
               legible_min)
                t_hi = mid;
            else
                t_lo = mid;
        }
    }
    out = legible_lerp(lo, hi, t_hi);
    if(fg & FYTIM_COLOR_INDEXED)
        return FYTIM_COLOR_INDEXED | legible_nearest(out);
    return out;
}

void fytim_sgr_legible_init(struct fytim_sgr_legible *l)
{
    if(!l) return;
    fytim_sgr_init(&l->p);
    l->corrected = false;
}

/* The sequence that sets the foreground to @fg, or "" never: 39 for default. */
static size_t legible_fg_seq(uint32_t fg, char *out, size_t cap)
{
    int n;

    if(fg == FYTIM_COLOR_DEFAULT)
        n = snprintf(out, cap, "\x1b[39m");
    else if(fg & FYTIM_COLOR_INDEXED)
        n = snprintf(out, cap, "\x1b[38;5;%um", fg & 0xFFu);
    else
        n = snprintf(out, cap, "\x1b[38;2;%u;%u;%um", (fg >> 16) & 0xFFu,
                     (fg >> 8) & 0xFFu, fg & 0xFFu);
    return n < 0 || (size_t)n >= cap ? 0 : (size_t)n;
}

static bool legible_put(char **out, size_t *o, size_t *cap, const char *s,
                        size_t n)
{
    if(*o + n + 1 > *cap){
        size_t nc = (*o + n + 1) * 2;
        char *g = realloc(*out, nc);

        if(!g) return false;
        *out = g;
        *cap = nc;
    }
    memcpy(*out + *o, s, n);
    *o += n;
    return true;
}

static bool legible_sink(void *user, const char *text, size_t len,
                         const struct fytim_sgr_style *style)
{
    (void)user; (void)text; (void)len; (void)style;
    return true;
}

char *fytim_sgr_legible_filter(struct fytim_sgr_legible *l, const char *buf,
                               size_t len, size_t *out_len)
{
    char *out = NULL, seq[48];
    size_t o = 0, cap = 0, done = 0, i = 0, n;

    if(!l || !buf) return NULL;
    while(i < len){
        size_t j;
        uint32_t want;

        if(buf[i] != '\x1b'){ i++; continue; }
        if(i + 1 < len && buf[i + 1] == ']'){        /* OSC: no styling */
            for(j = i + 2; j < len; j++){
                if(buf[j] == '\a'){ j++; break; }
                if(buf[j] == '\x1b' && j + 1 < len && buf[j + 1] == '\\'){
                    j += 2;
                    break;
                }
            }
            i = j > len ? len : j;
            continue;
        }
        if(i + 1 >= len || buf[i + 1] != '['){ i++; continue; }
        for(j = i + 2; j < len; j++)
            if((unsigned char)buf[j] >= 0x40 && (unsigned char)buf[j] <= 0x7E)
                break;
        if(j >= len){ i = len; break; }      /* an incomplete sequence */
        j++;
        if(buf[j - 1] != 'm'){ i = j; continue; }

        fytim_sgr_feed(&l->p, buf + i, j - i, legible_sink, NULL);
        /* The colour of a placeholder run is the id of its image. */
        want = fytim_sgr_is_placeholder(buf + j, len - j)
             ? l->p.style.fg
             : fytim_sgr_legible_fg(l->p.style.fg, l->p.style.bg,
                                    l->p.style.attrs);
        if(want != l->p.style.fg || l->corrected){
            n = legible_fg_seq(want, seq, sizeof seq);
            if(n && (!legible_put(&out, &o, &cap, buf + done, j - done) ||
                     !legible_put(&out, &o, &cap, seq, n))){
                free(out);
                return NULL;
            }
            if(n) done = j;
            l->corrected = want != l->p.style.fg;
        }
        i = j;
    }
    if(!out) return NULL;
    if(!legible_put(&out, &o, &cap, buf + done, len - done)){
        free(out);
        return NULL;
    }
    out[o] = '\0';
    *out_len = o;
    return out;
}
