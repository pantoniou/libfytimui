/* ---- cell buffer ------------------------------------------------------ */
TIMUI_API TimuiResult timui_cells_init(TimuiCellBuffer *buf, int w, int h, const TimuiAllocator *alloc){
    size_t n;
    if(!buf) return TIMUI_ERR_INVALID_ARGUMENT;
    memset(buf, 0, sizeof *buf);
    if(w <= 0 || h <= 0 || !timui_allocator_valid_(alloc)) return TIMUI_ERR_INVALID_ARGUMENT;
    if((size_t)w > SIZE_MAX / (size_t)h) return TIMUI_ERR_OUT_OF_MEMORY;     /* w*h overflow */
    n = (size_t)w * (size_t)h;
    if(n > SIZE_MAX / sizeof(TimuiCell)) return TIMUI_ERR_OUT_OF_MEMORY;     /* n*sizeof overflow */
    buf->w = w;
    buf->h = h;
    buf->alloc = *alloc;
    buf->has_clip = 0;
    buf->links = NULL;
    buf->link_count = 0;
    buf->link_cap = 0;
    buf->link_alloc = 0;
    buf->cells = (TimuiCell *)alloc->alloc(alloc->userdata, n * sizeof(TimuiCell));
    if(!buf->cells){ buf->w = buf->h = 0; return TIMUI_ERR_OUT_OF_MEMORY; }
    timui_cells_clear(buf);
    return TIMUI_OK;
}
TIMUI_API void timui_cells_destroy(TimuiCellBuffer *buf){
    size_t n;
    if(!buf || !buf->cells) return;
    n = (size_t)buf->w * (size_t)buf->h;
    if(buf->links){
        int i;
        for(i = 0; i < buf->link_alloc; i++)
            buf->alloc.free(buf->alloc.userdata, buf->links[i].uri, buf->links[i].cap);
        buf->alloc.free(buf->alloc.userdata, buf->links, (size_t)buf->link_cap * sizeof(*buf->links));
        buf->links = NULL;
        buf->link_count = buf->link_cap = buf->link_alloc = 0;
    }
    buf->alloc.free(buf->alloc.userdata, buf->cells, n * sizeof(TimuiCell));
    buf->cells = NULL;
    buf->w = buf->h = 0;
}
TIMUI_API TimuiResult timui_cells_resize(TimuiCellBuffer *buf, int w, int h, const TimuiAllocator *alloc){
    size_t n, oldn;
    TimuiCell *nc;
    if(!buf || w <= 0 || h <= 0) return TIMUI_ERR_INVALID_ARGUMENT;
    if(!buf->cells){
        if(!timui_allocator_valid_(alloc)) return TIMUI_ERR_INVALID_ARGUMENT;
        buf->alloc = *alloc;
    }
    if((size_t)w > SIZE_MAX / (size_t)h) return TIMUI_ERR_OUT_OF_MEMORY;     /* w*h overflow */
    n = (size_t)w * (size_t)h;
    if(n > SIZE_MAX / sizeof(TimuiCell)) return TIMUI_ERR_OUT_OF_MEMORY;     /* n*sizeof overflow */
    oldn = (size_t)buf->w * (size_t)buf->h;
    nc = (TimuiCell *)buf->alloc.realloc(buf->alloc.userdata, buf->cells,
                                         oldn * sizeof(TimuiCell), n * sizeof(TimuiCell));
    if(!nc) return TIMUI_ERR_OUT_OF_MEMORY;
    buf->cells = nc;
    buf->w = w;
    buf->h = h;
    timui_cells_clear(buf);
    return TIMUI_OK;
}
TIMUI_API void timui_cells_clear(TimuiCellBuffer *buf){
    size_t i, n;
    if(!buf || !buf->cells) return;
    n = (size_t)buf->w * (size_t)buf->h;
    memset(buf->cells, 0, n * sizeof(TimuiCell));   /* codepoint/attrs/width/flags/links = 0 */
    for(i = 0; i < n; i++){                          /* empty = DEFAULT colour (ADR 0001), not black */
        buf->cells[i].fg = TIMUI_COLOR_DEFAULT;
        buf->cells[i].bg = TIMUI_COLOR_DEFAULT;
    }
    if(!buf->shared) buf->link_count = 0;   /* hyperlinks are per-frame */
}
TIMUI_API TimuiCell *timui_cells_get(TimuiCellBuffer *buf, int x, int y){
    if(!buf || !buf->cells || x < 0 || y < 0 || x >= buf->w || y >= buf->h) return NULL;
    return &buf->cells[(size_t)y * (size_t)buf->w + (size_t)x];
}
TIMUI_API int timui_cells_put(TimuiCellBuffer *buf, int x, int y, const TimuiCell *cell){
    TimuiCell *dst;
    if(!cell) return 0;
    dst = timui_cells_get(buf, x, y);
    if(!dst) return 0;
    *dst = *cell;
    return 1;
}

/* ---- utf-8 decode + width --------------------------------------------- */
typedef struct {
    uint32_t lo, hi;
} TimuiCodepointRange;

static const TimuiCodepointRange timui_wide_ranges[] = {
#include "timui_wcwidth_wide.h"
};

/* Nonspacing and enclosing marks: no column of their own. */
static const TimuiCodepointRange timui_mark_ranges[] = {
#include "timui_wcwidth_mark.h"
};

/* The codepoints that U+FE0F asks to draw in emoji presentation. CMake makes
 * the table from core/data/emoji-variation-sequences.txt when the project is
 * configured. */
static const TimuiCodepointRange timui_emoji_vs_ranges[] = {
#include "timui_emoji_vs.h"
};

static int codepoint_in_ranges_(uint32_t cp,
                                const TimuiCodepointRange *ranges,
                                size_t count){
    size_t lo = 0, hi = count;
    while(lo < hi){
        size_t mid = lo + (hi - lo) / 2;
        if(cp < ranges[mid].lo)
            hi = mid;
        else if(cp > ranges[mid].hi)
            lo = mid + 1;
        else
            return 1;
    }
    return 0;
}

TIMUI_API int timui_utf8_decode(const char *s, size_t len, uint32_t *out_cp){
    const unsigned char *p = (const unsigned char *)s;
    uint32_t cp = 0;
    int need = 0, i;
    if(!s || len == 0){ if(out_cp) *out_cp = 0; return 0; }
    if(p[0] < 0x80){ if(out_cp) *out_cp = p[0]; return 1; }
    if(p[0] >= 0xC2 && (p[0] & 0xE0) == 0xC0){ cp = (uint32_t)(p[0] & 0x1F); need = 1; }
    else if((p[0] & 0xF0) == 0xE0){ cp = (uint32_t)(p[0] & 0x0F); need = 2; }
    else if(p[0] <= 0xF4 && (p[0] & 0xF8) == 0xF0){ cp = (uint32_t)(p[0] & 0x07); need = 3; }
    else { if(out_cp) *out_cp = 0xFFFD; return 1; }            /* invalid lead */
    if((int)len < 1 + need){ return 0; }                       /* incomplete */
    for(i = 1; i <= need; i++){
        if((p[i] & 0xC0) != 0x80){ if(out_cp) *out_cp = 0xFFFD; return 1; }   /* bad continuation */
        cp = (cp << 6) | (uint32_t)(p[i] & 0x3F);
    }
    if(out_cp) *out_cp = cp;
    /* reject overlong encodings and surrogate halves */
    if(need == 1 && cp < 0x80){ if(out_cp) *out_cp = 0xFFFD; return 1; }
    if(need == 2 && cp < 0x800){ if(out_cp) *out_cp = 0xFFFD; return 1; }
    if(need == 3 && cp < 0x10000){ if(out_cp) *out_cp = 0xFFFD; return 1; }
    if(cp >= 0xD800 && cp <= 0xDFFF){ if(out_cp) *out_cp = 0xFFFD; return 1; }
    if(cp > 0x10FFFF){ if(out_cp) *out_cp = 0xFFFD; return 1; }   /* above Unicode max */
    return 1 + need;
}
TIMUI_API int timui_utf8_width(uint32_t cp){
    if(cp < 0x20 || cp == 0x7F) return 0;                       /* control */
    if(cp >= 0x80 && cp <= 0x9F) return 0;                       /* C1 control */
    if(cp == 0xFFFD) return 1;
    if((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
       (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
       (cp >= 0xFE20 && cp <= 0xFE2F)) return 0;                /* combining */
    if(cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F) ||
       (cp >= 0xE0100 && cp <= 0xE01EF) ||
       (cp >= 0x1F3FB && cp <= 0x1F3FF)) return 0;              /* joiner / variation / emoji modifier */
    if(codepoint_in_ranges_(cp, timui_mark_ranges,
       sizeof timui_mark_ranges / sizeof timui_mark_ranges[0])) return 0;
    if(codepoint_in_ranges_(cp, timui_wide_ranges,
       sizeof timui_wide_ranges / sizeof timui_wide_ranges[0])) return 2;
    return 1;
}

/* ---- drawing primitives ----------------------------------------------- */
static void clear_cell_default_(TimuiCellBuffer *buf, int x, int y){
    TimuiCell c;
    if(!timui_cells_get(buf, x, y)) return;
    memset(&c, 0, sizeof c);
    c.fg = TIMUI_COLOR_DEFAULT;
    c.bg = TIMUI_COLOR_DEFAULT;
    timui_cells_put(buf, x, y, &c);
}

static void clear_wide_pair_touching_(TimuiCellBuffer *buf, int x, int y){
    TimuiCell *c = timui_cells_get(buf, x, y);
    if(!c) return;
    if(c->flags & TIMUI_CELL_CONTINUATION){
        if(x > 0){
            TimuiCell *lead = timui_cells_get(buf, x - 1, y);
            if(lead && lead->width >= 2) clear_cell_default_(buf, x - 1, y);
        }
        clear_cell_default_(buf, x, y);
    } else if(c->width >= 2){
        clear_cell_default_(buf, x, y);
        clear_cell_default_(buf, x + 1, y);
    }
}

/* Z7: the single glyph-emit primitive. Writes cp at (x,y) with style st and an
 * optional hyperlink id, and blanks the continuation cell for a wide glyph.
 * This is the one place the subtle wide-glyph continuation logic lives (the
 * site of the prior V6/X2 bugs) — draw_text, draw_text_linked, and the box/
 * fill/line primitives all route through it. */
static void put_glyph_link(TimuiCellBuffer *buf, int x, int y, uint32_t cp, TimuiStyle st, uint32_t link){
    TimuiCell c;
    int w;
    if(!buf || !buf->cells || x < 0 || y < 0 || x >= buf->w || y >= buf->h) return;
    if(buf->has_clip && (x < buf->clip.x || y < buf->clip.y ||
       x >= buf->clip.x + buf->clip.w || y >= buf->clip.y + buf->clip.h)) return;
    memset(&c, 0, sizeof c);
    w = timui_utf8_width(cp);
    if(w > 1 && (x + 1 >= buf->w ||
       (buf->has_clip && (x + 1 < buf->clip.x || x + 1 >= buf->clip.x + buf->clip.w)))) return;
    clear_wide_pair_touching_(buf, x, y);
    if(w > 1) clear_wide_pair_touching_(buf, x + 1, y);
    c.codepoint = cp;
    c.fg = st.fg;
    c.bg = st.bg;
    c.attrs = st.attrs;
    c.width = (uint16_t)(w > 1 ? 2 : 1);
    c.hyperlink_id = link;
    timui_cells_put(buf, x, y, &c);
    /* wide glyph: blank the continuation cell so stale content isn't left behind */
    if(w > 1){
        memset(&c, 0, sizeof c);
        c.fg = TIMUI_COLOR_DEFAULT;   /* ADR 0001: blanked = default, not black */
        c.bg = TIMUI_COLOR_DEFAULT;
        c.flags = TIMUI_CELL_CONTINUATION;
        c.width = 0;
        timui_cells_put(buf, x + 1, y, &c);
    }
}
/* Unlinked convenience for the drawing primitives (box/fill/lines). */
/* Attach a zero-width mark to the glyph at (x,y). Dropped when the cell has
 * no base character to modify, or already carries as many marks as it holds. */
static void put_combining_(TimuiCellBuffer *buf, int x, int y, uint32_t cp){
    TimuiCell *c;
    int i;
    if(!buf || x < 0 || y < 0 || x >= buf->w || y >= buf->h) return;
    c = timui_cells_get(buf, x, y);
    if(!c || !c->codepoint) return;
    for(i = 0; i < TIMUI_CELL_COMBINING_MAX; i++){
        if(c->combining[i]) continue;
        c->combining[i] = cp;
        return;
    }
}
/* U+FE0F asks for the emoji presentation of a codepoint that Unicode lists
 * in its emoji variation sequences. */
static int timui_emoji_vs_base_(uint32_t cp){
    return codepoint_in_ranges_(cp, timui_emoji_vs_ranges,
        sizeof timui_emoji_vs_ranges / sizeof timui_emoji_vs_ranges[0]);
}
/*
 * What the terminal does with a glyph it may draw at either width, learned
 * while the program runs. An emoji base that U+FE0F selects is drawn in two
 * columns by most terminals and in one by VTE. The first time such a glyph is
 * written, the writer asks for the cursor position after it; the reply gives
 * its advance, and every later cell of it takes that width. A glyph that was
 * never written is taken as two columns. The terminal is one for the
 * process, so the record is too.
 */
#define TIMUI_GLYPHS_MAX 64
#define TIMUI_CPR_MAX 32
static struct { uint32_t cp; unsigned char width, asked; } timui_glyphs_[TIMUI_GLYPHS_MAX];
static int timui_nglyphs_;
static int timui_glyphs_changed_;
/* The cursor reports asked for and not yet answered, oldest first: a glyph
 * and the column it was written at, or the band locating its row (cp 0).
 * A terminal answers in order. */
static struct { uint32_t cp; int col; } timui_cpr_[TIMUI_CPR_MAX];
static int timui_cpr_head_, timui_cpr_count_;

static int timui_glyph_find_(uint32_t cp){
    int i;
    for(i = 0; i < timui_nglyphs_; i++)
        if(timui_glyphs_[i].cp == cp) return i;
    return -1;
}
/* The measured advance of @cp with U+FE0F, or 0 when it is not known. */
TIMUI_API int timui_glyph_width(uint32_t cp){
    int i = timui_glyph_find_(cp);
    return i < 0 ? 0 : timui_glyphs_[i].width;
}
/* The columns an emoji base that U+FE0F selects takes. */
static int timui_glyph_vs_width_(uint32_t cp){
    int w = timui_glyph_width(cp);
    return w ? w : 2;
}
TIMUI_API void timui_glyph_reset(void){
    timui_nglyphs_ = 0;
    timui_glyphs_changed_ = 0;
    timui_cpr_head_ = timui_cpr_count_ = 0;
}
TIMUI_API int timui_glyph_changed(void){
    int c = timui_glyphs_changed_;
    timui_glyphs_changed_ = 0;
    return c;
}
/* Record a cursor report that is asked for now. A full queue drops the
 * oldest, whose reply then answers nothing it could misplace. */
TIMUI_API void timui_cpr_expect(uint32_t cp, int col){
    int i;
    if(timui_cpr_count_ == TIMUI_CPR_MAX){
        timui_cpr_head_ = (timui_cpr_head_ + 1) % TIMUI_CPR_MAX;
        timui_cpr_count_--;
    }
    i = (timui_cpr_head_ + timui_cpr_count_) % TIMUI_CPR_MAX;
    timui_cpr_[i].cp = cp;
    timui_cpr_[i].col = col;
    timui_cpr_count_++;
}
/* A cursor report at the 1-based column @col answers the oldest question.
 * Returns what was asked: TIMUI_CPR_NONE for a report nobody asked for,
 * TIMUI_CPR_LOCATE for the band's row, TIMUI_CPR_GLYPH for a glyph, whose
 * advance is then recorded. */
TIMUI_API int timui_cpr_answer(int col){
    uint32_t cp;
    int start, adv, i;
    if(!timui_cpr_count_) return TIMUI_CPR_NONE;
    cp = timui_cpr_[timui_cpr_head_].cp;
    start = timui_cpr_[timui_cpr_head_].col;
    timui_cpr_head_ = (timui_cpr_head_ + 1) % TIMUI_CPR_MAX;
    timui_cpr_count_--;
    if(!cp) return TIMUI_CPR_LOCATE;
    adv = col - 1 - start;
    i = timui_glyph_find_(cp);
    if(i < 0) return TIMUI_CPR_GLYPH;
    timui_glyphs_[i].asked = 0;
    /* Only an advance of one or two columns says what the glyph takes. */
    if(adv != 1 && adv != 2) return TIMUI_CPR_GLYPH;
    if(timui_glyphs_[i].width != adv){
        timui_glyphs_[i].width = (unsigned char)adv;
        /* Two columns is what was drawn already; one changes the cells. */
        if(adv == 1) timui_glyphs_changed_ = 1;
    }
    return TIMUI_CPR_GLYPH;
}
/* Whether the advance of @cp is to be asked for now: not known, and not
 * asked already. Marks it asked. */
static int timui_glyph_ask_(uint32_t cp){
    int i = timui_glyph_find_(cp);
    if(i < 0){
        if(timui_nglyphs_ == TIMUI_GLYPHS_MAX) return 0;
        i = timui_nglyphs_++;
        timui_glyphs_[i].cp = cp;
        timui_glyphs_[i].width = 0;
        timui_glyphs_[i].asked = 0;
    }
    if(timui_glyphs_[i].width || timui_glyphs_[i].asked) return 0;
    timui_glyphs_[i].asked = 1;
    return 1;
}

/* U+FE0F asks for the emoji presentation of the glyph at (x,y): a terminal
 * draws such a one-column glyph as two columns then. Widen its cell and blank
 * the continuation, as a wide glyph does. Returns 1 when the cell widened. */
static int widen_emoji_(TimuiCellBuffer *buf, int x, int y){
    TimuiCell *c, cont;
    if(!buf || x < 0 || y < 0 || x + 1 >= buf->w || y >= buf->h) return 0;
    if(buf->has_clip && (x + 1 < buf->clip.x ||
       x + 1 >= buf->clip.x + buf->clip.w)) return 0;
    c = timui_cells_get(buf, x, y);
    if(!c || c->width != 1 || (c->flags & TIMUI_CELL_CONTINUATION) ||
       !timui_emoji_vs_base_(c->codepoint) ||
       timui_glyph_vs_width_(c->codepoint) != 2) return 0;
    clear_wide_pair_touching_(buf, x + 1, y);
    c->width = 2;
    memset(&cont, 0, sizeof cont);
    cont.fg = TIMUI_COLOR_DEFAULT;   /* ADR 0001: blanked = default, not black */
    cont.bg = TIMUI_COLOR_DEFAULT;
    cont.flags = TIMUI_CELL_CONTINUATION;
    timui_cells_put(buf, x + 1, y, &cont);
    return 1;
}
static void put_glyph(TimuiCellBuffer *buf, int x, int y, uint32_t cp, TimuiStyle st){
    put_glyph_link(buf, x, y, cp, st, 0);
}
TIMUI_API TimuiStyle timui_style_make(uint32_t fg, uint32_t bg, uint32_t attrs){
    TimuiStyle s;
    s.fg = fg;
    s.bg = bg;
    s.attrs = attrs;
    return s;
}
TIMUI_API void timui_draw_text(TimuiCellBuffer *buf, int x, int y, TimuiStr text, TimuiStyle st){
    timui_draw_text_linked(buf, x, y, text, st, 0);   /* Z7: unlinked == linked with id 0 */
}
/* Keep @uri in @l, whose storage is reused. */
static int link_store_(TimuiHyperlink *l, const TimuiAllocator *al, const char *uri){
    size_t n = strlen(uri), cap;
    char *s;
    if(n == SIZE_MAX) return 0;
    /* A URI is stored whole: a cut one names another resource. */
    if(l->cap < n + 1){
        cap = n + 1 < 64 ? 64 : n + 1;
        s = (char *)al->realloc(al->userdata, l->uri, l->cap, cap);
        if(!s) return 0;
        l->uri = s;
        l->cap = cap;
    }
    memcpy(l->uri, uri, n + 1);
    return 1;
}
/* The id of @uri in the shared table: the id it has, else a free one. */
static uint32_t link_table_intern_(TimuiLinkTable *t, const TimuiAllocator *al,
                                   const char *uri){
    int i, fresh = -1, cap;
    TimuiHyperlink *nl;
    unsigned char *nv;
    for(i = 0; i < t->count; i++){
        if(!t->live[i]){
            if(fresh < 0) fresh = i;
            continue;
        }
        if(!strcmp(t->links[i].uri, uri)) return (uint32_t)i + 1;
    }
    if(fresh < 0){
        if(t->count == t->cap){
            /* Make both arrays before either replaces its old one: @cap
             * is the size of both. */
            cap = t->cap ? t->cap * 2 : 8;
            if(cap < t->cap) return 0;
            nl = (TimuiHyperlink *)al->alloc(al->userdata, (size_t)cap * sizeof *nl);
            nv = (unsigned char *)al->alloc(al->userdata, (size_t)cap);
            if(!nl || !nv){
                if(nl) al->free(al->userdata, nl, (size_t)cap * sizeof *nl);
                if(nv) al->free(al->userdata, nv, (size_t)cap);
                return 0;
            }
            if(t->cap){
                memcpy(nl, t->links, (size_t)t->cap * sizeof *nl);
                memcpy(nv, t->live, (size_t)t->cap);
                al->free(al->userdata, t->links, (size_t)t->cap * sizeof *nl);
                al->free(al->userdata, t->live, (size_t)t->cap);
            }
            t->links = nl;
            t->live = nv;
            t->cap = cap;
        }
        fresh = t->count;
        t->links[fresh].uri = NULL;
        t->links[fresh].cap = 0;
        t->live[fresh] = 0;
        t->count++;
    }
    if(!link_store_(&t->links[fresh], al, uri)) return 0;
    t->live[fresh] = 1;
    return (uint32_t)fresh + 1;
}
TIMUI_API void timui_link_table_free(TimuiLinkTable *t, const TimuiAllocator *al){
    int i;
    if(!t || !al) return;
    for(i = 0; i < t->count; i++)
        al->free(al->userdata, t->links[i].uri, t->links[i].cap);
    if(t->links) al->free(al->userdata, t->links, (size_t)t->cap * sizeof *t->links);
    if(t->live) al->free(al->userdata, t->live, (size_t)t->cap);
    memset(t, 0, sizeof *t);
}
TIMUI_API void timui_link_table_sweep(TimuiLinkTable *t, const TimuiCellBuffer *drawn){
    size_t i, n;
    uint32_t id;
    if(!t || !t->count) return;
    memset(t->live, 0, (size_t)t->count);
    if(!drawn || !drawn->cells) return;
    n = (size_t)drawn->w * (size_t)drawn->h;
    for(i = 0; i < n; i++){
        id = drawn->cells[i].hyperlink_id;
        if(id && id <= (uint32_t)t->count) t->live[id - 1] = 1;
    }
}
TIMUI_API const char *timui_hyperlink_uri(const TimuiCellBuffer *buf, uint32_t id){
    if(!buf || !id) return NULL;
    if(buf->shared){
        if(id > (uint32_t)buf->shared->count || !buf->shared->live[id - 1])
            return NULL;
        return buf->shared->links[id - 1].uri;
    }
    return (buf->links && id <= (uint32_t)buf->link_count) ? buf->links[id - 1].uri : NULL;
}
TIMUI_API uint32_t timui_hyperlink_set(TimuiCellBuffer *buf, const char *uri){
    TimuiHyperlink *l;
    if(!buf || !uri) return 0;
    if(buf->shared) return link_table_intern_(buf->shared, &buf->alloc, uri);
    if(buf->link_count >= buf->link_cap){
        int nc = buf->link_cap ? buf->link_cap * 2 : 8;
        TimuiHyperlink *nl = (TimuiHyperlink *)buf->alloc.realloc(buf->alloc.userdata,
            buf->links, (size_t)buf->link_cap * sizeof(*nl), (size_t)nc * sizeof(*nl));
        if(!nl) return 0;
        buf->links = nl;
        buf->link_cap = nc;
    }
    l = &buf->links[buf->link_count];
    if(buf->link_count == buf->link_alloc){
        l->uri = NULL;
        l->cap = 0;
    }
    if(!link_store_(l, &buf->alloc, uri)) return 0;
    if(buf->link_count == buf->link_alloc) buf->link_alloc++;
    buf->link_count++;
    return (uint32_t)buf->link_count;   /* 1-based id */
}
TIMUI_API void timui_draw_text_linked(TimuiCellBuffer *buf, int x, int y, TimuiStr text, TimuiStyle st, uint32_t link){
    size_t i = 0;
    int cx = x;
    if(!buf || !text.ptr) return;
    while(i < text.len){
        uint32_t cp = 0;
        int adv = timui_utf8_decode(text.ptr + i, text.len - i, &cp);
        int w;
        if(adv <= 0){ cp = 0xFFFD; adv = 1; }
        w = timui_utf8_width(cp);
        if(w > 0){
            put_glyph_link(buf, cx, y, cp, st, link);
            cx += w;
        }else if(cx > x){
            /* A combining mark modifies the glyph already written. Dropping
             * it here would silently change the text. */
            put_combining_(buf, cx - 1, y, cp);
            if(cp == 0xFE0F && widen_emoji_(buf, cx - 1, y))
                cx++;
        }
        i += (size_t)adv;
    }
}
/* Clamp a rect to the buffer bounds (and non-negative). Prevents a runaway
 * loop and signed-overflow UB (r.y+r.h) on an extreme rect; put_glyph already
 * bounds-checks each cell, so this is about loop bounds + UB, not write safety. */
static TimuiRect rect_clamp_buf(const TimuiCellBuffer *buf, TimuiRect r){
    TimuiRect out = {0, 0, 0, 0};
    int64_t x1, y1, x2, y2;
    if(!buf || r.w <= 0 || r.h <= 0) return out;
    x1 = r.x; y1 = r.y;
    x2 = (int64_t)r.x + (int64_t)r.w;
    y2 = (int64_t)r.y + (int64_t)r.h;
    if(x2 <= 0 || y2 <= 0 || x1 >= buf->w || y1 >= buf->h) return out;
    if(x1 < 0) x1 = 0;
    if(y1 < 0) y1 = 0;
    if(x2 > buf->w) x2 = buf->w;
    if(y2 > buf->h) y2 = buf->h;
    if(x2 <= x1 || y2 <= y1) return out;
    out.x = (int)x1;
    out.y = (int)y1;
    out.w = (int)(x2 - x1);
    out.h = (int)(y2 - y1);
    return out;
}
TIMUI_API void timui_draw_fill(TimuiCellBuffer *buf, TimuiRect r, TimuiStyle st){
    int xi, yi;
    if(!buf) return;
    r = rect_clamp_buf(buf, r);
    for(yi = r.y; yi < r.y + r.h; yi++)
        for(xi = r.x; xi < r.x + r.w; xi++)
            put_glyph(buf, xi, yi, ' ', st);
}
TIMUI_API void timui_draw_hline(TimuiCellBuffer *buf, int x, int y, int w, TimuiStyle st){
    int i;
    if(!buf || w <= 0) return;
    /* Z9: clamp the run to the buffer so an extreme width can't overflow x+i or
     * spin the loop ~INT_MAX times (put_glyph already bounds-checks each cell,
     * so this is about loop bounds + UB, not write safety — same as draw_fill). */
    if(x < 0){ w += x; x = 0; }
    if(x >= buf->w || w <= 0) return;
    if(w > buf->w - x) w = buf->w - x;
    for(i = 0; i < w; i++) put_glyph(buf, x + i, y, 0x2500, st);
}
TIMUI_API void timui_draw_vline(TimuiCellBuffer *buf, int x, int y, int h, TimuiStyle st){
    int i;
    if(!buf || h <= 0) return;
    if(y < 0){ h += y; y = 0; }                 /* Z9: clamp — see draw_hline */
    if(y >= buf->h || h <= 0) return;
    if(h > buf->h - y) h = buf->h - y;
    for(i = 0; i < h; i++) put_glyph(buf, x, y + i, 0x2502, st);
}
TIMUI_API void timui_draw_box(TimuiCellBuffer *buf, TimuiRect r, uint32_t border_flags, TimuiStyle st){
    uint32_t horiz, vert, tl, tr, bl, br;
    int i;
    if(!buf) return;
    /* Z9: clamp the rect to the buffer first, mirroring draw_fill — kills the
     * r.x+r.w-1 signed-overflow UB and the ~INT_MAX edge loops on extreme
     * geometry; the box is clipped to the viewport (borders at the edge). */
    r = rect_clamp_buf(buf, r);
    if(r.w < 2 || r.h < 2) return;
    if(border_flags & TIMUI_BORDER_DOUBLE){ horiz=0x2550; vert=0x2551; tl=0x2554; tr=0x2557; bl=0x255A; br=0x255D; }
    else if(border_flags & TIMUI_BORDER_ASCII){ horiz='-'; vert='|'; tl='+'; tr='+'; bl='+'; br='+'; }
    else if(border_flags & TIMUI_BORDER_ROUND){ horiz=0x2500; vert=0x2502; tl=0x256D; tr=0x256E; bl=0x2570; br=0x256F; }
    else { horiz=0x2500; vert=0x2502; tl=0x250C; tr=0x2510; bl=0x2514; br=0x2518; }  /* single */
    put_glyph(buf, r.x,               r.y,               tl, st);
    put_glyph(buf, r.x + r.w - 1,     r.y,               tr, st);
    put_glyph(buf, r.x,               r.y + r.h - 1,     bl, st);
    put_glyph(buf, r.x + r.w - 1,     r.y + r.h - 1,     br, st);
    for(i = 1; i < r.w - 1; i++){
        put_glyph(buf, r.x + i, r.y,           horiz, st);
        put_glyph(buf, r.x + i, r.y + r.h - 1, horiz, st);
    }
    for(i = 1; i < r.h - 1; i++){
        put_glyph(buf, r.x,           r.y + i, vert, st);
        put_glyph(buf, r.x + r.w - 1, r.y + i, vert, st);
    }
}

/* ---- diff renderer ---------------------------------------------------- *
 * Emits the minimal terminal update for changed cells: cursor positioning
 * (CUP), truecolour SGR (only when the style changes), and the UTF-8 glyph.
 * No stdio: integers are formatted by hand. */
static int fmt_uint(char *buf, unsigned v){
    char tmp[16];
    int n = 0, i;
    if(v == 0){ buf[0] = '0'; return 1; }
    while(v){ tmp[n++] = (char)('0' + v % 10); v /= 10; }
    for(i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    return n;
}
static void r_emit(TimuiTransport *t, const char *s, size_t n){ if(t && t->write) (void)t->write(t, s, n); }
#define R_EMIT(t, lit) r_emit((t), (lit), sizeof(lit) - 1)
static void emit_osc_string_sanitized(TimuiTransport *t, const char *s){
    size_t i = 0, len;
    if(!s) return;
    len = strlen(s);
    while(i < len){
        uint32_t cp = 0;
        int adv = timui_utf8_decode(s + i, len - i, &cp);
        char out[4];
        int n;
        if(adv <= 0){ cp = 0xFFFDu; adv = 1; }
        if(cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)){
            i += (size_t)adv;
            continue;
        }
        n = timui_utf8_encode_(cp, out);
        if(n > 0) r_emit(t, out, (size_t)n);
        i += (size_t)adv;
    }
}
/* TIMUI_COLOR_ANSI | n: the terminal's own palette, classic codes first. */
static void emit_indexed(TimuiTransport *t, int bg, uint32_t c){
    char buf[16];
    unsigned idx = c & 0xFFu;
    int n = 0;
    buf[n++] = 0x1b; buf[n++] = '[';
    if(idx < 8){
        n += fmt_uint(buf + n, (bg ? 40u : 30u) + idx);
    }else if(idx < 16){
        n += fmt_uint(buf + n, (bg ? 100u : 90u) + idx - 8);
    }else{
        buf[n++] = (char)(bg ? '4' : '3'); buf[n++] = '8';
        buf[n++] = ';'; buf[n++] = '5'; buf[n++] = ';';
        n += fmt_uint(buf + n, idx);
    }
    buf[n++] = 'm';
    r_emit(t, buf, (size_t)n);
}
static void emit_truecolor(TimuiTransport *t, int bg, uint32_t rgb){
    char buf[40];
    int n = 0;
    buf[n++] = 0x1b; buf[n++] = '[';
    buf[n++] = (char)(bg ? '4' : '3'); buf[n++] = '8'; buf[n++] = ';'; buf[n++] = '2'; buf[n++] = ';';
    n += fmt_uint(buf + n, (rgb >> 16) & 0xff); buf[n++] = ';';
    n += fmt_uint(buf + n, (rgb >> 8) & 0xff);  buf[n++] = ';';
    n += fmt_uint(buf + n, rgb & 0xff);         buf[n++] = 'm';
    r_emit(t, buf, (size_t)n);
}
static void emit_cup(TimuiTransport *t, int x, int y){
    char buf[32];
    int n = 0;
    buf[n++] = 0x1b; buf[n++] = '[';
    n += fmt_uint(buf + n, (unsigned)(y + 1)); buf[n++] = ';';
    n += fmt_uint(buf + n, (unsigned)(x + 1)); buf[n++] = 'H';
    r_emit(t, buf, (size_t)n);
}
/* A glyph whose advance the terminal decides: an emoji base that U+FE0F
 * selects. */
static int glyph_uncertain_(const TimuiCell *c){
    int i;
    if(!c->codepoint || !timui_emoji_vs_base_(c->codepoint)) return 0;
    for(i = 0; i < TIMUI_CELL_COMBINING_MAX; i++)
        if(c->combining[i] == 0xFE0F) return 1;
    return 0;
}
/* The cursor to the 0-based column @x of its row. */
static void emit_cha_(TimuiTransport *t, int x){
    char buf[16];
    int n = 0;
    buf[n++] = 0x1b; buf[n++] = '[';
    n += fmt_uint(buf + n, (unsigned)(x + 1));
    buf[n++] = 'G';
    r_emit(t, buf, (size_t)n);
}
/* Before a glyph of uncertain advance: its column, absolutely. */
static void glyph_before_(TimuiTransport *t, const TimuiCell *c, int x){
    if(glyph_uncertain_(c)) emit_cha_(t, x);
}
/* After it: the first time, a question for the cursor, whose reply is the
 * advance; then the next column absolutely, wherever the terminal left the
 * cursor. Returns 1 for such a glyph. */
static int glyph_after_(TimuiTransport *t, const TimuiCell *c, int x){
    if(!glyph_uncertain_(c)) return 0;
    if(timui_glyph_ask_(c->codepoint)){
        R_EMIT(t, "\x1b[6n");
        timui_cpr_expect(c->codepoint, x);
    }
    emit_cha_(t, x + (c->width >= 2 ? 2 : 1));
    return 1;
}

/* Write the marks that belong to a cell, after its base character. */
static void emit_combining_(TimuiTransport *t, const TimuiCell *c){
    char gb[4];
    int i, gn;
    if(!c->codepoint) return;
    for(i = 0; i < TIMUI_CELL_COMBINING_MAX; i++){
        if(!c->combining[i]) continue;
        gn = timui_utf8_encode_(c->combining[i], gb);
        r_emit(t, gb, (size_t)gn);
    }
}
static void emit_sgr(TimuiTransport *t, TimuiRenderer *r, const TimuiCell *c){
    if((int)c->fg == r->last_fg && (int)c->bg == r->last_bg && (int)c->attrs == r->last_attrs) return;
    R_EMIT(t, "\x1b[0m");                 /* reset, then re-apply the full style */
    if(c->fg != TIMUI_COLOR_DEFAULT){
        if(c->fg & TIMUI_COLOR_ANSI) emit_indexed(t, 0, c->fg);
        else emit_truecolor(t, 0, c->fg);   /* ADR 0001: 0x000000 is black */
    }
    if(c->bg != TIMUI_COLOR_DEFAULT){
        if(c->bg & TIMUI_COLOR_ANSI) emit_indexed(t, 1, c->bg);
        else emit_truecolor(t, 1, c->bg);
    }
    if(c->attrs & TIMUI_ATTR_BOLD)      R_EMIT(t, "\x1b[1m");
    if(c->attrs & TIMUI_ATTR_DIM)       R_EMIT(t, "\x1b[2m");
    if(c->attrs & TIMUI_ATTR_ITALIC)    R_EMIT(t, "\x1b[3m");
    if(c->attrs & TIMUI_ATTR_UNDERLINE) R_EMIT(t, "\x1b[4m");
    if(c->attrs & TIMUI_ATTR_BLINK)     R_EMIT(t, "\x1b[5m");
    if(c->attrs & TIMUI_ATTR_REVERSE)   R_EMIT(t, "\x1b[7m");
    if(c->attrs & TIMUI_ATTR_STRIKE)    R_EMIT(t, "\x1b[9m");
    r->last_fg = (int)c->fg;
    r->last_bg = (int)c->bg;
    r->last_attrs = (int)c->attrs;
}
/* OSC 8 hyperlink: ESC]8;;<uri>ESC\\ to open, ESC]8;;ESC\\ to close. */
static void emit_osc8(TimuiTransport *t, const char *uri){
    R_EMIT(t, "\x1b]8;;");
    if(uri) emit_osc_string_sanitized(t, uri);
    R_EMIT(t, "\x1b\\");
}
TIMUI_API void timui_renderer_reset(TimuiRenderer *r){
    if(!r) return;
    r->last_x = -1; r->last_y = -1;
    r->last_fg = -1; r->last_bg = -1; r->last_attrs = -1;
    r->last_link = 0;
    r->have_last_link = 0;
    r->last_link_uri = NULL;
}
/* Resolve a cell's hyperlink id to its URI in the buffer (NULL if none / OOR).
 * An unshared buffer makes its ids again each frame, so the renderer compares
 * URIs, not ids, to catch a same-id-different-URI change. */
static const char *cell_link_uri(const TimuiCellBuffer *buf, uint32_t id){
    return timui_hyperlink_uri(buf, id);
}
static int uri_eq(const char *a, const char *b){
    if(a == b) return 1;
    if(!a || !b) return 0;
    return strcmp(a, b) == 0;
}
/* Open, change or close the OSC 8 link so that it is the link of @c. */
static void link_follow_(TimuiTransport *t, TimuiRenderer *r,
                         const TimuiCellBuffer *buf, const TimuiCell *c){
    const char *curi = cell_link_uri(buf, c->hyperlink_id);
    int want = curi != NULL;
    if(want != r->have_last_link || (want && !uri_eq(curi, r->last_link_uri))){
        emit_osc8(t, curi);
        r->last_link = (int)c->hyperlink_id;
        r->have_last_link = want;
        r->last_link_uri = curi;
    }
}
/* Close an open link: nothing after it is linked. */
static void link_close_(TimuiTransport *t, TimuiRenderer *r){
    if(!r->have_last_link) return;
    emit_osc8(t, NULL);
    r->last_link = 0;
    r->have_last_link = 0;
    r->last_link_uri = NULL;
}
static uint32_t render_safe_cp(uint32_t cp){
    if(cp == 0) return ' ';
    if(cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)) return ' ';
    if(cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0xFFFDu;
    return cp;
}
TIMUI_API void timui_render_diff(TimuiTransport *t, const TimuiCellBuffer *prev,
                                 const TimuiCellBuffer *curr, TimuiRenderer *r){
    int x, y, w, h;
    if(!t || !prev || !curr || !r) return;
    w = prev->w < curr->w ? prev->w : curr->w;
    h = prev->h < curr->h ? prev->h : curr->h;
    for(y = 0; y < h; y++){
        for(x = 0; x < w; x++){
            const TimuiCell *pc = &prev->cells[(size_t)y * prev->w + x];
            const TimuiCell *cc = &curr->cells[(size_t)y * curr->w + x];
            char gb[4];
            int gn;
            /* A wide glyph's continuation cell is owned by its lead cell
             * (which carries width 2 and advances the cursor two columns).
             * Never emit it — line 336 would render codepoint 0 as a space,
             * clobbering the right half of a just-drawn wide glyph. */
            if(cc->flags & TIMUI_CELL_CONTINUATION) continue;
            if(pc->codepoint == cc->codepoint &&
               memcmp(pc->combining, cc->combining,
                      sizeof pc->combining) == 0 && pc->fg == cc->fg &&
               pc->bg == cc->bg && pc->attrs == cc->attrs &&
               pc->width == cc->width &&
               (pc->flags & TIMUI_CELL_CONTINUATION) == (cc->flags & TIMUI_CELL_CONTINUATION) &&
               uri_eq(cell_link_uri(prev, pc->hyperlink_id), cell_link_uri(curr, cc->hyperlink_id))) continue;
            if(r->last_x != x || r->last_y != y) emit_cup(t, x, y);
            emit_sgr(t, r, cc);
            /* OSC 8 on a link-state change (open/close) or a URI change. */
            link_follow_(t, r, curr, cc);
            glyph_before_(t, cc, x);
            gn = timui_utf8_encode_(render_safe_cp(cc->codepoint), gb);
            r_emit(t, gb, (size_t)gn);
            emit_combining_(t, cc);
            (void)glyph_after_(t, cc, x);
            r->last_x = x + (cc->width >= 2 ? 2 : 1);   /* wide glyph advances cursor by 2 */
            r->last_y = y;
        }
    }
    link_close_(t, r);
    if(t->flush) t->flush(t);
}
/* ---- inline band mode --------------------------------------------------- *
 * Full repaint of a small band anchored at the physical cursor (see the
 * contract in timui.h). No CUP: everything is relative -- "\r", line feeds
 * and a final cursor-up -- because the band's absolute row on the normal
 * screen is unknown and may change as commits scroll the terminal. */
static int inline_row_end_(const TimuiCellBuffer *buf, int y){
    int x;
    for(x = buf->w; x > 0; x--){
        const TimuiCell *c = &buf->cells[(size_t)y * buf->w + (x - 1)];
        if(c->flags & TIMUI_CELL_CONTINUATION) return x;   /* keep the wide pair */
        if(c->codepoint != 0 && c->codepoint != ' ') return x;
        if(c->fg != TIMUI_COLOR_DEFAULT || c->bg != TIMUI_COLOR_DEFAULT ||
           c->attrs != 0) return x;                        /* styled blank shows */
    }
    return 0;
}
TIMUI_API void timui_inline_paint(TimuiTransport *t, const TimuiCellBuffer *buf){
    TimuiRenderer r;
    int x, y;
    if(!t || !buf || !buf->cells || buf->w <= 0 || buf->h <= 0) return;
    timui_renderer_reset(&r);
    /* Overwrite in place: each row is EL-cleared (with the style closed --
     * BCE terminals fill an EL with the CURRENT background) and rewritten.
     * NEVER erase-down here: blanking the band before repainting it is a
     * visible flash on every streaming tick. When the screen below the
     * anchor is untrusted (first paint, ^L, resume) the CALLER erases once
     * before this runs (timui_end's trust protocol). */
    R_EMIT(t, "\x1b[0m\r");                      /* close style, home column */
    for(y = 0; y < buf->h; y++){
        int end = inline_row_end_(buf, y);
        /* close the style before the row break: the LF may scroll the
         * screen, and BCE terminals fill the revealed line with the CURRENT
         * background -- an open row background would bleed into it */
        if(y > 0){
            link_close_(t, &r);                  /* a link ends with its row */
            R_EMIT(t, "\x1b[0m\r\n");            /* LF at the bottom row scrolls */
            timui_renderer_reset(&r);
        }
        R_EMIT(t, "\x1b[K");                     /* clear, then rewrite the row */
        for(x = 0; x < end; x++){
            const TimuiCell *c = &buf->cells[(size_t)y * buf->w + x];
            char gb[4];
            int gn;
            if(c->flags & TIMUI_CELL_CONTINUATION) continue;   /* wide glyph tail */
            emit_sgr(t, &r, c);
            link_follow_(t, &r, buf, c);
            glyph_before_(t, c, x);
            gn = timui_utf8_encode_(render_safe_cp(c->codepoint), gb);
            r_emit(t, gb, (size_t)gn);
            emit_combining_(t, c);
            (void)glyph_after_(t, c, x);
        }
    }
    link_close_(t, &r);
    R_EMIT(t, "\x1b[0m\r");                      /* reset so commits stay clean */
    if(buf->h > 1){                              /* re-home to the band anchor */
        char nb[16];
        int n = 0;
        nb[n++] = 0x1b; nb[n++] = '[';
        n += fmt_uint(nb + n, (unsigned)(buf->h - 1));
        nb[n++] = 'A';
        r_emit(t, nb, (size_t)n);
    }
    if(t->flush) t->flush(t);
}
/* Row-diff repaint (see timui.h): rewrite only changed rows, in place. The
 * cursor starts and ends at the band anchor; movement is CUD/CUU + "\r"
 * only, and each rewritten row is cleared to EOL with EL after its content
 * -- the band is never erased wholesale, so unchanged rows cannot flicker. */
static void inline_move_rows_(TimuiTransport *t, int delta, char dir){
    char nb[16];
    int n = 0;
    if(delta <= 0) return;
    nb[n++] = 0x1b; nb[n++] = '[';
    n += fmt_uint(nb + n, (unsigned)delta);
    nb[n++] = dir;
    r_emit(t, nb, (size_t)n);
}
TIMUI_API void timui_inline_paint_diff(TimuiTransport *t,
                                       const TimuiCellBuffer *prev,
                                       const TimuiCellBuffer *curr){
    TimuiRenderer r;
    int x, y, cur_row = 0, any = 0;
    if(!t || !prev || !curr || !prev->cells || !curr->cells) return;
    if(prev->w != curr->w || prev->h != curr->h) return;   /* band moved: full repaint owns it */
    if(curr->w <= 0 || curr->h <= 0) return;
    timui_renderer_reset(&r);
    for(y = 0; y < curr->h; y++){
        const TimuiCell *pr = &prev->cells[(size_t)y * prev->w];
        const TimuiCell *cr = &curr->cells[(size_t)y * curr->w];
        int first = -1, last = -1;
        /* span diff: only the run [first, last] of changed cells is emitted.
         * The unchanged suffix stays on screen untouched, so no EL is needed:
         * cells that BECAME blank are inside the span and rewritten as
         * spaces. A keystroke appended to an input costs one glyph. */
        for(x = 0; x < curr->w; x++){
            if(memcmp(&pr[x], &cr[x], sizeof(TimuiCell)) != 0){
                if(first < 0) first = x;
                last = x;
            }
        }
        if(first < 0) continue;
        /* never start on a wide glyph's continuation: back up to its lead */
        if(first > 0 && (cr[first].flags & TIMUI_CELL_CONTINUATION)) first--;
        any = 1;
        inline_move_rows_(t, y - cur_row, 'B');
        cur_row = y;
        R_EMIT(t, "\r");
        inline_move_rows_(t, first, 'C');        /* skip the unchanged prefix */
        for(x = first; x <= last; x++){
            const TimuiCell *c = &cr[x];
            char gb[4];
            int gn;
            if(c->flags & TIMUI_CELL_CONTINUATION) continue;   /* wide glyph tail */
            emit_sgr(t, &r, c);
            link_follow_(t, &r, curr, c);
            glyph_before_(t, c, x);
            gn = timui_utf8_encode_(render_safe_cp(c->codepoint), gb);
            r_emit(t, gb, (size_t)gn);
            emit_combining_(t, c);
            (void)glyph_after_(t, c, x);
        }
        link_close_(t, &r);
        R_EMIT(t, "\x1b[0m");                    /* leave SGR clean for commits */
        timui_renderer_reset(&r);                /* the reset voided SGR state */
    }
    if(!any) return;
    inline_move_rows_(t, cur_row, 'A');          /* back to the band anchor */
    R_EMIT(t, "\r");
    if(t->flush) t->flush(t);
}

/* Scroll finished lines out of the band into native scrollback. Embedded
 * '\n' separates lines. Each line OVERWRITES a band row in place -- written,
 * style-closed, EL-cleared to remove any residue of the old row, then
 * "\r\n" -- so the band is never blanked wholesale (that flash was the
 * streaming flicker). A rendered reverse-card row already carries a bare EL
 * under its active background; do not erase it again after reset or the
 * second erase replaces that fill with the default background. The following
 * band repaint (same flush) rewrites the rows below. */
TIMUI_API void timui_inline_commit_emit(TimuiTransport *t, TimuiStr text){
    size_t i = 0;
    if(!t || !text.ptr || text.len == 0) return;
    R_EMIT(t, "\x1b[0m\r");                      /* style closed, column 0 */
    while(i < text.len){
        size_t start = i;
        size_t row_len;
        int structural_fill;
        while(i < text.len && text.ptr[i] != '\n') i++;
        row_len = i - start;
        structural_fill = memmem(text.ptr + start, row_len, "\x1b[K", 3)
                          != NULL;
        r_emit(t, text.ptr + start, row_len);
        if(structural_fill)
            R_EMIT(t, "\x1b[0m\r\n");
        else
            R_EMIT(t, "\x1b[0m\x1b[K\r\n");
        if(i < text.len) i++;                    /* skip the separator */
    }
    if(t->flush) t->flush(t);
}

TIMUI_API void timui_render_cursor(TimuiTransport *t, int x, int y, int visible){
    if(!t) return;
    if(visible){
        if(x >= 0 && y >= 0 && x < INT_MAX && y < INT_MAX) emit_cup(t, x, y);
        R_EMIT(t, "\x1b[?25h");
    } else {
        R_EMIT(t, "\x1b[?25l");
    }
}

/* ---- style/theme system ----------------------------------------------- */
static TimuiStyle th_mk(uint32_t fg, uint32_t bg){
    TimuiStyle s; s.fg = fg; s.bg = bg; s.attrs = 0; return s;
}
TIMUI_API TimuiTheme timui_theme_builtin(TimuiBuiltinTheme t){
    TimuiTheme th;
    int i;
    /* default (MONO): white-on-black */
    for(i = 0; i < TIMUI_SLOT_COUNT; i++){ th.slots[i].fg = 0xFFFFFF; th.slots[i].bg = 0x000000; th.slots[i].attrs = 0; }
    if(t == TIMUI_THEME_DOS_BLUE){
        uint32_t blue = 0x0000AA, white = 0xFFFFFF, cyan = 0x00FFFF, gray = 0xAAAAAA;
        th.slots[TIMUI_SLOT_TEXT]          = th_mk(white, blue);
        th.slots[TIMUI_SLOT_TEXT_DIM]      = th_mk(gray,  blue);
        th.slots[TIMUI_SLOT_PANEL]         = th_mk(white, blue);
        th.slots[TIMUI_SLOT_PANEL_TITLE]   = th_mk(cyan,  blue);
        th.slots[TIMUI_SLOT_BORDER]        = th_mk(white, blue);
        th.slots[TIMUI_SLOT_BUTTON]        = th_mk(0x000000, gray);
        th.slots[TIMUI_SLOT_BUTTON_HOVERED]= th_mk(0x000000, 0xDDDDDD);
        th.slots[TIMUI_SLOT_BUTTON_FOCUSED]= th_mk(white, 0x555555);
        th.slots[TIMUI_SLOT_BUTTON_ACTIVE] = th_mk(0x000000, white);
        th.slots[TIMUI_SLOT_INPUT]         = th_mk(white, 0x000000);
        th.slots[TIMUI_SLOT_INPUT_FOCUSED] = th_mk(white, 0x333333);
        th.slots[TIMUI_SLOT_SELECTION]     = th_mk(white, 0x5555FF);
        th.slots[TIMUI_SLOT_MENU]          = th_mk(white, blue);
        th.slots[TIMUI_SLOT_MENU_ACTIVE]   = th_mk(0x000000, gray);
        th.slots[TIMUI_SLOT_STATUS]        = th_mk(white, 0x000055);
        th.slots[TIMUI_SLOT_ERROR]         = th_mk(0xFF5555, blue);
        th.slots[TIMUI_SLOT_WARNING]       = th_mk(0xFFFF55, blue);
        th.slots[TIMUI_SLOT_SUCCESS]       = th_mk(0x55FF55, blue);
    } else if(t == TIMUI_THEME_DOS_GRAY){
        uint32_t gray = 0xAAAAAA, black = 0x000000, white = 0xFFFFFF;
        th.slots[TIMUI_SLOT_TEXT]          = th_mk(black, gray);
        th.slots[TIMUI_SLOT_TEXT_DIM]      = th_mk(0x555555, gray);
        th.slots[TIMUI_SLOT_PANEL]         = th_mk(black, gray);
        th.slots[TIMUI_SLOT_PANEL_TITLE]   = th_mk(white, 0x555555);
        th.slots[TIMUI_SLOT_BORDER]        = th_mk(black, gray);
        th.slots[TIMUI_SLOT_BUTTON]        = th_mk(black, white);
        th.slots[TIMUI_SLOT_BUTTON_HOVERED]= th_mk(black, 0xDDDDDD);
        th.slots[TIMUI_SLOT_BUTTON_FOCUSED]= th_mk(white, 0x555555);
        th.slots[TIMUI_SLOT_BUTTON_ACTIVE] = th_mk(white, black);   /* G13: pressed = inverted (was == BUTTON) */
        th.slots[TIMUI_SLOT_INPUT]         = th_mk(black, white);
        th.slots[TIMUI_SLOT_INPUT_FOCUSED] = th_mk(white, 0x555555);
        th.slots[TIMUI_SLOT_STATUS]        = th_mk(white, 0x555555);
        th.slots[TIMUI_SLOT_ERROR]         = th_mk(white, 0xAA0000);
        th.slots[TIMUI_SLOT_WARNING]       = th_mk(black, 0xAAAA00);
        th.slots[TIMUI_SLOT_SUCCESS]       = th_mk(black, 0x00AA00);
        th.slots[TIMUI_SLOT_SELECTION]     = th_mk(white, 0x555555);
        th.slots[TIMUI_SLOT_MENU]          = th_mk(black, 0xCCCCCC);
        th.slots[TIMUI_SLOT_MENU_ACTIVE]   = th_mk(black, white);
    } else if(t == TIMUI_THEME_MODERN_DARK){
        uint32_t bg = 0x1E1E2E, fg = 0xCDD6F4, accent = 0x89B4FA;
        for(i = 0; i < TIMUI_SLOT_COUNT; i++){ th.slots[i].fg = fg; th.slots[i].bg = bg; }
        th.slots[TIMUI_SLOT_TEXT_DIM]      = th_mk(0x9399B2, bg);        /* G13: dimmer than body */
        th.slots[TIMUI_SLOT_PANEL_TITLE]   = th_mk(accent, bg);
        th.slots[TIMUI_SLOT_BORDER]        = th_mk(0x585B70, bg);
        th.slots[TIMUI_SLOT_BUTTON]        = th_mk(fg, 0x313244);
        th.slots[TIMUI_SLOT_BUTTON_HOVERED]= th_mk(fg, 0x45475A);
        th.slots[TIMUI_SLOT_BUTTON_FOCUSED]= th_mk(0x1E1E2E, accent);
        th.slots[TIMUI_SLOT_BUTTON_ACTIVE] = th_mk(0x1E1E2E, 0xB4BEFE);  /* G13: brighter than focus */
        th.slots[TIMUI_SLOT_INPUT]         = th_mk(fg, 0x313244);
        th.slots[TIMUI_SLOT_INPUT_FOCUSED] = th_mk(fg, 0x45475A);
        th.slots[TIMUI_SLOT_SELECTION]     = th_mk(0x1E1E2E, accent);
        th.slots[TIMUI_SLOT_MENU]          = th_mk(fg, 0x313244);        /* G13: menu-bar surface */
        th.slots[TIMUI_SLOT_MENU_ACTIVE]   = th_mk(0x1E1E2E, accent);    /* G13: highlighted item */
        th.slots[TIMUI_SLOT_STATUS]        = th_mk(fg, 0x45475A);        /* G13: status-bar surface */
        th.slots[TIMUI_SLOT_ERROR]         = th_mk(0xF38BA8, bg);
        th.slots[TIMUI_SLOT_WARNING]       = th_mk(0xFAB387, bg);
        th.slots[TIMUI_SLOT_SUCCESS]       = th_mk(0xA6E3A1, bg);
    }
    else if(t == TIMUI_THEME_MODERN_LIGHT){
        uint32_t bg = 0xFFFFFF, fg = 0x2E2E2E, accent = 0x0066CC;
        for(i = 0; i < TIMUI_SLOT_COUNT; i++){ th.slots[i].fg = fg; th.slots[i].bg = bg; }
        th.slots[TIMUI_SLOT_TEXT_DIM]      = th_mk(0x777777, bg);        /* G13: dimmer than body */
        th.slots[TIMUI_SLOT_PANEL_TITLE]   = th_mk(accent, bg);
        th.slots[TIMUI_SLOT_BORDER]        = th_mk(0xCCCCCC, bg);
        th.slots[TIMUI_SLOT_BUTTON]        = th_mk(fg, 0xE0E0E0);
        th.slots[TIMUI_SLOT_BUTTON_HOVERED]= th_mk(fg, 0xD0D0D0);
        th.slots[TIMUI_SLOT_BUTTON_FOCUSED]= th_mk(0xFFFFFF, accent);
        th.slots[TIMUI_SLOT_BUTTON_ACTIVE] = th_mk(0xFFFFFF, 0x004C99);  /* G13: darker than focus */
        th.slots[TIMUI_SLOT_INPUT]         = th_mk(fg, 0xF0F0F0);
        th.slots[TIMUI_SLOT_INPUT_FOCUSED] = th_mk(fg, 0xE0E0E0);
        th.slots[TIMUI_SLOT_SELECTION]     = th_mk(0xFFFFFF, accent);
        th.slots[TIMUI_SLOT_MENU]          = th_mk(fg, 0xF0F0F0);        /* G13: menu-bar surface */
        th.slots[TIMUI_SLOT_MENU_ACTIVE]   = th_mk(0xFFFFFF, accent);    /* G13: highlighted item */
        th.slots[TIMUI_SLOT_STATUS]        = th_mk(fg, 0xE0E0E0);        /* G13: status-bar surface */
        th.slots[TIMUI_SLOT_ERROR]         = th_mk(0xCC0000, bg);
        th.slots[TIMUI_SLOT_WARNING]       = th_mk(0xCC6600, bg);
        th.slots[TIMUI_SLOT_SUCCESS]       = th_mk(0x008800, bg);
    }
    else if(t == TIMUI_THEME_MONO){
        /* Monochrome: no colour to spend, so interactive state is conveyed with
         * SGR attributes (dim/bold/reverse) — the idiomatic mono-terminal cue,
         * emitted by emit_sgr. G13: every state slot stays visually distinct
         * from its resting base atop the white-on-black default set above. */
        th.slots[TIMUI_SLOT_TEXT_DIM].attrs       = TIMUI_ATTR_DIM;
        th.slots[TIMUI_SLOT_PANEL_TITLE].attrs    = TIMUI_ATTR_BOLD;
        th.slots[TIMUI_SLOT_BUTTON_FOCUSED].attrs = TIMUI_ATTR_BOLD;
        th.slots[TIMUI_SLOT_BUTTON_ACTIVE].attrs  = TIMUI_ATTR_REVERSE;
        th.slots[TIMUI_SLOT_SELECTION].attrs      = TIMUI_ATTR_REVERSE;
        th.slots[TIMUI_SLOT_MENU_ACTIVE].attrs    = TIMUI_ATTR_REVERSE;
        th.slots[TIMUI_SLOT_STATUS].attrs         = TIMUI_ATTR_REVERSE;
    }
    /* An out-of-range enum falls through to the white-on-black default above. */
    return th;
}
TIMUI_API TimuiStyle timui_theme_style(const TimuiTheme *th, TimuiStyleSlot slot){
    if(!th || slot < 0 || slot >= TIMUI_SLOT_COUNT){
        TimuiStyle z = {0, 0, 0};
        return z;
    }
    return th->slots[slot];
}
#undef R_EMIT   /* Z10: impl-only macro must not leak into the consumer TU */
