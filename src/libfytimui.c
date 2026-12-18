/*
 * libfytimui.c - lifecycle, host-owned loop, pane model.
 *
 * The vendored timui core is included here and nowhere in the public headers,
 * so no timui type or symbol reaches a consumer.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "libfytimui.h"

#include <libfytimui/libfytimui-layout.h>
#include "fytim_sgr.h"
#include "fytim_clip.h"
#include "timui.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#ifndef FYTIM_VERSION_STRING
#define FYTIM_VERSION_STRING "0.0.0"
#endif

/* The most text that the input line holds: a prompt that the user writes in an
 * editor, or pastes, can be pages long. */
#define FYTIM_INPUT_CAP    (256u << 10)
#define FYTIM_EVQ_CAP      16
#define FYTIM_HIST_DEFAULT 64
#define FYTIM_WORKBAND_DEFAULT 4  /* default max content rows per work-band */
#define FYTIM_PROMPT_MAX   6      /* rows the prompt band may grow to */

struct fytim_pane {
    struct fytim_pane *next;
    struct fytim      *owner;
    char              *title;
    enum fytim_pane_state state;

    /* Retained styled content. Appended bytes are parsed once, here, so a
     * repaint does not re-run the SGR parser over the whole pane. */
    struct fytim_sgr_parser sgr;
};

struct fytim_workpane;

struct fytim_workband {
    struct fytim_workband *next;
    struct fytim          *owner;
    char *content;                 /* live SGR-styled rows, '\n'-separated */
    char *commit;                  /* commits instead of content when set */
    char *top, *bottom;            /* optional chrome rows; "" draws a rule */
    int   max_rows;                /* content-row cap, >= 1 */
    /* committed while the transcript tail was streaming: the final render
     * stays on screen and the commit flushes -- in finish order -- when
     * the stream ends (interleaving would split the streaming reply) */
    int   finished;
    int   finish_seq;
    /* Set when this band draws a grid of cells instead of styled text. The
     * band node is what composes; the surface is what it holds. */
    struct fytim_surface *surface;
    /* Set when this band composes a pane of tiles instead of one screen. */
    struct fytim_workpane *pane;
    /* Set when this band IS a tile: the pane that composes it, which is also
     * the list it has to be unlinked from when it retires. */
    struct fytim_workpane *in_pane;
    /* Columns the tile was given at the last frame. A band of its own has
     * the width of the terminal and does not need telling; a tile has a
     * share of it, and a host that hard-wraps its rows has to know which. */
    int granted_cols;
    /* Where the tile sits in an explicit grid. A row of -1 means the host
     * placed nothing and the pane gives it the next free cell. */
    int cell_row, cell_col, cell_row_span, cell_col_span;
    /* The page slot the band is drawn in, or NULL. */
    char *slot_id;
};

/*
 * A grid of cells the host publishes. It rides on a work-band node, so
 * ordering, row granting and chrome are the band rules and not a second set
 * of them: a surface and a band shed rows the same way.
 */
struct fytim_surface {
    struct fytim_workband *wb;
    struct fytim          *owner;
    struct fytim_cell     *grid;   /* rows * cols, row-major */
    struct fytim_links    *links;  /* the URIs of the grid, made on demand */
    char *margin;                  /* chrome at the left of every row */
    uint32_t wash;                 /* ground under the program, or DEFAULT */
    int wash_mix;                  /* percent of the wash mixed into a colour */
    int rows, cols;
    int requested_rows;            /* layout request; 0 follows grid rows */
    int granted_cols;              /* columns the grid was given last frame */
    int cur_row, cur_col;
    bool cur_visible;
    int granted;                   /* content rows drawn at the last frame */
    int scroll_total, scroll_top;  /* what the HOST's scrollback holds */
    /* Where the tile was drawn at the last frame, so that a click can be
     * given to the thing under it. A column of -1 means the control was not
     * drawn, and a click there is a click on nothing. */
    int rect_x, rect_y, rect_w, rect_h;
    unsigned long rect_seq;         /* the frame that drew the rectangle */
    int bar_x, zoom_x, close_x, ctl_y;
    int bar_y, bar_h;               /* the rows of the bar, arrows included */
    int head_x, head_y, head_rows;  /* the head text at the last frame */
    /*
     * The page of the tile, or NULL rows: the lines the host rendered, its
     * regions, and the rows above and below its screen slot. The last frame
     * records where the rows above and below were drawn, for a click.
     */
    char *page_rows;
    struct fytim_page_region *page_regions;
    size_t page_nregions;
    int page_above, page_screen_h, page_below;
    int page_x, page_top_y, page_top_n, page_bottom_y, page_bottom_n;
    enum fytim_page_view page_view; /* what the tile page draws of itself */
    bool collapsed;                 /* the chrome alone, no screen rows */
};

/*
 * One region that tiles the screens it holds. It rides on a work-band node
 * for the same reason a surface does: the order, the row granting and the
 * shedding are the band rules, and a pane is not a second set of them.
 */
struct fytim_workpane {
    struct fytim_workband *wb;
    struct fytim          *owner;
    /*
     * The tiles are band nodes of their own, off the instance's list. A band
     * node is already either styled text or a grid of cells, and it already
     * carries the chrome and the row cap that go with one: a tile needs to be
     * nothing more than that, wherever it is composed.
     */
    struct fytim_workband *tiles;  /* oldest first */
    struct fytim_workband *zoom;   /* the tile that takes the pane, or NULL */
    char *sep;                     /* rule between adjacent columns */
    int columns;                   /* 0 selects the automatic grid */
    enum fytim_workpane_place place;
    int min_tile_cols;
    unsigned int controls;
    /* The explicit grid, or 0 x 0 for the arrangement the pane solves. */
    int grid_rows, grid_cols;
    int row_size[FYTIM_GRID_MAX];  /* cells, or 0 for an equal share */
    int col_size[FYTIM_GRID_MAX];
    bool hidden;                   /* no rows and no tiles drawn */
};

/* The columns of the mark of the selected popup row: the padding column
 * between the left frame and the label. */
#define COMP_MARK_COLS 1

/* One candidate: the line that taking it gives, and what the popup shows. */
struct comp_item {
    char *cand;
    char *label;   /* NULL shows the candidate */
    char *desc;    /* NULL for none */
};

struct fytim_completions {
    struct fytim *owner;
    /* candidates collected during the host callback; retained while
     * completion mode is active so Tab can keep cycling */
};

/* A key of a mode. */
struct fytim_key_binding {
    TimuiKey key;
    uint32_t cp;        /* the character of a key the table cannot name */
    uint32_t mods;      /* TIMUI_MOD_CTRL, TIMUI_MOD_ALT, TIMUI_MOD_SHIFT */
};

/* A sequence of one to FYTIM_CHORD_MAX keys. */
struct fytim_chord {
    struct fytim_key_binding keys[FYTIM_CHORD_MAX];
    int n;
};

/* A binding and its action; an empty action unbinds it in this mode. */
struct fytim_keymap_slot {
    struct fytim_chord seq;
    char text[FYTIM_BINDING_NAME_MAX + 1];
    char action[FYTIM_ACTION_NAME_MAX + 1];
};

/*
 * A sequence that a binding of the mode is, or starts. A key looks for its
 * sequence, the keys typed before it and itself, in one probe.
 */
struct fytim_chord_node {
    struct fytim_chord seq;
    bool has_action;                    /* a binding ends here */
    bool prefix;                        /* a longer binding starts here */
    char text[FYTIM_BINDING_NAME_MAX + 1];  /* the keys so far, as named */
    char action[FYTIM_ACTION_NAME_MAX + 1];
};

/* A named table of keys. What it does not bind is looked up in the parent. */
struct fytim_mode {
    char name[FYTIM_MODE_NAME_MAX + 1];
    struct fytim_mode *parent;          /* NULL for none; modes are never freed
                                         * before the library */
    struct fytim_keymap_slot *slots;
    size_t nslots;
    struct fytim_chord_node *nodes;     /* the sequences of @slots and their
                                         * prefixes */
    size_t nnodes;
    uint32_t *index;                    /* open-addressed hash of @nodes, each
                                         * entry a node number plus 1 */
    size_t index_mask;                  /* size of @index less 1, a power of 2 */
};


static int key_filter_(void *user, TimuiKey key, uint32_t cp, uint32_t mods);
static void osc_cb_(void *user, const char *ptr, size_t len);
static bool modes_init_(struct fytim *ft);
static void modes_free_(struct fytim *ft);
static void complete_leave(struct fytim *ft);
static void complete_seen(struct fytim *ft);

/*
 * Bytes of keys. The buffer grows; with @max set, a key past @max bytes is not
 * written. A paste of any length goes to a program whole.
 */
struct key_out {
    char *buf;
    size_t len, cap;
    size_t max;                    /* the bound, or 0 for none */
};

/* What the core takes back with timui_input_push(): its pushback buffer. */
#define FYTIM_HELD_MAX 512

struct fytim {
    Timui             *ui;
    struct fytim_pane *panes;      /* transcript is the head and is never closed */
    struct fytim_pane *transcript;
    bool               closed;
    bool               suspended;  /* terminal released to a child process */
    bool               mouse;      /* the grab the host asked for */
    bool               intr_signal; /* ^C is SIGINT, also as a key report */
    /* The right part of the header and its acts, from the first column of
     * the text; the acts are drawn at @header_right_x on @header_right_y of
     * the frame @header_right_seq. */
    char              *header_right;
    struct fytim_header_act *header_acts;
    size_t             header_nacts;
    int                header_right_x, header_right_y;
    unsigned long      header_right_seq;
    unsigned long      draw_seq;   /* the frame drawn last */
    int                out_fd;

    /*
     * A focus key typed while the prompt holds the keys changes who owns the
     * input after it. The rest of that frame is held, as bytes, and given
     * back to the next frame, which reads it for the new owner.
     */
    bool focus_hold;
    struct key_out held;
    bool held_lost;                /* input past the bound of @held */

    /* band chrome */
    char *header;
    int header_rows;               /* rows of the header band, text on the last */
    char *status[2];
    char *marker;
    char *prompt_edge;             /* column 0 of the prompt rows, or NULL */
    struct fytim_sgr_style prompt_style;
    bool prompt_style_set;
    uint32_t prompt_bg;            /* the prompt's ground, or DEFAULT */
    bool no_prompt;      /* nobody types here: draw no prompt band */
    struct fytim_sgr_style chrome_style[FYTIM_CHROME_STYLE_COUNT];
    bool chrome_style_set[FYTIM_CHROME_STYLE_COUNT];

    /* the transcript's live tail: the agent's streaming output, above
     * every work-band and below the scrollback. tail_streaming is the
     * EXPLICIT stream-in-progress signal: set by any tail update, cleared
     * only by fytim_tail_set(NULL) -- a freeze can empty the tail at a
     * block boundary with the stream still in flight. */
    char *tail;
    bool  tail_streaming;

    /* live work-bands, oldest first (nearest the transcript). Creation
     * order fixes the stacking only; bands commit in completion order. */
    struct fytim_workband *wbands;
    struct fytim_surface  *keys;   /* the surface the keys go to, or NULL */
    bool keys_pasting;             /* a paste to @keys goes on */
    /* The modes: tables of keys. @mode is the one the host selected; a
     * surface that holds the keys and an open popup select their own. */
    struct fytim_mode *modes[FYTIM_MODES_MAX];
    size_t nmodes;
    struct fytim_mode *mode;       /* never NULL once the library is open */
    struct fytim_mode *mode_completion, *mode_surface;
    /* The keys of a chord that has begun, in the mode that began it. */
    struct fytim_key_binding chord_keys[FYTIM_CHORD_MAX];
    int    chord_n;
    struct fytim_mode *chord_mode;
    uint64_t chord_time;           /* ms of the last key of the chord */
    unsigned chord_timeout_ms;
    char   chord_text[FYTIM_BINDING_NAME_MAX + 1];
    fytim_clock_fn clock_fn;
    void  *clock_user;
    /* The last press on a text region of the page, for a double click. */
    uint64_t dc_time;              /* ms of that press */
    int    dc_x, dc_y;             /* its cell */
    bool   dc_armed;               /* a press that a second one can pair with */
    int   wb_default_max;
    int   wb_finish_seq;

    /* prompt editor (library-owned; the host only reads/replaces) */
    char               input[FYTIM_INPUT_CAP];
    TimuiTextAreaState pst;

    /* history: Up/Ctrl-P .. Down/Ctrl-N with a preserved live draft */
    char **hist;
    int    hist_n, hist_cap, hist_max, hist_pos;
    char  *draft;

    /* completion */
    fytim_complete_fn complete_fn;
    void             *complete_user;
    struct fytim_completions comps;
    struct comp_item *comp;        /* retained while the popup is open */
    int    comp_n, comp_cap;
    int    comp_active, comp_idx, comp_top, comp_collecting;
    int    comp_rows_max;
    bool   comp_tab;               /* a Tab to act on once the editor ran */
    bool   pump_again;             /* the last frame left work for the next */
    int    idle_poll_ms;           /* wake-up of an idle UI, -1 for none */
    size_t comp_anchor;            /* byte offset of the completed word */
    bool   comp_anchor_set;
    char  *comp_query;             /* the line the candidates were asked for */
    char  *comp_missed;            /* the line that was asked for and had none */
    bool   comp_missed_tab;        /* ... by a Tab, not by an automatic popup */
    char  *comp_mark;              /* before the selected label, or NULL */
    bool   comp_auto;              /* open as the line is typed */
    bool   comp_seen_set;
    char   comp_seen[FYTIM_INPUT_CAP];   /* the line auto asked for last */
    /* The cell of the anchor, from the prompt drawn in frame comp_at_seq,
     * and the popup rectangle drawn in frame comp_rect_seq. */
    int    comp_ax, comp_ay;
    unsigned long comp_at_seq;
    struct fytim_rect comp_rect;
    int    comp_rect_row0;         /* screen row of the first candidate */
    unsigned long comp_rect_seq;

    /* event queue (FIFO); text ownership travels with the entry and parks
     * in ev_last after a pop, per the header's lifetime contract */
    struct fytim_event evq[FYTIM_EVQ_CAP];
    int    ev_head, ev_n;
    char  *ev_last;

    /* geometry */
    int term_w, term_h;
    int band_rows;
    int band_w;                    /* width the frame was last sized to */
    int pending_commit_rows;       /* rows committed since the last pump */
    /* running SGR state of the transcript stream, carried across commits */
    struct fytim_sgr_parser commit_sgr;
    /* the stream the terminal sees: committed text that reads on its ground */
    struct fytim_sgr_legible commit_legible;

    /* The page the host rendered. While it is set it is the live region, and
     * the band stack is not drawn. The rows and the region ids are owned. */
    bool   page_set;
    char  *page_rows;
    struct fytim_page_region *page_regions;
    size_t page_nregions;
    int    page_h;                 /* rows, or the lowest region bottom */

    /* The screen the instance stands on, and whether the host may write the
     * clipboard of the terminal (decision 0008). */
    enum fytim_screen screen;
    bool   clipboard;
    fytim_paste_fn paste_fn;       /* the host's filter of a paste, or NULL */
    void  *paste_user;
    bool   clipboard_read;
    struct fytim_clip clip;        /* the read of the clipboard in flight */
    /* A selection over a text region of the page, in cells of the region:
     * where the drag started and where it is now. @sel_id names the region,
     * which a later page may no longer hold. */
    char   sel_id[FYTIM_PAGE_ID_MAX + 1];
    bool   sel_dragging;
    bool   sel_shown;
    int    sel_row0, sel_col0, sel_row1, sel_col1;
};

const char *fytim_version_string(void)
{
    return FYTIM_VERSION_STRING;
}

const char *fytim_result_string(enum fytim_result r)
{
    switch(r){
        case FYTIM_OK:              return "ok";
        case FYTIM_ERR_INVALID:     return "invalid argument";
        case FYTIM_ERR_NOMEM:       return "out of memory";
        case FYTIM_ERR_IO:          return "I/O error";
        case FYTIM_ERR_CLOSED:      return "closed";
        case FYTIM_ERR_UNSUPPORTED: return "unsupported";
    }
    return "unknown error";
}

void fytim_cfg_default(struct fytim_cfg *cfg)
{
    if(!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->struct_size = sizeof *cfg;
    cfg->input_fd  = -1;
    cfg->output_fd = -1;
    cfg->mouse     = false;   /* selection and copy stay with the terminal */
    cfg->clipboard = false;
    cfg->clipboard_read = false;
    cfg->workband_rows = 0;   /* 0 selects the default */
    cfg->intr_signal   = false;
    cfg->screen        = FYTIM_SCREEN_INLINE;
    cfg->scheme_reports = false;
}

static struct fytim_pane *pane_new(struct fytim *ft, const char *title)
{
    struct fytim_pane *p = calloc(1, sizeof *p);
    if(!p) return NULL;
    p->owner = ft;
    p->state = FYTIM_PANE_RUNNING;
    fytim_sgr_init(&p->sgr);
    if(title){
        p->title = strdup(title);
        if(!p->title){ free(p); return NULL; }
    }
    return p;
}

static void pane_free(struct fytim_pane *p)
{
    if(!p) return;
    free(p->title);
    free(p);
}

struct fytim *fytim_create(const struct fytim_cfg *cfg)
{
    struct fytim_cfg defaults;
    struct fytim *ft;
    TimuiConfig tcfg = TIMUI_CONFIG_INIT;

    if(!cfg){
        fytim_cfg_default(&defaults);
        cfg = &defaults;
    }else if(cfg->struct_size != sizeof *cfg){
        return NULL;   /* built against a different header revision */
    }

    if(cfg->screen != FYTIM_SCREEN_INLINE && cfg->screen != FYTIM_SCREEN_ALT)
        return NULL;
    ft = calloc(1, sizeof *ft);
    if(!ft) return NULL;
    ft->held.max = FYTIM_HELD_MAX;

    tcfg.input_fd  = (cfg->input_fd  >= 0) ? cfg->input_fd  : STDIN_FILENO;
    tcfg.output_fd = (cfg->output_fd >= 0) ? cfg->output_fd : STDOUT_FILENO;
    tcfg.title     = cfg->title;
    /* The host owns poll(); timui must never block inside a pump. The band
     * lives on the normal screen (no alt screen), never grabs the mouse,
     * and the kitty keyboard protocol makes Shift+Enter distinguishable
     * (harmlessly ignored elsewhere). Synchronized output (DEC 2026) is
     * FORCED, not capability-gated: unsupporting terminals ignore the
     * private mode, supporting ones render each update atomically -- the
     * last line of defense against streaming flicker. */
    tcfg.flags |= TIMUI_FLAG_EXTERNAL_POLL | TIMUI_FLAG_HIDE_CURSOR |
                  TIMUI_FLAG_KITTY_KEYBOARD | TIMUI_FLAG_SYNC_OUTPUT |
                  TIMUI_FLAG_BRACKETED_PASTE;
    /* The alternate screen is the whole terminal, and the text on it is
     * selected with the mouse (decision 0008). */
    if(cfg->screen == FYTIM_SCREEN_ALT)
        tcfg.flags |= TIMUI_FLAG_ALT_SCREEN | TIMUI_FLAG_MOUSE |
                      TIMUI_FLAG_MOUSE_DRAG;
    else
        tcfg.flags |= TIMUI_FLAG_INLINE;
    if(cfg->intr_signal) tcfg.flags |= TIMUI_FLAG_INTR_SIGNAL;
    if(cfg->scheme_reports) tcfg.flags |= TIMUI_FLAG_SCHEME_EVENTS;
    /*
     * The grab is the host's call and it is not free: with it, selection and
     * copy stop being the terminal's. A host asks for it to give a work pane
     * its controls, and it lasts as long as this instance - the terminal
     * enables the mode at startup and leaves it at teardown.
     */
    if(cfg->mouse) tcfg.flags |= TIMUI_FLAG_MOUSE;
    ft->mouse = cfg->mouse;
    ft->intr_signal = cfg->intr_signal;
    ft->screen = cfg->screen;
    ft->clipboard = cfg->clipboard;
    ft->clipboard_read = cfg->clipboard_read;
    fytim_clip_init(&ft->clip);
    if(ft->screen == FYTIM_SCREEN_ALT) ft->mouse = true;

    ft->wb_default_max = (cfg->workband_rows > 0) ? cfg->workband_rows
                                                  : FYTIM_WORKBAND_DEFAULT;
    ft->hist_max  = FYTIM_HIST_DEFAULT;
    ft->comp_rows_max = FYTIM_COMPLETION_ROWS;
    ft->hist_pos  = 0;
    ft->out_fd    = tcfg.output_fd;
    ft->pst.text  = ft->input;
    ft->pst.cap   = sizeof ft->input;
    ft->comps.owner = ft;
    fytim_sgr_init(&ft->commit_sgr);
    fytim_sgr_legible_init(&ft->commit_legible);
    ft->term_w = 80;
    ft->term_h = 24;
    (void)timui_term_size(tcfg.output_fd, &ft->term_w, &ft->term_h);
    ft->prompt_bg = FYTIM_COLOR_DEFAULT;
    ft->header_rows = FYTIM_HEADER_ROWS;
    ft->band_rows = FYTIM_CHROME_ROWS + 1;   /* no work-bands yet: one spare
                                                transcript row keeps the full
                                                chrome (see wb_rows_total) */
    if(ft->band_rows > ft->term_h) ft->band_rows = ft->term_h;
    if(ft->screen == FYTIM_SCREEN_ALT) ft->band_rows = ft->term_h;
    ft->band_w = ft->term_w;
    tcfg.inline_rows = ft->band_rows;

    if(timui_open(&tcfg, &ft->ui) != TIMUI_OK){
        free(ft);
        return NULL;
    }
    timui_set_key_filter(ft->ui, key_filter_, ft);
    timui_set_osc_handler(ft->ui, osc_cb_, ft);

    ft->chord_timeout_ms = FYTIM_CHORD_TIMEOUT_MS;
    ft->idle_poll_ms = FYTIM_IDLE_POLL_MS;
    ft->transcript = pane_new(ft, NULL);
    if(!ft->transcript || !modes_init_(ft)){
        if(ft->transcript) pane_free(ft->transcript);
        modes_free_(ft);
        timui_close(ft->ui);
        free(ft);
        return NULL;
    }
    ft->panes = ft->transcript;
    return ft;
}

static void comp_free_candidates(struct fytim *ft)
{
    int i;
    for(i = 0; i < ft->comp_n; i++){
        free(ft->comp[i].cand);
        free(ft->comp[i].label);
        free(ft->comp[i].desc);
    }
    free(ft->comp);
    ft->comp = NULL;
    ft->comp_n = ft->comp_cap = 0;
}

/* Release one surface. The band or the pane that held it has let it go. */
static void regions_free(struct fytim_page_region *regions, size_t count)
{
    size_t i;

    for(i = 0; i < count; i++)
        free((char *)regions[i].id);
    free(regions);
}

static void surface_page_free(struct fytim_surface *sf)
{
    regions_free(sf->page_regions, sf->page_nregions);
    free(sf->page_rows);
    sf->page_rows = NULL;
    sf->page_regions = NULL;
    sf->page_nregions = 0;
    sf->page_above = sf->page_screen_h = sf->page_below = 0;
}

static void sf_free(struct fytim_surface *sf)
{
    if(!sf) return;
    if(sf->owner->keys == sf) sf->owner->keys = NULL;
    free(sf->grid);
    fytim_links_destroy(sf->links);
    free(sf->margin);
    surface_page_free(sf);
    free(sf);
}

static void page_free(struct fytim *ft);
static void surface_page_free(struct fytim_surface *sf);
static int tile_top_rows(const struct fytim_workband *t);
static int tile_bottom_rows(const struct fytim_workband *t);
static const char *rows_after(const char *text, int n);
static bool page_tile_act(struct fytim *ft, struct fytim_surface *sf, int x,
                          int y);
static bool page_id_valid(const char *id);
static void header_acts_free(struct fytim *ft);
static const char *page_region_at(const struct fytim *ft, int x, int y);

static void wb_free(struct fytim_workband *wb)
{
    if(!wb) return;
    if(wb->pane){
        /* The pane owns its tiles: a host handle can outlive neither. */
        struct fytim_workband *t, *tnext;
        for(t = wb->pane->tiles; t; t = tnext){
            tnext = t->next;
            t->in_pane = NULL;      /* the list is going with the pane */
            wb_free(t);
        }
        free(wb->pane->sep);
        free(wb->pane);
        wb->pane = NULL;
    }
    if(wb->surface){
        /* The band owns the surface once it is attached: the UI can outlive
         * the host's handle, and destroying the UI must free both. */
        sf_free(wb->surface);
        wb->surface = NULL;
    }
    free(wb->content);
    free(wb->commit);
    free(wb->top);
    free(wb->bottom);
    free(wb->slot_id);
    free(wb);
}

void fytim_destroy(struct fytim *ft)
{
    struct fytim_pane *p, *next;
    struct fytim_workband *wb, *wnext;
    int i;
    if(!ft) return;
    free(ft->held.buf);
    for(p = ft->panes; p; p = next){
        next = p->next;
        pane_free(p);
    }
    for(wb = ft->wbands; wb; wb = wnext){
        wnext = wb->next;
        wb_free(wb);
    }
    if(ft->ui) timui_close(ft->ui);
    page_free(ft);
    free(ft->header);
    free(ft->header_right);
    header_acts_free(ft);
    free(ft->status[0]);
    free(ft->status[1]);
    free(ft->marker);
    modes_free_(ft);
    free(ft->prompt_edge);
    free(ft->tail);
    for(i = 0; i < ft->hist_n; i++) free(ft->hist[i]);
    free(ft->hist);
    free(ft->draft);
    comp_free_candidates(ft);
    free(ft->comp_query);
    free(ft->comp_missed);
    free(ft->comp_mark);
    for(i = 0; i < ft->ev_n; i++)
        free((char *)ft->evq[(ft->ev_head + i) % FYTIM_EVQ_CAP].text);
    free(ft->ev_last);
    fytim_clip_fini(&ft->clip);
    free(ft);
}

bool fytim_mouse_enabled(const struct fytim *ft)
{
    return ft && ft->mouse;
}

static uint32_t caps_to_timui(unsigned int caps)
{
    uint32_t t = 0;

    if(caps & FYTIM_CAP_TRUECOLOR)      t |= TIMUI_CAP_TRUECOLOR;
    if(caps & FYTIM_CAP_SYNC_OUTPUT)    t |= TIMUI_CAP_SYNC_OUTPUT;
    if(caps & FYTIM_CAP_KITTY_KEYBOARD) t |= TIMUI_CAP_KITTY_KEYBOARD;
    if(caps & FYTIM_CAP_KITTY_GRAPHICS) t |= TIMUI_CAP_KITTY_GRAPHICS;
    if(caps & FYTIM_CAP_SIXEL_GRAPHICS) t |= TIMUI_CAP_SIXEL_GRAPHICS;
    return t;
}

enum fytim_result fytim_set_caps(struct fytim *ft, unsigned int on,
                                 unsigned int off)
{
    if(!ft || !ft->ui || ((on | off) & ~FYTIM_CAP_ALL))
        return FYTIM_ERR_INVALID;
    timui_set_caps(ft->ui, caps_to_timui(on), caps_to_timui(off));
    return FYTIM_OK;
}

bool fytim_truecolor(const struct fytim *ft)
{
    return ft && ft->ui && timui_caps_has(timui_caps(ft->ui),
                                          TIMUI_CAP_TRUECOLOR);
}

enum fytim_result fytim_size(const struct fytim *ft, int *w, int *h)
{
    if(!ft) return FYTIM_ERR_INVALID;
    if(w) *w = ft->term_w;
    if(h) *h = ft->term_h;
    return FYTIM_OK;
}

int fytim_poll_fd(const struct fytim *ft)
{
    return ft ? timui_poll_fd(ft->ui) : -1;
}

int fytim_poll_timeout_ms(const struct fytim *ft)
{
    int t, chord;

    if(!ft) return -1;
    if(ft->pump_again) return 0;
    t = timui_poll_timeout_ms(ft->ui);
    if(t < 0) t = ft->idle_poll_ms;
    /* A chord that nobody continues ends in a pump of its own. */
    chord = fytim_chord_remaining_ms(ft);
    if(chord >= 0 && (t < 0 || chord < t)) t = chord;
    return t;
}

struct fytim_pane *fytim_transcript(struct fytim *ft)
{
    return ft ? ft->transcript : NULL;
}

struct fytim_pane *fytim_pane_open(struct fytim *ft, const char *title)
{
    struct fytim_pane *p;
    if(!ft || ft->closed) return NULL;
    p = pane_new(ft, title);
    if(!p) return NULL;
    /* Append so pane order is stable and matches creation order. */
    {
        struct fytim_pane **tail = &ft->panes;
        while(*tail) tail = &(*tail)->next;
        *tail = p;
    }
    return p;
}

enum fytim_result fytim_pane_close(struct fytim_pane *p)
{
    struct fytim *ft;
    struct fytim_pane **link;

    if(!p || !p->owner) return FYTIM_ERR_INVALID;
    ft = p->owner;
    if(p == ft->transcript) return FYTIM_ERR_INVALID;   /* not closeable */

    for(link = &ft->panes; *link; link = &(*link)->next){
        if(*link == p){
            *link = p->next;
            pane_free(p);
            return FYTIM_OK;
        }
    }
    return FYTIM_ERR_INVALID;
}

enum fytim_result fytim_pane_set_title(struct fytim_pane *p, const char *title)
{
    char *dup;
    if(!p) return FYTIM_ERR_INVALID;
    dup = title ? strdup(title) : NULL;
    if(title && !dup) return FYTIM_ERR_NOMEM;
    free(p->title);
    p->title = dup;
    return FYTIM_OK;
}

enum fytim_result fytim_pane_set_state(struct fytim_pane *p, enum fytim_pane_state st)
{
    if(!p) return FYTIM_ERR_INVALID;
    switch(st){
        case FYTIM_PANE_RUNNING:
        case FYTIM_PANE_DONE:
        case FYTIM_PANE_FAILED:
        case FYTIM_PANE_CANCELLED:
            p->state = st;
            return FYTIM_OK;
    }
    return FYTIM_ERR_INVALID;
}

/* ---- small helpers ------------------------------------------------------ */

static enum fytim_result set_dup(char **slot, const char *s)
{
    char *dup = s ? strdup(s) : NULL;
    if(s && !dup) return FYTIM_ERR_NOMEM;
    free(*slot);
    *slot = dup;
    return FYTIM_OK;
}

static bool rendered_only(const char *buf, size_t len);

/* set_dup for rows that may carry SGR styling: same contract as content. */
static enum fytim_result set_dup_sgr(char **slot, const char *s)
{
    if(s && *s && !rendered_only(s, strlen(s))) return FYTIM_ERR_INVALID;
    return set_dup(slot, s);
}

/* Validate the SGR-only contract: styling escapes pass, anything the
 * compositor owns (cursor, erase, screen modes) is rejected. */
static bool sgr_only_run_(void *user, const char *text, size_t len,
                          const struct fytim_sgr_style *style)
{
    (void)user; (void)text; (void)len; (void)style;
    return true;
}
static bool rendered_only(const char *buf, size_t len)
{
    struct fytim_sgr_parser p;
    const char *el, *cur = buf;
    size_t left = len, chunk;

    fytim_sgr_init(&p);
    /*
     * libfymd4c reverse-card rows use bare EL as a structural fill while
     * their background SGR is active. It neither moves the cursor nor
     * addresses another row, and the inline transcript emitter consumes it
     * at the current row before advancing. Keep every other CSI/erase
     * sequence subject to the strict SGR/OSC-8 parser.
     */
    while(left > 0){
        el = memmem(cur, left, "\x1b[K", 3);
        chunk = el ? (size_t)(el - cur) : left;
        if(chunk)
            fytim_sgr_feed(&p, cur, chunk, sgr_only_run_, NULL);
        if(!el) break;
        cur = el + 3;
        left -= chunk + 3;
    }
    return !p.disallowed_seen;
}

/* ---- events ------------------------------------------------------------- */

static void ev_push(struct fytim *ft, enum fytim_event_type type,
                    char *owned_text, size_t text_len, int w, int h)
{
    struct fytim_event *ev;
    if(ft->ev_n == FYTIM_EVQ_CAP){        /* full: drop the oldest */
        free((char *)ft->evq[ft->ev_head].text);
        ft->ev_head = (ft->ev_head + 1) % FYTIM_EVQ_CAP;
        ft->ev_n--;
    }
    ev = &ft->evq[(ft->ev_head + ft->ev_n) % FYTIM_EVQ_CAP];
    memset(ev, 0, sizeof *ev);
    ev->type = type;
    ev->text = owned_text;
    ev->text_len = text_len;
    ev->width = w;
    ev->height = h;
    ft->ev_n++;
}

bool fytim_next_event(struct fytim *ft, struct fytim_event *out)
{
    if(!ft || !out || ft->ev_n == 0){
        if(out) memset(out, 0, sizeof *out);
        return false;
    }
    *out = ft->evq[ft->ev_head];
    ft->ev_head = (ft->ev_head + 1) % FYTIM_EVQ_CAP;
    ft->ev_n--;
    /* the text stays valid until the next pop or pump */
    free(ft->ev_last);
    ft->ev_last = (char *)out->text;
    return true;
}

/* ---- band content ------------------------------------------------------- */

/* Committed lines land in scrollback each ending in a hard SGR reset, but
 * libfymd4c opens a style once and relies on carry-over across '\n' (a
 * fenced block body is one leading escape). Re-open the running state at
 * every row start so the carry survives the per-row reset. Returns a
 * malloc'd normalized copy with *out_len set, or NULL when the input needs
 * no rewriting (single row, or no carried state at any row break). */
/* State-tracking feed only: runs are discarded (feed treats a NULL cb as
 * a no-op, so an explicit sink is needed). */
static bool sgr_sink_(void *user, const char *text, size_t len,
                      const struct fytim_sgr_style *style)
{
    (void)user; (void)text; (void)len; (void)style;
    return true;
}

static char *sgr_rowsafe(struct fytim_sgr_parser *p, const char *buf,
                         size_t len, size_t *out_len)
{
    char seq[64], *out = NULL, *grown;
    size_t cap = 0, o = 0, start = 0, in_done = 0, i, n;

    /* the parser PERSISTS across commits -- the transcript is one
     * continuous SGR stream, and a style opened by an earlier commit is
     * still open at this buffer's first row */
    n = fytim_sgr_style_emit(&p->style, seq, sizeof seq);
    if(n > 0){
        cap = (n + len + 64) * 2;
        out = malloc(cap);
        if(!out) n = 0;
        else { memcpy(out, seq, n); o = n; }
    }
    for(i = 0; i < len; i++){
        if(buf[i] != '\n') continue;
        fytim_sgr_feed(p, buf + start, i + 1 - start, sgr_sink_, NULL);
        start = i + 1;
        /* A style carry is needed only before another row in THIS commit.
         * Reopening it after the final newline leaves an escape-only partial
         * row; timui_inline_commit then supplies its missing newline and
         * accidentally commits a blank row after every styled streamed row.
         * The persistent parser already reopens the style at the head of the
         * next commit. */
        if(start == len) continue;
        n = fytim_sgr_style_emit(&p->style, seq, sizeof seq);
        if(n == 0 && !out) continue;       /* nothing carried, nothing yet */
        /* worst case: all pending input plus this re-open */
        if(cap < o + n + (len - in_done)){
            cap = (o + n + (len - in_done)) * 2;
            grown = realloc(out, cap);
            if(!grown){ free(out); return NULL; }
            out = grown;
        }
        /* everything up to the row break not yet materialized, then the
         * re-open (o counts output bytes; input bytes lag by the inserted
         * escapes, tracked via `start` against `in_done`) */
        memcpy(out + o, buf + in_done, start - in_done);
        o += start - in_done;
        in_done = start;
        memcpy(out + o, seq, n);
        o += n;
    }
    /* keep the state current through the final partial row, for the NEXT
     * commit's head */
    if(start < len)
        fytim_sgr_feed(p, buf + start, len - start, sgr_sink_, NULL);
    if(!out) return NULL;
    memcpy(out + o, buf + in_done, len - in_done);   /* cap reserved the tail */
    *out_len = o + (len - in_done);
    return out;
}

/* The single funnel into the transcript: normalize, then batch. Every
 * committed row is counted -- the pump may shrink the frame only by as
 * many rows as this pump commits, so shrink and scroll cancel and the
 * bubble stays pinned. */
static void commit_norm(struct fytim *ft, const char *buf, size_t len)
{
    size_t nlen = 0, i;
    char *norm = sgr_rowsafe(&ft->commit_sgr, buf, len, &nlen);
    char *legible;
    size_t llen = 0;
    TimuiStr s;
    s.ptr = norm ? norm : (char *)buf;
    s.len = norm ? nlen : len;
    /* A foreground that does not read on the background it is drawn over is
     * corrected before it reaches the terminal. */
    legible = fytim_sgr_legible_filter(&ft->commit_legible, s.ptr, s.len,
                                       &llen);
    if(legible){
        s.ptr = legible;
        s.len = llen;
    }
    for(i = 0; i < len; i++)
        if(buf[i] == '\n') ft->pending_commit_rows++;
    if(len && buf[len - 1] != '\n')
        ft->pending_commit_rows++;    /* the emit appends the final '\n' */
    timui_inline_commit(ft->ui, s);   /* copies; batched until the pump */
    free(legible);
    free(norm);
}

void fytim_set_legibility(double ratio)
{
    fytim_sgr_legible_set_min(ratio);
}

enum fytim_result fytim_clear_screen(struct fytim *ft)
{
    if(!ft || !ft->ui) return FYTIM_ERR_INVALID;
    if(ft->closed) return FYTIM_ERR_CLOSED;
    timui_inline_clear_screen(ft->ui);
    return FYTIM_OK;
}

enum fytim_result fytim_redraw(struct fytim *ft)
{
    if(!ft || !ft->ui) return FYTIM_ERR_INVALID;
    if(ft->closed) return FYTIM_ERR_CLOSED;
    timui_full_redraw(ft->ui);
    return FYTIM_OK;
}

enum fytim_result fytim_commit(struct fytim *ft, const char *buf, size_t len)
{
    if(!ft || (!buf && len)) return FYTIM_ERR_INVALID;
    /* The alternate screen has no scrollback to commit to. */
    if(ft->screen == FYTIM_SCREEN_ALT) return FYTIM_ERR_UNSUPPORTED;
    if(len == 0) return FYTIM_OK;
    if(!rendered_only(buf, len)) return FYTIM_ERR_INVALID;
    commit_norm(ft, buf, len);
    return FYTIM_OK;
}

enum fytim_result fytim_tail_set(struct fytim *ft, const char *buf, size_t len)
{
    char *dup;
    if(!ft || (!buf && len)) return FYTIM_ERR_INVALID;
    if(buf && len && !rendered_only(buf, len)) return FYTIM_ERR_INVALID;
    if(!buf || len == 0){
        free(ft->tail);
        ft->tail = NULL;
        ft->tail_streaming = false;    /* the stream is over */
        return FYTIM_OK;
    }
    dup = malloc(len + 1);
    if(!dup) return FYTIM_ERR_NOMEM;
    memcpy(dup, buf, len);
    dup[len] = '\0';
    free(ft->tail);
    ft->tail = dup;
    ft->tail_streaming = true;
    return FYTIM_OK;
}

enum fytim_result fytim_tail_apply(struct fytim *ft, size_t backtrack,
                                   const char *content, size_t len,
                                   size_t freeze)
{
    size_t pos, k, tlen;
    char *grown;

    if(!ft || (!content && len)) return FYTIM_ERR_INVALID;
    if(content && len && !rendered_only(content, len)) return FYTIM_ERR_INVALID;
    ft->tail_streaming = true;         /* until fytim_tail_set(NULL) */

    /* Backtrack, terminal-style: the cursor-row residue after the last
     * '\n' (an SGR carry-over, or a partial row) is erased in ADDITION to
     * the `backtrack` full rows -- CUU moves over full rows only, and the
     * erase-down then takes everything below. Counting the residue as one
     * of the backtracked rows under-drops and staircases the stream. */
    pos = ft->tail ? strlen(ft->tail) : 0;
    while(pos > 0 && ft->tail[pos - 1] != '\n') pos--;
    for(k = 0; k < backtrack && pos > 0; k++){
        pos--;
        while(pos > 0 && ft->tail[pos - 1] != '\n') pos--;
    }
    if(ft->tail) ft->tail[pos] = '\0';

    if(len > 0){
        grown = realloc(ft->tail, pos + len + 1);
        if(!grown) return FYTIM_ERR_NOMEM;
        memcpy(grown + pos, content, len);
        grown[pos + len] = '\0';
        ft->tail = grown;
    }

    if(freeze > 0 && ft->tail){
        char *p = ft->tail;
        for(k = 0; k < freeze && *p; k++){
            char *nl = strchr(p, '\n');
            if(!nl) break;
            p = nl + 1;
        }
        if(p != ft->tail){
            /* the cut drops the bytes that carried the SGR state into the
             * remainder: re-open it at the remainder's head */
            struct fytim_sgr_parser sp;
            char seq[64];
            size_t slen, rlen = strlen(p);
            /* the full prefix, final '\n' included: trimming it swallowed
             * a frozen BLANK row (a block separator), losing the breath
             * line between blocks in the transcript */
            fytim_commit(ft, ft->tail, (size_t)(p - ft->tail));
            fytim_sgr_init(&sp);
            fytim_sgr_feed(&sp, ft->tail, (size_t)(p - ft->tail), sgr_sink_, NULL);
            slen = fytim_sgr_style_emit(&sp.style, seq, sizeof seq);
            if(slen > 0){
                char *nt = malloc(slen + rlen + 1);
                if(nt){
                    memcpy(nt, seq, slen);
                    memcpy(nt + slen, p, rlen + 1);
                    free(ft->tail);
                    ft->tail = nt;
                }else{
                    memmove(ft->tail, p, rlen + 1);
                }
            }else{
                memmove(ft->tail, p, rlen + 1);
            }
        }
    }
    tlen = ft->tail ? strlen(ft->tail) : 0;
    if(tlen == 0 && ft->tail){
        free(ft->tail);
        ft->tail = NULL;
    }
    return FYTIM_OK;
}

/* ---- external editor ---------------------------------------------------- */

enum fytim_result fytim_suspend(struct fytim *ft)
{
    if(!ft || ft->suspended) return FYTIM_ERR_INVALID;
    if(timui_suspend(ft->ui) != TIMUI_OK) return FYTIM_ERR_IO;
    ft->suspended = true;
    return FYTIM_OK;
}

enum fytim_result fytim_resume(struct fytim *ft)
{
    if(!ft || !ft->suspended) return FYTIM_ERR_INVALID;
    if(timui_resume(ft->ui) != TIMUI_OK) return FYTIM_ERR_IO;
    ft->suspended = false;
    return FYTIM_OK;
}

/* ---- work-bands --------------------------------------------------------- */

struct fytim_workband *fytim_workband_create(struct fytim *ft)
{
    struct fytim_workband *wb, **tail;
    if(!ft) return NULL;
    wb = calloc(1, sizeof *wb);
    if(!wb) return NULL;
    wb->owner = ft;
    wb->max_rows = ft->wb_default_max;
    /* Unplaced: an explicit grid gives it the next free cell. */
    wb->cell_row = -1;
    tail = &ft->wbands;
    while(*tail) tail = &(*tail)->next;
    *tail = wb;
    return wb;
}

/* Unlink wb from its owner and free it. */
static void wb_retire(struct fytim_workband *wb)
{
    struct fytim_workband **p;

    /* A tile is on its pane's list; every other band is on the instance's. */
    p = wb->in_pane ? &wb->in_pane->tiles : &wb->owner->wbands;
    if(wb->in_pane && wb->in_pane->zoom == wb) wb->in_pane->zoom = NULL;
    while(*p && *p != wb) p = &(*p)->next;
    if(*p) *p = wb->next;
    wb->in_pane = NULL;
    wb_free(wb);
}

/* Validate and dup an SGR-only byte range into *slot; NULL/empty clears.
 * On rejection the previous value is retained. */
static enum fytim_result wb_set_slot(char **slot, const char *buf, size_t len)
{
    char *dup;
    if(!buf && len) return FYTIM_ERR_INVALID;
    if(buf && len && !rendered_only(buf, len)) return FYTIM_ERR_INVALID;
    if(!buf || len == 0){
        free(*slot);
        *slot = NULL;
        return FYTIM_OK;
    }
    dup = malloc(len + 1);
    if(!dup) return FYTIM_ERR_NOMEM;
    memcpy(dup, buf, len);
    dup[len] = '\0';
    free(*slot);
    *slot = dup;
    return FYTIM_OK;
}

enum fytim_result fytim_workband_set(struct fytim_workband *wb,
                                     const char *buf, size_t len)
{
    if(!wb) return FYTIM_ERR_INVALID;
    return wb_set_slot(&wb->content, buf, len);
}

enum fytim_result fytim_workband_set_commit(struct fytim_workband *wb,
                                            const char *buf, size_t len)
{
    if(!wb) return FYTIM_ERR_INVALID;
    return wb_set_slot(&wb->commit, buf, len);
}

enum fytim_result fytim_workband_set_max_rows(struct fytim_workband *wb, int rows)
{
    if(!wb || rows < 1) return FYTIM_ERR_INVALID;
    wb->max_rows = rows;
    return FYTIM_OK;
}

enum fytim_result fytim_workband_set_top(struct fytim_workband *wb,
                                         const char *text)
{
    if(!wb) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&wb->top, text);
}

enum fytim_result fytim_workband_set_bottom(struct fytim_workband *wb,
                                            const char *text)
{
    if(!wb) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&wb->bottom, text);
}

enum fytim_result fytim_workband_granted_cols(const struct fytim_workband *wb,
                                              int *cols)
{
    if(!wb || !cols) return FYTIM_ERR_INVALID;
    /* A band of its own has the whole width; only a tile has a share. */
    *cols = wb->in_pane ? wb->granted_cols : wb->owner->term_w;
    return FYTIM_OK;
}

static int styled_rows(const char *s);

const char *fytim_workband_content(const struct fytim_workband *wb, int *rows)
{
    if(rows) *rows = wb ? styled_rows(wb->content) : 0;
    return wb ? wb->content : NULL;
}

const char *fytim_workband_top(const struct fytim_workband *wb)
{
    return wb ? wb->top : NULL;
}

const char *fytim_workband_bottom(const struct fytim_workband *wb)
{
    return wb ? wb->bottom : NULL;
}

int fytim_workband_max_rows(const struct fytim_workband *wb)
{
    return wb ? wb->max_rows : 0;
}

enum fytim_result fytim_workband_commit(struct fytim_workband *wb)
{
    if(!wb) return FYTIM_ERR_INVALID;
    if(wb->owner->tail || wb->owner->tail_streaming){
        /* the transcript tail is streaming: committing now would split the
         * streaming reply. The final render stays on screen; the pump
         * flushes it once the tail clears. The handle is invalid to the
         * host either way. */
        wb->finished = 1;
        wb->finish_seq = ++wb->owner->wb_finish_seq;
        return FYTIM_OK;
    }
    {
        /* the commit payload, when set, replaces the live render */
        const char *out = wb->commit ? wb->commit : wb->content;
        if(out)
            commit_norm(wb->owner, out, strlen(out));  /* batched, like fytim_commit */
    }
    wb_retire(wb);
    return FYTIM_OK;
}

/* Flush work-bands that finished while the tail was streaming, oldest
 * finisher first, now that the stream is over. */
static void wb_flush_finished(struct fytim *ft)
{
    for(;;){
        struct fytim_workband *wb, *best = NULL;
        for(wb = ft->wbands; wb; wb = wb->next)
            if(wb->finished && (!best || wb->finish_seq < best->finish_seq))
                best = wb;
        if(!best) return;
        {
            const char *out = best->commit ? best->commit : best->content;
            if(out) commit_norm(ft, out, strlen(out));
        }
        wb_retire(best);
    }
}

void fytim_workband_destroy(struct fytim_workband *wb)
{
    if(!wb) return;
    wb_retire(wb);
}



static size_t fytim_utf8_put_(char *out, uint32_t cp);

/* A growable byte buffer, for serialising a grid into committed text. */
struct response_text { char *buf; size_t len, cap; };

static int rt_add(struct response_text *t, const char *data, size_t n)
{
    if(t->len + n + 1 > t->cap){
        size_t cap = t->cap ? t->cap * 2 : 256;
        char *nb;
        while(cap < t->len + n + 1) cap *= 2;
        nb = realloc(t->buf, cap);
        if(!nb) return -1;
        t->buf = nb;
        t->cap = cap;
    }
    memcpy(t->buf + t->len, data, n);
    t->len += n;
    t->buf[t->len] = '\0';
    return 0;
}

/* The tiles one frame draws. A pane past this shows the oldest of
 * them: a screen cannot usefully hold more anyway. */
#define FYTIM_PANE_TILES_MAX 64

/* ---- the cell surface -------------------------------------------------- */

/* Rows a surface asks for: its grid, capped by the band's own cap. */
static int surface_content_rows(const struct fytim_surface *sf)
{
    int n = sf->requested_rows > 0 ? sf->requested_rows : sf->rows;

    if(sf->collapsed) return 0;
    if(n < 1) n = 1;
    if(n > sf->wb->max_rows) n = sf->wb->max_rows;
    return n;
}

struct fytim_surface *fytim_surface_open(struct fytim *ft, int rows, int cols)
{
    struct fytim_surface *sf;
    struct fytim_workband *wb;

    if(!ft || rows < 1 || cols < 1) return NULL;
    /* A grid is rows * cols cells: refuse a size whose product overflows. */
    if((size_t)rows > SIZE_MAX / sizeof(struct fytim_cell) / (size_t)cols)
        return NULL;

    sf = calloc(1, sizeof *sf);
    if(!sf) return NULL;
    sf->grid = calloc((size_t)rows * (size_t)cols, sizeof *sf->grid);
    if(!sf->grid){ free(sf); return NULL; }

    wb = fytim_workband_create(ft);
    if(!wb){ free(sf->grid); free(sf); return NULL; }

    sf->wb = wb;
    sf->owner = ft;
    sf->wash = FYTIM_COLOR_DEFAULT;
    sf->rows = rows;
    sf->cols = cols;
    sf->cur_row = sf->cur_col = -1;
    /* The grid is the content: a surface is not capped below its own size
     * unless the host asks for it. */
    wb->max_rows = rows;
    wb->surface = sf;
    return sf;
}

void fytim_surface_close(struct fytim_surface *sf)
{
    if(!sf) return;
    /* The keys cannot stay with something that is gone. */
    if(sf->owner->keys == sf) sf->owner->keys = NULL;
    /* Retiring the band frees the surface with it (see wb_free). A tile's
     * band leaves the pane's list; every other leaves the instance's. */
    wb_retire(sf->wb);
}

enum fytim_result fytim_surface_resize(struct fytim_surface *sf, int rows,
                                       int cols)
{
    struct fytim_cell *grid;
    int r, keep_rows, keep_cols;

    if(!sf || rows < 1 || cols < 1) return FYTIM_ERR_INVALID;
    if((size_t)rows > SIZE_MAX / sizeof *grid / (size_t)cols)
        return FYTIM_ERR_INVALID;
    if(rows == sf->rows && cols == sf->cols) return FYTIM_OK;

    grid = calloc((size_t)rows * (size_t)cols, sizeof *grid);
    if(!grid) return FYTIM_ERR_NOMEM;

    /* Keep what still fits. The host redraws anyway, but a resize that
     * blanked the grid would flash an empty pane in the meantime. */
    keep_rows = rows < sf->rows ? rows : sf->rows;
    keep_cols = cols < sf->cols ? cols : sf->cols;
    for(r = 0; r < keep_rows; r++)
        memcpy(grid + (size_t)r * (size_t)cols,
               sf->grid + (size_t)r * (size_t)sf->cols,
               (size_t)keep_cols * sizeof *grid);

    free(sf->grid);
    sf->grid = grid;
    if(sf->wb->max_rows == sf->rows) sf->wb->max_rows = rows;
    sf->rows = rows;
    sf->cols = cols;
    if(sf->cur_row >= rows || sf->cur_col >= cols){
        sf->cur_row = sf->cur_col = -1;
        sf->cur_visible = false;
    }
    return FYTIM_OK;
}

enum fytim_result fytim_surface_size(const struct fytim_surface *sf, int *rows,
                                     int *cols)
{
    if(!sf) return FYTIM_ERR_INVALID;
    if(rows) *rows = sf->rows;
    if(cols) *cols = sf->cols;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_granted_rows(const struct fytim_surface *sf,
                                             int *rows)
{
    if(!sf || !rows) return FYTIM_ERR_INVALID;
    *rows = sf->granted;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_set_collapsed(struct fytim_surface *sf,
                                              bool collapsed)
{
    if(!sf) return FYTIM_ERR_INVALID;
    sf->collapsed = collapsed;
    return FYTIM_OK;
}

bool fytim_surface_collapsed(const struct fytim_surface *sf)
{
    return sf && sf->collapsed;
}

enum fytim_result fytim_surface_set_max_rows(struct fytim_surface *sf, int rows)
{
    if(!sf || rows < 0) return FYTIM_ERR_INVALID;
    sf->wb->max_rows = rows > 0 ? rows : INT_MAX;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_request_rows(struct fytim_surface *sf,
                                             int rows)
{
    if(!sf || rows < 0) return FYTIM_ERR_INVALID;
    sf->requested_rows = rows;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_put_row(struct fytim_surface *sf, int row,
                                        const struct fytim_cell *cells, int n)
{
    if(!sf || !cells || n < 0) return FYTIM_ERR_INVALID;
    if(row < 0 || row >= sf->rows) return FYTIM_ERR_INVALID;
    /* More cells than the row holds is not an error: a host that publishes
     * a wider screen than the surface has is showing part of it. */
    if(n > sf->cols) n = sf->cols;

    memcpy(sf->grid + (size_t)row * (size_t)sf->cols, cells,
           (size_t)n * sizeof *cells);
    if(n < sf->cols)
        memset(sf->grid + (size_t)row * (size_t)sf->cols + n, 0,
               (size_t)(sf->cols - n) * sizeof *cells);
    return FYTIM_OK;
}

/* ---- links ------------------------------------------------------------- */

struct fytim_links {
    char **uri;                     /* id - 1 -> URI, owned */
    uint32_t count, cap;
};

struct fytim_links *fytim_links_create(void)
{
    return calloc(1, sizeof(struct fytim_links));
}

void fytim_links_clear(struct fytim_links *l)
{
    uint32_t i;

    if(!l) return;
    for(i = 0; i < l->count; i++) free(l->uri[i]);
    l->count = 0;
}

void fytim_links_destroy(struct fytim_links *l)
{
    if(!l) return;
    fytim_links_clear(l);
    free(l->uri);
    free(l);
}

uint32_t fytim_links_add(struct fytim_links *l, const char *uri)
{
    uint32_t i, cap;
    char **nu, *s;
    const unsigned char *p;

    if(!l || !uri || !uri[0]) return 0;
    /* A URI is written back inside an OSC: a control byte would end it. */
    for(p = (const unsigned char *)uri; *p; p++)
        if(*p < 0x20 || *p == 0x7f) return 0;
    /* A document links a few URIs, often the one just added again. */
    for(i = l->count; i > 0; i--)
        if(!strcmp(l->uri[i - 1], uri)) return i;
    if(l->count == UINT32_MAX) return 0;
    if(l->count == l->cap){
        cap = l->cap ? l->cap * 2 : 8;
        if(cap < l->cap) return 0;
        nu = realloc(l->uri, (size_t)cap * sizeof *nu);
        if(!nu) return 0;
        l->uri = nu;
        l->cap = cap;
    }
    s = strdup(uri);
    if(!s) return 0;
    l->uri[l->count++] = s;
    return l->count;
}

const char *fytim_links_uri(const struct fytim_links *l, uint32_t id)
{
    if(!l || !id || id > l->count) return NULL;
    return l->uri[id - 1];
}

uint32_t fytim_links_count(const struct fytim_links *l)
{
    return l ? l->count : 0;
}

struct fytim_links *fytim_surface_links(struct fytim_surface *sf)
{
    if(!sf) return NULL;
    if(!sf->links) sf->links = fytim_links_create();
    return sf->links;
}

/* Where styled text is being drawn into a grid of cells. */
struct cells_draw_ctx {
    struct fytim_cell *grid;
    struct fytim_links *links;      /* NULL: no cell is linked */
    uint32_t link;                  /* the id the cells of this run take */
    const char *link_uri;           /* the URI of @link, in @links */
    int grid_cols;
    int origin_x, x, y;
    int max_x, max_y;               /* exclusive */
    int rows;                       /* rows that took a cell */
    bool row_taken;
    bool cut;                       /* the row ran past its width */
};

/* One cell of a grapheme: its codepoints in @s, the style of its run. */
static void cells_put_(struct fytim_cell *c, const char *s, size_t n,
                       const struct fytim_sgr_style *style, int width,
                       uint32_t link)
{
    uint32_t cp;
    size_t off = 0;
    int k = 0, l;

    memset(c->chars, 0, sizeof c->chars);
    while(off < n && k < FYTIM_CELL_CHARS){
        l = timui_utf8_decode(s + off, n - off, &cp);
        if(l < 1) break;
        c->chars[k++] = cp;
        off += (size_t)l;
    }
    c->fg = style->fg;
    c->bg = style->bg;
    c->attrs = style->attrs;
    c->width = (unsigned char)width;
    c->link = link;
}

static bool cells_run_(void *user, const char *text, size_t len,
                       const struct fytim_sgr_style *style)
{
    struct cells_draw_ctx *ctx = user;
    struct fytim_cell *c;
    size_t i, start = 0, off, nx;
    int gw, stop;

    /* The style names the parser's copy of the URI, which the next link
     * reuses: compare the text, and keep the table's copy. */
    if(!ctx->links || !style->link){
        ctx->link = 0;
        ctx->link_uri = NULL;
    }else if(!ctx->link_uri || strcmp(ctx->link_uri, style->link)){
        ctx->link = fytim_links_add(ctx->links, style->link);
        ctx->link_uri = fytim_links_uri(ctx->links, ctx->link);
    }
    for(i = 0; i <= len; i++){
        if(i < len && text[i] != '\n') continue;
        for(off = start; off < i && ctx->y < ctx->max_y && !ctx->cut;
            off = nx){
            /* A cell never holds a control character: a compositor draws
             * nothing for it, and the cell keeps what the last frame left. */
            if((unsigned char)text[off] < 0x20 ||
               (unsigned char)text[off] == 0x7f){
                nx = off + 1;
                if(text[off] != '\t') continue;
                if(!ctx->row_taken){
                    ctx->rows++;
                    ctx->row_taken = true;
                }
                /* A tab is blank cells to the next stop of eight columns. */
                stop = ctx->origin_x +
                       ((ctx->x - ctx->origin_x) / 8 + 1) * 8;
                if(stop > ctx->max_x) stop = ctx->max_x;
                for(; ctx->x < stop; ctx->x++)
                    cells_put_(&ctx->grid[ctx->y * ctx->grid_cols + ctx->x],
                               "", 0, style, 1, ctx->link);
                continue;
            }
            nx = timui_grapheme_next(text, i, off);
            if(nx <= off) break;
            gw = timui_grapheme_width(text + off, nx - off);
            if(gw < 1) gw = 1;
            if(!ctx->row_taken){
                ctx->rows++;
                ctx->row_taken = true;
            }
            /* A row too long for its box says so at its last column. */
            if(ctx->x + gw > ctx->max_x){
                if(ctx->max_x > ctx->origin_x){
                    c = &ctx->grid[ctx->y * ctx->grid_cols + ctx->max_x - 1];
                    cells_put_(c, "\xe2\x80\xa6", 3, style, 1, ctx->link);
                }
                ctx->cut = true;
                break;
            }
            c = &ctx->grid[ctx->y * ctx->grid_cols + ctx->x];
            cells_put_(c, text + off, nx - off, style, gw, ctx->link);
            /* A double-width glyph owns the cell after it. */
            if(gw == 2)
                cells_put_(c + 1, "", 0, style, 0, ctx->link);
            ctx->x += gw;
        }
        if(i < len){
            ctx->x = ctx->origin_x;
            ctx->y++;
            ctx->cut = false;
            ctx->row_taken = false;
        }
        start = i + 1;
    }
    return true;
}

int fytim_glyph_width(uint32_t cp)
{
    return timui_glyph_width(cp);
}

void fytim_glyph_reset(void)
{
    timui_glyph_reset();
}

int fytim_cells_draw_text(struct fytim_cell *grid, int grid_rows,
                          int grid_cols, int row, int col, int width,
                          int height, const char *text, size_t len)
{
    return fytim_cells_draw_text_links(grid, grid_rows, grid_cols, row, col,
                                       width, height, text, len, NULL);
}

int fytim_cells_draw_text_links(struct fytim_cell *grid, int grid_rows,
                                int grid_cols, int row, int col, int width,
                                int height, const char *text, size_t len,
                                struct fytim_links *links)
{
    struct cells_draw_ctx ctx;
    struct fytim_sgr_parser sp;
    const char *el, *cur;
    size_t left, chunk;

    if(!grid || (!text && len) || grid_rows < 0 || grid_cols < 0 ||
       row < 0 || col < 0)
        return -1;
    if(len && !rendered_only(text, len)) return -1;
    if(!len || row >= grid_rows || col >= grid_cols || width < 1 ||
       height < 1)
        return 0;

    memset(&ctx, 0, sizeof ctx);
    ctx.grid = grid;
    ctx.links = links;
    ctx.grid_cols = grid_cols;
    ctx.origin_x = ctx.x = col;
    ctx.y = row;
    ctx.max_x = width > grid_cols - col ? grid_cols : col + width;
    ctx.max_y = height > grid_rows - row ? grid_rows : row + height;
    fytim_sgr_init(&sp);
    sp.keep_links = links != NULL;
    /*
     * A bare EL is the structural fill of a libfymd4c card row: the rest of
     * the row takes the active style, as a terminal fills it.
     */
    cur = text;
    left = len;
    while(left > 0){
        el = memmem(cur, left, "\x1b[K", 3);
        chunk = el ? (size_t)(el - cur) : left;
        if(chunk)
            fytim_sgr_feed(&sp, cur, chunk, cells_run_, &ctx);
        if(!el) break;
        if(ctx.y < ctx.max_y && !ctx.cut && ctx.x < ctx.max_x){
            if(!ctx.row_taken){
                ctx.rows++;
                ctx.row_taken = true;
            }
            for(; ctx.x < ctx.max_x; ctx.x++)
                cells_put_(&ctx.grid[ctx.y * ctx.grid_cols + ctx.x], "", 0,
                           &sp.style, 1, 0);
        }
        cur = el + 3;
        left -= chunk + 3;
    }
    fytim_sgr_fini(&sp);
    return ctx.rows;
}

/* The rule of ground_run_, for cells: a ground is the tile's, not the row's. */
int fytim_cells_ground(struct fytim_cell *grid, int grid_rows, int grid_cols,
                       int row, int col, int width, int height, uint32_t bg)
{
    struct fytim_cell *c;
    uint32_t fg;
    int r, x, max_x, max_y;

    if(!grid || grid_rows < 0 || grid_cols < 0 || row < 0 || col < 0)
        return -1;
    if(bg == FYTIM_COLOR_DEFAULT || width < 1 || height < 1 ||
       row >= grid_rows || col >= grid_cols)
        return 0;
    max_x = width > grid_cols - col ? grid_cols : col + width;
    max_y = height > grid_rows - row ? grid_rows : row + height;
    for(r = row; r < max_y; r++){
        for(x = col; x < max_x; x++){
            c = &grid[r * grid_cols + x];
            c->attrs &= ~(uint32_t)FYTIM_ATTR_DIM;
            if(c->attrs & FYTIM_ATTR_REVERSE){
                fg = c->fg;
                c->fg = c->bg;
                c->bg = fg;
                c->attrs &= ~(uint32_t)FYTIM_ATTR_REVERSE;
            }
            if(bg == FYTIM_COLOR_REVERSED){
                c->bg = c->fg;
                c->fg = FYTIM_COLOR_DEFAULT;
                c->attrs |= FYTIM_ATTR_REVERSE;
            }else{
                c->bg = bg;
            }
        }
    }
    return 0;
}

static uint32_t ground_mix_(uint32_t ground, int mix, bool truecolor,
                            uint32_t bg);

/* The rule of ground_on_, for cells: a program keeps what it coloured. */
int fytim_cells_wash(struct fytim_cell *grid, int grid_rows, int grid_cols,
                     int row, int col, int width, int height, uint32_t bg,
                     int mix, bool truecolor)
{
    struct fytim_cell *c;
    uint32_t *under;
    int r, x, max_x, max_y;

    if(!grid || grid_rows < 0 || grid_cols < 0 || row < 0 || col < 0)
        return -1;
    if(bg == FYTIM_COLOR_DEFAULT || width < 1 || height < 1 ||
       row >= grid_rows || col >= grid_cols)
        return 0;
    max_x = width > grid_cols - col ? grid_cols : col + width;
    max_y = height > grid_rows - row ? grid_rows : row + height;
    for(r = row; r < max_y; r++){
        for(x = col; x < max_x; x++){
            c = &grid[r * grid_cols + x];
            c->attrs &= ~(uint32_t)FYTIM_ATTR_DIM;
            if(bg == FYTIM_COLOR_REVERSED){
                /* A cell already reversed shows its foreground as its
                 * ground. */
                if((c->attrs & FYTIM_ATTR_REVERSE) ||
                   c->bg != FYTIM_COLOR_DEFAULT)
                    continue;
                c->bg = c->fg;
                c->fg = FYTIM_COLOR_DEFAULT;
                c->attrs |= FYTIM_ATTR_REVERSE;
                continue;
            }
            under = (c->attrs & FYTIM_ATTR_REVERSE) ? &c->fg : &c->bg;
            if(*under == FYTIM_COLOR_DEFAULT || mix >= 100)
                *under = bg;
            else if(!(*under & FYTIM_COLOR_INDEXED) && mix > 0)
                *under = ground_mix_(bg, mix, truecolor, *under);
        }
    }
    return 0;
}

enum fytim_result fytim_surface_clear(struct fytim_surface *sf)
{
    if(!sf) return FYTIM_ERR_INVALID;
    memset(sf->grid, 0,
           (size_t)sf->rows * (size_t)sf->cols * sizeof *sf->grid);
    fytim_links_clear(sf->links);
    return FYTIM_OK;
}

enum fytim_result fytim_surface_cursor(const struct fytim_surface *sf,
                                       int *row, int *col, bool *visible)
{
    if(!sf || !row || !col || !visible) return FYTIM_ERR_INVALID;
    *row = sf->cur_row;
    *col = sf->cur_col;
    *visible = sf->cur_visible;
    return FYTIM_OK;
}

const struct fytim_cell *fytim_surface_row(const struct fytim_surface *sf,
                                           int row)
{
    if(!sf || row < 0 || row >= sf->rows) return NULL;
    return &sf->grid[(size_t)row * (size_t)sf->cols];
}

enum fytim_result fytim_surface_set_cursor(struct fytim_surface *sf, int row,
                                           int col, bool visible)
{
    if(!sf) return FYTIM_ERR_INVALID;
    if(!visible){
        sf->cur_visible = false;
        return FYTIM_OK;
    }
    if(row < 0 || col < 0 || row >= sf->rows || col >= sf->cols)
        return FYTIM_ERR_INVALID;
    sf->cur_row = row;
    sf->cur_col = col;
    sf->cur_visible = true;
    return FYTIM_OK;
}


/*
 * Serialise one row of the grid as styled text: an SGR run is written when the
 * style changes, and the blank tail of the row is left off. This is the same
 * form a work band's content takes, so a committed surface reaches the
 * transcript through the one commit path.
 */
static int surface_row_text(const struct fytim_surface *sf, int row,
                            struct response_text *out)
{
    struct fytim_sgr_style st, prev;
    const struct fytim_cell *cell;
    char esc[64], utf8[4];
    bool have_prev = false;
    const char *uri, *open_uri = NULL;
    int col, last, i;
    size_t n;

    last = -1;
    for(col = 0; col < sf->cols; col++)
        if(sf->grid[(size_t)row * (size_t)sf->cols + (size_t)col].chars[0])
            last = col;

    memset(&prev, 0, sizeof prev);
    for(col = 0; col <= last; col++){
        cell = &sf->grid[(size_t)row * (size_t)sf->cols + (size_t)col];
        /* The colour of a placeholder cell is the id of its image. */
        st.fg = cell->chars[0] == 0x10EEEE ? cell->fg
              : fytim_sgr_legible_fg(cell->fg, cell->bg, cell->attrs);
        st.bg = cell->bg;
        st.attrs = cell->attrs;
        st.link = NULL;
        /* A linked cell stays a link in the transcript. */
        uri = fytim_links_uri(sf->links, cell->link);
        if(uri != open_uri){
            if(rt_add(out, "\x1b]8;;", 5)) return -1;
            if(uri && rt_add(out, uri, strlen(uri))) return -1;
            if(rt_add(out, "\x1b\\", 2)) return -1;
            open_uri = uri;
        }
        if(!have_prev || st.fg != prev.fg || st.bg != prev.bg ||
           st.attrs != prev.attrs){
            n = fytim_sgr_style_emit(&st, esc, sizeof esc);
            if(n && rt_add(out, esc, n)) return -1;
            prev = st;
            have_prev = true;
        }
        if(!cell->chars[0]){
            if(rt_add(out, " ", 1)) return -1;
            continue;
        }
        for(i = 0; i < FYTIM_CELL_CHARS && cell->chars[i]; i++){
            n = fytim_utf8_put_(utf8, cell->chars[i]);
            if(rt_add(out, utf8, n)) return -1;
        }
        if(cell->width > 1) col++;
    }
    if(open_uri && rt_add(out, "\x1b]8;;\x1b\\", 7)) return -1;
    if(have_prev && rt_add(out, "\x1b[0m", 4)) return -1;
    return 0;
}

/* Add the first @n rows of @text, without the newline after the last. */
static int page_lines_add(struct response_text *out, const char *text, int n)
{
    const char *end = text;
    int i;

    if(n < 1) return 0;
    for(i = 0; i < n && *end; i++){
        const char *nl = strchr(end, '\n');
        if(!nl){ end += strlen(end); break; }
        end = i + 1 < n ? nl + 1 : nl;
    }
    return rt_add(out, text, (size_t)(end - text));
}

enum fytim_result fytim_surface_commit(struct fytim_surface *sf)
{
    struct response_text out;
    int row, last;

    if(!sf) return FYTIM_ERR_INVALID;

    memset(&out, 0, sizeof out);
    /* A screen is mostly blank at the bottom: commit what was drawn. */
    last = -1;
    for(row = 0; row < sf->rows; row++){
        int col;
        for(col = 0; col < sf->cols; col++)
            if(sf->grid[(size_t)row * (size_t)sf->cols + (size_t)col].chars[0])
                last = row;
    }
    /* The chrome is part of the screen: a title says what the screen was.
     * A tile page's head is its chrome, whatever view it was drawn in. */
    if(sf->page_rows){
        if(page_lines_add(&out, sf->page_rows, sf->page_above)) goto nomem;
    }else if(sf->wb->top && sf->wb->top[0] &&
             rt_add(&out, sf->wb->top, strlen(sf->wb->top))){
        goto nomem;
    }

    for(row = 0; row <= last; row++){
        if(out.len && rt_add(&out, "\n", 1)) goto nomem;
        /* The alignment is part of the screen: keep it in the transcript. */
        if(sf->margin && sf->margin[0] &&
           rt_add(&out, sf->margin, strlen(sf->margin))) goto nomem;
        if(surface_row_text(sf, row, &out)) goto nomem;
    }

    if(sf->page_rows && sf->page_below > 0){
        if(out.len && rt_add(&out, "\n", 1)) goto nomem;
        if(page_lines_add(&out, rows_after(sf->page_rows,
                                           sf->page_above + sf->page_screen_h),
                          sf->page_below)) goto nomem;
    }else if(!sf->page_rows && sf->wb->bottom && sf->wb->bottom[0]){
        if(out.len && rt_add(&out, "\n", 1)) goto nomem;
        if(rt_add(&out, sf->wb->bottom, strlen(sf->wb->bottom))) goto nomem;
    }
    if(out.len) commit_norm(sf->owner, out.buf, out.len);
    free(out.buf);
    fytim_surface_close(sf);
    return FYTIM_OK;

nomem:
    free(out.buf);
    return FYTIM_ERR_NOMEM;
}

/* ---- the work pane ------------------------------------------------------ */

/* A pane solves its geometry from what its tiles ask for, and a tile is a
 * band node, so the band's own row rules answer that. */
static int wb_rows(const struct fytim_workband *wb);
static int styled_rows(const char *s);
static int chrome_rows(const char *s);

int fytim_workpane_count(const struct fytim_workpane *wp)
{
    const struct fytim_workband *t;
    int n = 0;

    if(!wp) return 0;
    for(t = wp->tiles; t; t = t->next) n++;
    return n;
}

/*
 * The grid for @n tiles across @w columns: as many columns as fit while every
 * tile keeps the minimum width, and never more than a square arrangement
 * needs. A region too narrow for two tiles gives one column, which is the
 * stack of full-width screens a narrow terminal has to fall back to.
 */
static void pane_grid(const struct fytim_workpane *wp, int n, int w,
                      int *colsp, int *rowsp)
{
    int cols, fit, sq;

    if(n < 1){
        *colsp = *rowsp = 0;
        return;
    }
    if(wp->columns > 0){
        cols = wp->columns;
    }else{
        fit = wp->min_tile_cols > 0 ? w / wp->min_tile_cols : n;
        if(fit < 1) fit = 1;
        for(sq = 1; sq * sq < n; sq++)
            ;
        cols = fit < sq ? fit : sq;
    }
    if(cols < 1) cols = 1;
    if(cols > n) cols = n;
    *colsp = cols;
    *rowsp = (n + cols - 1) / cols;
}



/*
 * Divide @total cells over @n tracks. A track with a size of its own keeps
 * it. The rest take what @natural says their tiles need, sharing any surplus
 * and giving up any shortfall in proportion, so that a one-row report beside
 * an eight-row screen is not half the region. A NULL @natural asks for an
 * equal share instead, which is what a column of tiles wants: a tile states
 * a height and never a width.
 *
 * Every track keeps at least one cell, sized or not: a track nobody can see
 * is not a track.
 */
static void tracks_solve(const int *size, const int *natural, int n, int total,
                         int *out)
{
    int i, fixed = 0, flex = 0, want = 0, left, base, extra;

    for(i = 0; i < n; i++){
        if(size[i] == FYTIM_TRACK_FIT && natural){
            /* Sized from its content, and taken before the rest share. */
            out[i] = natural[i] > 0 ? natural[i] : 1;
            fixed += out[i];
        }else if(size[i] > 0){
            out[i] = size[i];
            fixed += size[i];
        }else{
            out[i] = natural && natural[i] > 0 ? natural[i] : 1;
            want += out[i];
            flex++;
        }
    }
    /* Sized tracks that overrun the region are cut back in place, newest
     * first, so that what is left still holds one cell per track. */
    for(i = n - 1; i >= 0 && fixed + flex > total; i--)
        while(out[i] > 1 && fixed + flex > total){
            if(size[i] != 0){ out[i]--; fixed--; }
            else break;
        }
    if(flex < 1) return;
    left = total - fixed;
    if(left < flex) left = flex;

    if(!natural){
        /* No natural size to honour: an equal share, spare to the left. */
        base = left / flex;
        if(base < 1) base = 1;
        extra = left - base * flex;
        if(extra < 0) extra = 0;
        for(i = 0; i < n; i++){
            if(size[i] != 0) continue;
            out[i] = base + (extra > 0 ? 1 : 0);
            if(extra > 0) extra--;
        }
        return;
    }
    if(want == left) return;

    /* Scale what the tracks want to what there is, keeping a cell each. */
    for(i = 0; i < n; i++){
        if(size[i] != 0) continue;
        out[i] = want > 0 ? (int)(((long)out[i] * left) / want) : 1;
        if(out[i] < 1) out[i] = 1;
    }
    /* Rounding leaves a remainder either way; settle it on the tallest
     * track, which is the one a cell matters least to. */
    for(;;){
        int sum = 0, big = -1;

        for(i = 0; i < n; i++)
            if(size[i] == 0){
                sum += out[i];
                if(big < 0 || out[i] > out[big]) big = i;
            }
        if(big < 0 || sum == left) break;
        if(sum < left){
            out[big]++;
        }else{
            /* Take from the tallest that can still give a cell. */
            int give = -1;

            for(i = 0; i < n; i++)
                if(size[i] == 0 && out[i] > 1 &&
                   (give < 0 || out[i] > out[give]))
                    give = i;
            if(give < 0) break;
            out[give]--;
        }
    }
}

/* Which grid row @t occupies, and over how many. @idxp counts the tiles the
 * host did not place, which fill the cells in reading order. */
static void tile_grid_row(const struct fytim_workpane *wp,
                          const struct fytim_workband *t, int *idxp,
                          int *rowp, int *spanp)
{
    if(t->cell_row >= 0){
        *rowp = t->cell_row;
        *spanp = t->cell_row_span;
        return;
    }
    *rowp = wp->grid_cols > 0 ? *idxp / wp->grid_cols : 0;
    *spanp = 1;
    (*idxp)++;
}

/* The natural height of one explicit grid row: its tallest tile. */
static int grid_row_rows(const struct fytim_workpane *wp, int row)
{
    const struct fytim_workband *t;
    int idx = 0, tall = 0, r, rs, h;

    for(t = wp->tiles; t; t = t->next){
        tile_grid_row(wp, t, &idx, &r, &rs);
        if(row < r || row >= r + rs) continue;
        h = wb_rows(t);
        /* A tile spanning rows asks each of them for its share. */
        if(rs > 1) h = (h + rs - 1) / rs;
        if(h > tall) tall = h;
    }
    return tall > 0 ? tall : 1;
}

/*
 * Rows the pane asks for. Every tile of a grid row is drawn to the same
 * height, so the tallest tile sets it; the pane's own chrome is added, and
 * its cap - the band node's - bounds the result.
 */
static int pane_rows(const struct fytim_workpane *wp)
{
    const struct fytim_workband *t;
    int n, cols, rows, tall = 0, want;

    if(wp->hidden) return 0;
    n = wp->zoom ? 1 : fytim_workpane_count(wp);
    if(n < 1) return 0;
    /* An explicit grid asks for the sum of its rows: a sized track for its
     * size, and any other for what its tallest tile needs. */
    if(!wp->zoom && wp->grid_rows > 0){
        int gr, want_rows = 0;

        for(gr = 0; gr < wp->grid_rows; gr++){
            /* A fitted row asks for what its tiles need, as a sharing one
             * does; only a row given a size of its own overrides them. */
            want_rows += wp->row_size[gr] > 0 ? wp->row_size[gr]
                                              : grid_row_rows(wp, gr);
        }
        want_rows += chrome_rows(wp->wb->top) + chrome_rows(wp->wb->bottom);
        if(wp->wb->max_rows > 0 && want_rows > wp->wb->max_rows)
            want_rows = wp->wb->max_rows;
        return want_rows;
    }
    pane_grid(wp, n, wp->owner->term_w, &cols, &rows);
    if(wp->zoom){
        tall = wb_rows(wp->zoom);
    }else{
        for(t = wp->tiles; t; t = t->next){
            int h = wb_rows(t);
            if(h > tall) tall = h;
        }
    }
    if(tall < 1) tall = 1;
    want = rows * tall + chrome_rows(wp->wb->top) +
           chrome_rows(wp->wb->bottom);
    if(wp->wb->max_rows > 0 && want > wp->wb->max_rows)
        want = wp->wb->max_rows;
    return want;
}

struct fytim_workpane *fytim_workpane_create(struct fytim *ft)
{
    struct fytim_workpane *wp;
    struct fytim_workband *wb;

    if(!ft) return NULL;
    wp = calloc(1, sizeof *wp);
    if(!wp) return NULL;
    wb = fytim_workband_create(ft);
    if(!wb){ free(wp); return NULL; }

    wp->wb = wb;
    wp->owner = ft;
    wp->min_tile_cols = FYTIM_TILE_MIN_COLS;
    /* The tiles are the content: a pane is not capped unless asked. */
    wb->max_rows = 0;
    wb->pane = wp;
    return wp;
}

void fytim_workpane_destroy(struct fytim_workpane *wp)
{
    if(!wp) return;
    /* Retiring the band frees the pane and its tiles with it (see wb_free). */
    wb_retire(wp->wb);
}

enum fytim_result fytim_workpane_set_top(struct fytim_workpane *wp,
                                         const char *text)
{
    if(!wp) return FYTIM_ERR_INVALID;
    return fytim_workband_set_top(wp->wb, text);
}

enum fytim_result fytim_workpane_set_bottom(struct fytim_workpane *wp,
                                            const char *text)
{
    if(!wp) return FYTIM_ERR_INVALID;
    return fytim_workband_set_bottom(wp->wb, text);
}

enum fytim_result fytim_workpane_set_max_rows(struct fytim_workpane *wp,
                                              int rows)
{
    if(!wp || rows < 0) return FYTIM_ERR_INVALID;
    wp->wb->max_rows = rows;
    return FYTIM_OK;
}

enum fytim_result fytim_workpane_set_grid(struct fytim_workpane *wp, int rows,
                                          int cols)
{
    if(!wp || rows < 0 || cols < 0) return FYTIM_ERR_INVALID;
    if(rows > FYTIM_GRID_MAX || cols > FYTIM_GRID_MAX)
        return FYTIM_ERR_INVALID;
    /* Either dimension absent means no explicit grid at all. */
    if(rows < 1 || cols < 1) rows = cols = 0;
    wp->grid_rows = rows;
    wp->grid_cols = cols;
    return FYTIM_OK;
}

enum fytim_result fytim_workpane_set_row_size(struct fytim_workpane *wp,
                                              int row, int cells)
{
    if(!wp || cells < FYTIM_TRACK_FIT || row < 0 || row >= FYTIM_GRID_MAX)
        return FYTIM_ERR_INVALID;
    wp->row_size[row] = cells;
    return FYTIM_OK;
}

enum fytim_result fytim_workpane_set_col_size(struct fytim_workpane *wp,
                                              int col, int cells)
{
    if(!wp || cells < FYTIM_TRACK_FIT || col < 0 || col >= FYTIM_GRID_MAX)
        return FYTIM_ERR_INVALID;
    wp->col_size[col] = cells;
    return FYTIM_OK;
}

/* Place @wb, which must be a tile, in the explicit grid of its pane. */
static enum fytim_result wb_set_cell(struct fytim_workband *wb, int row,
                                     int col, int row_span, int col_span)
{
    const struct fytim_workpane *wp;

    if(!wb || !wb->in_pane) return FYTIM_ERR_INVALID;
    wp = wb->in_pane;
    if(row < 0 || col < 0 || row_span < 1 || col_span < 1)
        return FYTIM_ERR_INVALID;
    if(wp->grid_rows < 1 || wp->grid_cols < 1) return FYTIM_ERR_INVALID;
    if(row + row_span > wp->grid_rows || col + col_span > wp->grid_cols)
        return FYTIM_ERR_INVALID;
    wb->cell_row = row;
    wb->cell_col = col;
    wb->cell_row_span = row_span;
    wb->cell_col_span = col_span;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_set_cell(struct fytim_surface *s, int row,
                                         int col, int row_span, int col_span)
{
    if(!s) return FYTIM_ERR_INVALID;
    return wb_set_cell(s->wb, row, col, row_span, col_span);
}

enum fytim_result fytim_workband_set_cell(struct fytim_workband *wb, int row,
                                          int col, int row_span, int col_span)
{
    return wb_set_cell(wb, row, col, row_span, col_span);
}

enum fytim_result fytim_workpane_set_place(struct fytim_workpane *wp,
                                           enum fytim_workpane_place place)
{
    if(!wp) return FYTIM_ERR_INVALID;
    if(place != FYTIM_WORKPANE_ABOVE_PROMPT &&
       place != FYTIM_WORKPANE_BELOW_PROMPT)
        return FYTIM_ERR_INVALID;
    wp->place = place;
    return FYTIM_OK;
}

enum fytim_result fytim_workpane_set_columns(struct fytim_workpane *wp,
                                             int cols)
{
    if(!wp || cols < 0) return FYTIM_ERR_INVALID;
    wp->columns = cols;
    return FYTIM_OK;
}

enum fytim_result fytim_workpane_set_min_tile_cols(struct fytim_workpane *wp,
                                                   int cols)
{
    if(!wp || cols < 0) return FYTIM_ERR_INVALID;
    wp->min_tile_cols = cols > 0 ? cols : FYTIM_TILE_MIN_COLS;
    return FYTIM_OK;
}

enum fytim_result fytim_workpane_set_tile_sep(struct fytim_workpane *wp,
                                              const char *text)
{
    if(!wp) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&wp->sep, text);
}

enum fytim_result fytim_workpane_set_controls(struct fytim_workpane *wp,
                                              unsigned int flags)
{
    if(!wp) return FYTIM_ERR_INVALID;
    wp->controls = flags;
    return FYTIM_OK;
}

unsigned int fytim_workpane_controls(const struct fytim_workpane *wp)
{
    return wp ? wp->controls : 0;
}

enum fytim_result fytim_workpane_set_zoom(struct fytim_workpane *wp,
                                          struct fytim_surface *sf)
{
    if(!wp) return FYTIM_ERR_INVALID;
    if(sf && sf->wb->in_pane != wp) return FYTIM_ERR_INVALID;
    wp->zoom = sf ? sf->wb : NULL;
    return FYTIM_OK;
}

struct fytim_surface *fytim_workpane_zoomed(const struct fytim_workpane *wp)
{
    return wp && wp->zoom ? wp->zoom->surface : NULL;
}

/* Append an empty tile to @wp. NULL on failure. */
struct fytim_workband *fytim_workband_create_in(struct fytim_workpane *wp)
{
    struct fytim_workband *t, **tail;

    if(!wp) return NULL;
    t = calloc(1, sizeof *t);
    if(!t) return NULL;
    t->owner = wp->owner;
    t->in_pane = wp;
    t->max_rows = wp->owner->wb_default_max;
    /* Unplaced: an explicit grid gives it the next free cell. */
    t->cell_row = -1;
    tail = &wp->tiles;
    while(*tail) tail = &(*tail)->next;
    *tail = t;
    return t;
}

struct fytim_surface *fytim_surface_open_in(struct fytim_workpane *wp,
                                            int rows, int cols)
{
    struct fytim_surface *sf;
    struct fytim_workband *t;

    if(!wp || rows < 1 || cols < 1) return NULL;
    if((size_t)rows > SIZE_MAX / sizeof(struct fytim_cell) / (size_t)cols)
        return NULL;

    sf = calloc(1, sizeof *sf);
    if(!sf) return NULL;
    sf->grid = calloc((size_t)rows * (size_t)cols, sizeof *sf->grid);
    if(!sf->grid){ free(sf); return NULL; }

    /* A tile is a band node of the pane, so everything that reads sf->wb -
     * the commit path, the chrome, the row rules - keeps working, and the
     * grid composes beside a tile that is text. */
    t = fytim_workband_create_in(wp);
    if(!t){ free(sf->grid); free(sf); return NULL; }

    sf->wb = t;
    sf->owner = wp->owner;
    sf->wash = FYTIM_COLOR_DEFAULT;
    sf->rows = rows;
    sf->cols = cols;
    sf->cur_row = sf->cur_col = -1;
    sf->bar_x = sf->zoom_x = sf->close_x = sf->ctl_y = -1;
    sf->head_rows = 0;
    /* The grid is the content: a surface is not capped below its own size
     * unless the host asks for it. */
    t->max_rows = rows;
    t->surface = sf;
    return sf;
}

enum fytim_result fytim_workpane_set_hidden(struct fytim_workpane *wp,
                                           bool hidden)
{
    if(!wp) return FYTIM_ERR_INVALID;
    wp->hidden = hidden;
    return FYTIM_OK;
}

bool fytim_workpane_hidden(const struct fytim_workpane *wp)
{
    return wp && wp->hidden;
}

enum fytim_result fytim_surface_set_scroll_extent(struct fytim_surface *sf,
                                                  int total_rows, int top_row)
{
    if(!sf || total_rows < 0 || top_row < 0) return FYTIM_ERR_INVALID;
    sf->scroll_total = total_rows;
    sf->scroll_top = top_row;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_set_margin(struct fytim_surface *sf,
                                           const char *text)
{
    if(!sf) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&sf->margin, text);
}

enum fytim_result fytim_surface_set_bg(struct fytim_surface *sf, uint32_t bg,
                                       int mix)
{
    if(!sf) return FYTIM_ERR_INVALID;
    if(mix < 0) mix = 0;
    if(mix > 100) mix = 100;
    sf->wash = bg;
    sf->wash_mix = mix;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_bg(const struct fytim_surface *sf, uint32_t *bg,
                                   int *mix)
{
    if(!sf || !bg || !mix) return FYTIM_ERR_INVALID;
    *bg = sf->wash;
    *mix = sf->wash_mix;
    return FYTIM_OK;
}

static int sgr_disp_width(const char *s);

const char *fytim_surface_margin(const struct fytim_surface *sf, int *cols)
{
    if(cols) *cols = sf && sf->margin ? sgr_disp_width(sf->margin) : 0;
    return sf ? sf->margin : NULL;
}

enum fytim_result fytim_surface_granted_cols(const struct fytim_surface *sf,
                                             int *cols)
{
    if(!sf || !cols) return FYTIM_ERR_INVALID;
    *cols = sf->granted_cols;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_set_keys(struct fytim_surface *sf, bool take)
{
    if(!sf) return FYTIM_ERR_INVALID;
    /* The rest of a paste does not follow the keys to another holder. */
    if(take && sf->owner->keys != sf) sf->owner->keys_pasting = false;
    if(take) sf->owner->keys = sf;
    else if(sf->owner->keys == sf) sf->owner->keys = NULL;
    return FYTIM_OK;
}

bool fytim_surface_has_keys(const struct fytim_surface *sf)
{
    return sf && sf->owner->keys == sf;
}

/*
 * The tail of a key chunk the host did not consume. It is put back in front
 * of the input stream, so the next pump decodes it as the terminal's own
 * bytes and gives it to whoever holds the keys then.
 */
enum fytim_result fytim_keys_return(struct fytim *ft, const char *buf,
                                    size_t len)
{
    if(!ft || (!buf && len)) return FYTIM_ERR_INVALID;
    if(!len) return FYTIM_OK;
    if(timui_input_push(ft->ui, buf, len) != TIMUI_OK)
        return FYTIM_ERR_INVALID;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_set_top(struct fytim_surface *sf,
                                        const char *text)
{
    if(!sf) return FYTIM_ERR_INVALID;
    return fytim_workband_set_top(sf->wb, text);
}

enum fytim_result fytim_surface_set_bottom(struct fytim_surface *sf,
                                           const char *text)
{
    if(!sf) return FYTIM_ERR_INVALID;
    return fytim_workband_set_bottom(sf->wb, text);
}

enum fytim_result fytim_set_header(struct fytim *ft, const char *text)
{
    if(!ft) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&ft->header, text);
}

static void header_acts_free(struct fytim *ft)
{
    size_t i;

    for(i = 0; i < ft->header_nacts; i++)
        free((char *)ft->header_acts[i].id);
    free(ft->header_acts);
    ft->header_acts = NULL;
    ft->header_nacts = 0;
}

enum fytim_result fytim_set_header_right(struct fytim *ft, const char *text,
                                         const struct fytim_header_act *acts,
                                         size_t nacts)
{
    struct fytim_header_act *copy = NULL;
    enum fytim_result res;
    size_t i;

    if(!ft || (nacts && !acts)) return FYTIM_ERR_INVALID;
    for(i = 0; i < nacts; i++)
        if(!page_id_valid(acts[i].id) || acts[i].col < 0 || acts[i].width < 1)
            return FYTIM_ERR_INVALID;
    if(nacts){
        copy = calloc(nacts, sizeof(*copy));
        if(!copy) return FYTIM_ERR_NOMEM;
        for(i = 0; i < nacts; i++){
            copy[i] = acts[i];
            copy[i].id = strdup(acts[i].id);
            if(!copy[i].id){
                while(i--) free((char *)copy[i].id);
                free(copy);
                return FYTIM_ERR_NOMEM;
            }
        }
    }
    res = set_dup_sgr(&ft->header_right, text && *text ? text : NULL);
    if(res != FYTIM_OK){
        for(i = 0; i < nacts; i++) free((char *)copy[i].id);
        free(copy);
        return res;
    }
    header_acts_free(ft);
    ft->header_acts = copy;
    ft->header_nacts = nacts;
    return FYTIM_OK;
}

const char *fytim_header_right(const struct fytim *ft)
{
    return ft ? ft->header_right : NULL;
}

/* Push the act of the right part of the header under the click at (@x, @y)
 * of the last frame. Returns true when there was one. */
static bool header_act_click(struct fytim *ft, int x, int y)
{
    const struct fytim_header_act *a;
    char *text;
    size_t i;

    if(!ft->header_right || ft->header_right_seq != ft->draw_seq ||
       y != ft->header_right_y)
        return false;
    for(i = 0; i < ft->header_nacts; i++){
        a = &ft->header_acts[i];
        if(x < ft->header_right_x + a->col ||
           x >= ft->header_right_x + a->col + a->width)
            continue;
        text = strdup(a->id);
        if(text)
            ev_push(ft, FYTIM_EVENT_ACT, text, strlen(text), 0, 0);
        return true;
    }
    return false;
}

enum fytim_result fytim_set_output_tap(struct fytim *ft, fytim_output_tap tap,
                                       void *user)
{
    if(!ft) return FYTIM_ERR_INVALID;
    timui_set_output_tap(ft->ui, tap, user);
    return FYTIM_OK;
}

enum fytim_result fytim_set_header_rows(struct fytim *ft, int rows)
{
    if(!ft || rows < 1 || rows > 4) return FYTIM_ERR_INVALID;
    ft->header_rows = rows;
    return FYTIM_OK;
}

enum fytim_result fytim_set_status_row(struct fytim *ft, int row, const char *text)
{
    if(!ft || row < 0 || row > 1) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&ft->status[row], text);
}

enum fytim_result fytim_set_prompt_edge(struct fytim *ft, const char *edge)
{
    if(!ft) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&ft->prompt_edge, edge && *edge ? edge : NULL);
}

/* The columns the edge of the prompt takes, whoever holds the keys. */
static int prompt_edge_cols(const struct fytim *ft)
{
    return ft->prompt_edge ? sgr_disp_width(ft->prompt_edge) : 0;
}

enum fytim_result fytim_set_marker(struct fytim *ft, const char *marker)
{
    if(!ft) return FYTIM_ERR_INVALID;
    return set_dup_sgr(&ft->marker, marker);   /* SGR-capable, validated */
}

static bool style_only_(void *user, const char *text, size_t len,
                        const struct fytim_sgr_style *style)
{
    bool *visible = user;
    (void)text; (void)style;
    if(len) *visible = true;
    return true;
}

enum fytim_result fytim_set_prompt_style(struct fytim *ft, const char *sgr)
{
    struct fytim_sgr_parser p;
    bool visible = false;

    if(!ft) return FYTIM_ERR_INVALID;
    if(!sgr){
        memset(&ft->prompt_style, 0, sizeof ft->prompt_style);
        ft->prompt_style_set = false;
        return FYTIM_OK;
    }
    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, sgr, strlen(sgr), style_only_, &visible);
    if(visible || p.disallowed_seen)
        return FYTIM_ERR_INVALID;
    ft->prompt_style = p.style;
    ft->prompt_style_set = true;
    return FYTIM_OK;
}

enum fytim_result fytim_set_prompt_bg(struct fytim *ft, uint32_t bg)
{
    if(!ft) return FYTIM_ERR_INVALID;
    ft->prompt_bg = bg;
    return FYTIM_OK;
}

enum fytim_result fytim_set_prompt_enabled(struct fytim *ft, bool enabled)
{
    if(!ft) return FYTIM_ERR_INVALID;
    ft->no_prompt = !enabled;
    return FYTIM_OK;
}

enum fytim_result fytim_set_chrome_style(struct fytim *ft,
        enum fytim_chrome_style slot, const char *sgr)
{
    struct fytim_sgr_parser p;
    bool visible = false;

    if(!ft || slot < 0 || slot >= FYTIM_CHROME_STYLE_COUNT)
        return FYTIM_ERR_INVALID;
    if(!sgr){
        memset(&ft->chrome_style[slot], 0, sizeof ft->chrome_style[slot]);
        ft->chrome_style_set[slot] = false;
        return FYTIM_OK;
    }
    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, sgr, strlen(sgr), style_only_, &visible);
    if(visible || p.disallowed_seen)
        return FYTIM_ERR_INVALID;
    ft->chrome_style[slot] = p.style;
    ft->chrome_style_set[slot] = true;
    return FYTIM_OK;
}

/* ---- input -------------------------------------------------------------- */

static void input_load(struct fytim *ft, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if(n >= sizeof ft->input) n = sizeof ft->input - 1;
    if(n) memmove(ft->input, s, n);
    ft->input[n] = '\0';
    ft->pst.cursor = n;
    ft->pst.scroll_y = 0;
    /* A line that the host sets was asked of nobody. */
    free(ft->comp_missed);
    ft->comp_missed = NULL;
}

enum fytim_result fytim_set_input(struct fytim *ft, const char *text)
{
    if(!ft) return FYTIM_ERR_INVALID;
    input_load(ft, text);
    complete_leave(ft);
    complete_seen(ft);
    return FYTIM_OK;
}

enum fytim_result fytim_input_insert(struct fytim *ft, const char *text)
{
    size_t n, len, at;

    if(!ft || !text || !*text) return FYTIM_ERR_INVALID;
    n = strlen(text);
    len = strlen(ft->input);
    at = ft->pst.cursor <= len ? ft->pst.cursor : len;
    if(n >= sizeof ft->input - len) return FYTIM_ERR_NOMEM;
    memmove(ft->input + at + n, ft->input + at, len - at + 1);
    memcpy(ft->input + at, text, n);
    ft->pst.cursor = at + n;
    complete_leave(ft);
    complete_seen(ft);
    return FYTIM_OK;
}

const char *fytim_input(const struct fytim *ft)
{
    return ft ? ft->input : "";
}

static const struct { const char *name; TimuiKey key; } key_names_[] = {
    { "Escape", TIMUI_KEY_ESCAPE }, { "Enter", TIMUI_KEY_ENTER },
    { "Tab", TIMUI_KEY_TAB }, { "Backspace", TIMUI_KEY_BACKSPACE },
    { "Delete", TIMUI_KEY_DELETE }, { "Insert", TIMUI_KEY_INSERT },
    { "Up", TIMUI_KEY_UP }, { "Down", TIMUI_KEY_DOWN },
    { "Left", TIMUI_KEY_LEFT }, { "Right", TIMUI_KEY_RIGHT },
    { "Home", TIMUI_KEY_HOME }, { "End", TIMUI_KEY_END },
    { "PageUp", TIMUI_KEY_PAGE_UP }, { "PageDown", TIMUI_KEY_PAGE_DOWN },
    { "F1", TIMUI_KEY_F1 }, { "F2", TIMUI_KEY_F2 }, { "F3", TIMUI_KEY_F3 },
    { "F4", TIMUI_KEY_F4 }, { "F5", TIMUI_KEY_F5 }, { "F6", TIMUI_KEY_F6 },
    { "F7", TIMUI_KEY_F7 }, { "F8", TIMUI_KEY_F8 }, { "F9", TIMUI_KEY_F9 },
    { "F10", TIMUI_KEY_F10 }, { "F11", TIMUI_KEY_F11 }, { "F12", TIMUI_KEY_F12 },
};

static void key_binding_canon_(struct fytim_key_binding *b);

/* Parse a key name into @b; false for a name that is not a key. */
static bool key_binding_parse_(const char *name, struct fytim_key_binding *b)
{
    const char *p = name;
    size_t i;

    memset(b, 0, sizeof *b);
    if(!name || !*name || strlen(name) > FYTIM_KEY_NAME_MAX) return false;
    for(;;){
        if(!strncmp(p, "Ctrl-", 5) && p[5]){ b->mods |= TIMUI_MOD_CTRL; p += 5; }
        else if(!strncmp(p, "Alt-", 4) && p[4]){ b->mods |= TIMUI_MOD_ALT; p += 4; }
        else if(!strncmp(p, "Shift-", 6) && p[6]){ b->mods |= TIMUI_MOD_SHIFT; p += 6; }
        else break;
    }
    for(i = 0; i < sizeof key_names_ / sizeof key_names_[0]; i++)
        if(!strcmp(p, key_names_[i].name)){
            b->key = key_names_[i].key;
            break;
        }
    if(b->key == TIMUI_KEY_UNKNOWN){
        if(!strcmp(p, "Space")) b->cp = ' ';
        else if(p[0] > 0x20 && p[0] < 0x7f && !p[1]) b->cp = (unsigned char)p[0];
        else return false;
        /* A chord arrives with the letter in lower case. */
        if((b->mods & TIMUI_MOD_CTRL) && b->cp >= 'A' && b->cp <= 'Z')
            b->cp += 'a' - 'A';
        /*
         * A terminal sends these chords as the key they are the code of, so
         * they are that key: Ctrl-I is Tab, Ctrl-M is Enter and Ctrl-[ is
         * Escape.
         */
        if((b->mods & TIMUI_MOD_CTRL) && !(b->mods & (TIMUI_MOD_ALT |
                                                     TIMUI_MOD_SHIFT))){
            if(b->cp == 'i') b->key = TIMUI_KEY_TAB;
            else if(b->cp == 'm') b->key = TIMUI_KEY_ENTER;
            else if(b->cp == '[') b->key = TIMUI_KEY_ESCAPE;
            if(b->key != TIMUI_KEY_UNKNOWN){
                b->cp = 0;
                b->mods &= ~(uint32_t)TIMUI_MOD_CTRL;
            }
        }
    }
    key_binding_canon_(b);
    return true;
}

static bool key_binding_same_(const struct fytim_key_binding *a,
                              const struct fytim_key_binding *b)
{
    return a->key == b->key && a->cp == b->cp && a->mods == b->mods;
}

static bool chord_same_(const struct fytim_chord *a, const struct fytim_chord *b)
{
    int i;

    if(a->n != b->n) return false;
    for(i = 0; i < a->n; i++)
        if(!key_binding_same_(&a->keys[i], &b->keys[i])) return false;
    return true;
}

/* Parse keys named in order, apart by blanks, into @c. */
static bool chord_parse_(const char *name, struct fytim_chord *c)
{
    char key[FYTIM_KEY_NAME_MAX + 1];
    const char *p = name, *e;
    size_t len;

    memset(c, 0, sizeof *c);
    if(!name || !*name || strlen(name) > FYTIM_BINDING_NAME_MAX) return false;
    while(*p){
        e = strchr(p, ' ');
        len = e ? (size_t)(e - p) : strlen(p);
        if(!len || len > FYTIM_KEY_NAME_MAX || c->n >= FYTIM_CHORD_MAX)
            return false;
        memcpy(key, p, len);
        key[len] = '\0';
        if(!key_binding_parse_(key, &c->keys[c->n])) return false;
        c->n++;
        p = e ? e + 1 : p + len;
        if(e && !*p) return false;
    }
    return true;
}

/*
 * The form of a key in which equal keys are equal bytes. Shift counts for a
 * named key and for a chord, where it tells Ctrl-T from Ctrl-Shift-T; on a
 * typed character the case already says it. A chord arrives with its letter
 * in lower case.
 */
static void key_binding_canon_(struct fytim_key_binding *b)
{
    b->mods &= TIMUI_MOD_CTRL | TIMUI_MOD_ALT | TIMUI_MOD_SHIFT;
    if(b->key != TIMUI_KEY_UNKNOWN){
        b->cp = 0;              /* a named key has no character */
        return;
    }
    if((b->mods & TIMUI_MOD_CTRL) && b->cp >= 'A' && b->cp <= 'Z')
        b->cp += 'a' - 'A';
    /* The codes 0x1c to 0x1f are Ctrl-\, Ctrl-], Ctrl-^ and Ctrl-_: the
     * input parser gives the code and not the character. */
    if(b->cp >= 0x1c && b->cp <= 0x1f){
        b->cp += 0x40;
        b->mods |= TIMUI_MOD_CTRL;
    }
    if(!(b->mods & (TIMUI_MOD_CTRL | TIMUI_MOD_ALT)))
        b->mods &= ~(uint32_t)TIMUI_MOD_SHIFT;
}

static uint32_t key_binding_hash_(const struct fytim_key_binding *b)
{
    uint32_t h = (uint32_t)b->key * 0x9e3779b1u;

    h ^= b->cp * 0x85ebca6bu;
    h ^= b->mods * 0xc2b2ae35u;
    return h ^ (h >> 15);
}

/* The filter of the core: a bound key becomes FYTIM_EVENT_KEY. A surface that
 * holds the keys gets every key, bound or not. */
static void key_put(struct key_out *k, const char *bytes, size_t n);
static void key_put_str(struct key_out *k, const char *s);
static const char *key_sequence(TimuiKey key);
static char key_control_byte(uint32_t cp);

/*
 * The bytes that decode to the same key again: a named key keeps its
 * modifiers, as xterm and CSI u send them, because the next frame reads the
 * bytes with the same parser.
 */
static void key_hold_(struct key_out *k, TimuiKey key, uint32_t cp,
                      uint32_t mods)
{
    static const struct { TimuiKey key; const char *seq; } csi[] = {
        { TIMUI_KEY_UP, "A" }, { TIMUI_KEY_DOWN, "B" },
        { TIMUI_KEY_RIGHT, "C" }, { TIMUI_KEY_LEFT, "D" },
        { TIMUI_KEY_HOME, "H" }, { TIMUI_KEY_END, "F" },
    };
    static const struct { TimuiKey key; int code; } tilde[] = {
        { TIMUI_KEY_INSERT, 2 }, { TIMUI_KEY_DELETE, 3 },
        { TIMUI_KEY_PAGE_UP, 5 }, { TIMUI_KEY_PAGE_DOWN, 6 },
    };
    static const struct { TimuiKey key; int code; } csiu[] = {
        { TIMUI_KEY_TAB, 9 }, { TIMUI_KEY_ENTER, 13 },
        { TIMUI_KEY_ESCAPE, 27 }, { TIMUI_KEY_BACKSPACE, 127 },
    };
    unsigned m = 1 + (mods & (TIMUI_MOD_SHIFT | TIMUI_MOD_ALT | TIMUI_MOD_CTRL));
    char seq[32], utf8[4], ctl;
    const char *named;
    size_t i;

    if(key == TIMUI_KEY_UNKNOWN){
        if(!mods){
            key_put(k, utf8, fytim_utf8_put_(utf8, cp));
            return;
        }
        ctl = (mods & TIMUI_MOD_CTRL) ? key_control_byte(cp) : 0;
        if(mods & TIMUI_MOD_ALT) key_put_str(k, "\x1b");
        if(ctl) key_put(k, &ctl, 1);
        else key_put(k, utf8, fytim_utf8_put_(utf8, cp));
        return;
    }
    if(m > 1){
        for(i = 0; i < sizeof csi / sizeof csi[0]; i++)
            if(csi[i].key == key){
                snprintf(seq, sizeof seq, "\x1b[1;%u%s", m, csi[i].seq);
                key_put_str(k, seq);
                return;
            }
        for(i = 0; i < sizeof tilde / sizeof tilde[0]; i++)
            if(tilde[i].key == key){
                snprintf(seq, sizeof seq, "\x1b[%d;%u~", tilde[i].code, m);
                key_put_str(k, seq);
                return;
            }
        for(i = 0; i < sizeof csiu / sizeof csiu[0]; i++)
            if(csiu[i].key == key){
                snprintf(seq, sizeof seq, "\x1b[%d;%uu", csiu[i].code, m);
                key_put_str(k, seq);
                return;
            }
    }
    named = key_sequence(key);
    if(named) key_put_str(k, named);
}

/* ---- modes -------------------------------------------------------------- */

/* The context of a key that runs an action. */
struct key_ctx {
    TimuiKey key;
    uint32_t cp;
    uint32_t mods;
};

/*
 * The host acts on Escape with the input as it stands at the key: what is
 * typed after it waits for the next frame, e.g. Escape and "/status" in one
 * read must not clear "/status".
 */
static bool act_interrupt_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    ev_push(ft, FYTIM_EVENT_INTERRUPT, NULL, 0, 0, 0);
    ft->focus_hold = true;
    return true;
}

/*
 * The keyboard protocol reports ^C as a key, so the terminal never turns it
 * into SIGINT. A host that asked for the signal gets it the same way.
 */
static bool act_interrupt_tty_(struct fytim *ft, const struct key_ctx *kc)
{
    if(ft->intr_signal) raise(SIGINT);
    else return act_interrupt_(ft, kc);
    return true;
}

static bool act_quit_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    /* On a line with text the key is the editor's. */
    if(ft->input[0]) return false;
    ev_push(ft, FYTIM_EVENT_QUIT, NULL, 0, 0, 0);
    return true;
}

static bool act_redraw_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    timui_full_redraw(ft->ui);
    ev_push(ft, FYTIM_EVENT_REDRAW, NULL, 0, 0, 0);
    return true;
}

static bool act_edit_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    ev_push(ft, FYTIM_EVENT_EDIT, NULL, 0, 0, 0);
    return true;
}

static bool act_zoom_rows_next_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    ev_push(ft, FYTIM_EVENT_ZOOM_ROWS_NEXT, NULL, 0, 0, 0);
    return true;
}

/* After a focus key the input of the frame is the next owner's. */
static bool act_focus_next_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    ev_push(ft, FYTIM_EVENT_FOCUS_NEXT, NULL, 0, 0, 0);
    ft->focus_hold = true;
    return true;
}

static void surface_keys_emit(struct fytim *ft, struct key_out *k,
                              enum fytim_paste_part part);
static void hist_prev(struct fytim *ft);
static void hist_next(struct fytim *ft);
static int cursor_on_first_line(const struct fytim *ft);
static int cursor_on_last_line(const struct fytim *ft);

static bool act_history_prev_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    hist_prev(ft);
    return true;
}

static bool act_history_next_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    hist_next(ft);
    return true;
}

/* From the first line only: elsewhere the key moves the cursor. */
static bool act_history_prev_edge_(struct fytim *ft, const struct key_ctx *kc)
{
    if(!cursor_on_first_line(ft)) return false;
    return act_history_prev_(ft, kc);
}

static bool act_history_next_edge_(struct fytim *ft, const struct key_ctx *kc)
{
    if(!cursor_on_last_line(ft)) return false;
    return act_history_next_(ft, kc);
}

/* The host moves the text of the region, or whatever it chooses. */
static void scrollback_push_(struct fytim *ft, int delta)
{
    struct fytim_event *sev;

    fytim_selection_clear(ft);
    ev_push(ft, FYTIM_EVENT_SCROLLBACK, NULL, 0, 0, 0);
    sev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    if(sev->type == FYTIM_EVENT_SCROLLBACK) sev->delta = delta;
}

static bool act_scroll_page_up_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    scrollback_push_(ft, ft->term_h > 1 ? ft->term_h - 1 : 1);
    return true;
}

static bool act_scroll_page_down_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    scrollback_push_(ft, -(ft->term_h > 1 ? ft->term_h - 1 : 1));
    return true;
}

static void complete_move(struct fytim *ft, int delta);
static void complete_move_clamp(struct fytim *ft, int delta);
static int complete_page_rows(const struct fytim *ft);
static bool complete_extend(struct fytim *ft);
static bool complete_take(struct fytim *ft, int idx);

/*
 * Tab completes the line as it stands at the Tab: the text typed before it
 * reaches the editor in this frame, and what follows it waits for the next
 * one.
 */
static bool act_complete_open_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    if(!ft->complete_fn) return false;
    ft->comp_tab = true;
    ft->focus_hold = true;
    return true;
}

/*
 * One row has nothing to cycle to: the key completes with it. Several first
 * extend the line to what they share, as the key that opened the popup does,
 * and only then cycle.
 */
static bool act_complete_tab_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    if(ft->comp_n == 1) (void)complete_take(ft, 0);
    else if(!complete_extend(ft)) complete_move(ft, 1);
    return true;
}

static bool act_complete_next_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    complete_move(ft, 1);
    return true;
}

static bool act_complete_prev_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    complete_move(ft, -1);
    return true;
}

static bool act_complete_page_down_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    complete_move_clamp(ft, complete_page_rows(ft));
    return true;
}

static bool act_complete_page_up_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    complete_move_clamp(ft, -complete_page_rows(ft));
    return true;
}

static bool act_complete_accept_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    return complete_take(ft, ft->comp_idx);
}

/* Closing the popup interrupts nothing. */
static bool act_complete_cancel_(struct fytim *ft, const struct key_ctx *kc)
{
    (void)kc;
    complete_leave(ft);
    complete_seen(ft);
    return true;
}

static const struct fytim_action_def {
    const char *name;
    bool (*fn)(struct fytim *ft, const struct key_ctx *kc);
} actions_[] = {
    { "fytim.interrupt", act_interrupt_ },
    { "fytim.interrupt.tty", act_interrupt_tty_ },
    { "fytim.quit", act_quit_ },
    { "fytim.redraw", act_redraw_ },
    { "fytim.edit", act_edit_ },
    { "fytim.focus.next", act_focus_next_ },
    { "fytim.zoom-rows.next", act_zoom_rows_next_ },
    { "fytim.history.prev", act_history_prev_ },
    { "fytim.history.next", act_history_next_ },
    { "fytim.history.prev-edge", act_history_prev_edge_ },
    { "fytim.history.next-edge", act_history_next_edge_ },
    { "fytim.scroll.page-up", act_scroll_page_up_ },
    { "fytim.scroll.page-down", act_scroll_page_down_ },
    { "fytim.complete.open", act_complete_open_ },
    { "fytim.complete.tab", act_complete_tab_ },
    { "fytim.complete.next", act_complete_next_ },
    { "fytim.complete.prev", act_complete_prev_ },
    { "fytim.complete.page-down", act_complete_page_down_ },
    { "fytim.complete.page-up", act_complete_page_up_ },
    { "fytim.complete.accept", act_complete_accept_ },
    { "fytim.complete.cancel", act_complete_cancel_ },
};

#define ACTIONS_N (sizeof actions_ / sizeof actions_[0])

const char *fytim_action_name(size_t index)
{
    return index < ACTIONS_N ? actions_[index].name : NULL;
}

static const struct fytim_action_def *action_find_(const char *name)
{
    size_t i;

    for(i = 0; i < ACTIONS_N; i++)
        if(!strcmp(actions_[i].name, name)) return &actions_[i];
    return NULL;
}

static bool action_is_host_(const char *name)
{
    const char *p;

    if(!name || !*name || strlen(name) > FYTIM_ACTION_NAME_MAX) return false;
    if(!strncmp(name, "fytim.", 6)) return false;
    for(p = name; *p; p++)
        if((unsigned char)*p <= 0x20 || (unsigned char)*p >= 0x7f) return false;
    return true;
}

/* A built-in action, a name of the host, or "" to unbind. */
static bool action_valid_(const char *name)
{
    if(!name || !*name) return true;
    return action_find_(name) || action_is_host_(name);
}

/*
 * The built-in modes and their keys, as the library had them before they
 * were data. An action of the host takes the key from the editor and reports
 * it as FYTIM_EVENT_KEY.
 */
struct mode_default {
    const char *key;
    const char *action;
};

static const struct mode_default prompt_defaults_[] = {
    { "Escape", "fytim.interrupt" },
    { "Ctrl-c", "fytim.interrupt.tty" },
    { "Ctrl-d", "fytim.quit" },
    { "Ctrl-l", "fytim.redraw" },
    { "Ctrl-g", "fytim.edit" },
    { "Ctrl-t", "fytim.focus.next" },
    { "Ctrl-Tab", "fytim.focus.next" },
    { "Ctrl-Shift-t", "fytim.zoom-rows.next" },
    { "Tab", "fytim.complete.open" },
    { "Ctrl-p", "fytim.history.prev" },
    { "Ctrl-n", "fytim.history.next" },
    { "Up", "fytim.history.prev-edge" },
    { "Down", "fytim.history.next-edge" },
    { "PageUp", "fytim.scroll.page-up" },
    { "PageDown", "fytim.scroll.page-down" },
};

static const struct mode_default completion_defaults_[] = {
    { "Tab", "fytim.complete.tab" },
    { "Shift-Tab", "fytim.complete.prev" },
    { "Down", "fytim.complete.next" },
    { "Up", "fytim.complete.prev" },
    { "PageDown", "fytim.complete.page-down" },
    { "PageUp", "fytim.complete.page-up" },
    { "Enter", "fytim.complete.accept" },
    { "Escape", "fytim.complete.cancel" },
};

/* A surface that holds the keys passes every key but these. */
static const struct mode_default surface_defaults_[] = {
    { "Ctrl-Tab", "fytim.focus.next" },
    { "Ctrl-Shift-t", "fytim.zoom-rows.next" },
};

static const struct {
    const char *name;
    const char *parent;
    const struct mode_default *keys;
    size_t n;
} builtin_modes_[] = {
    { "prompt", "", prompt_defaults_,
      sizeof prompt_defaults_ / sizeof prompt_defaults_[0] },
    { "completion", "prompt", completion_defaults_,
      sizeof completion_defaults_ / sizeof completion_defaults_[0] },
    { "surface", "", surface_defaults_,
      sizeof surface_defaults_ / sizeof surface_defaults_[0] },
};

#define BUILTIN_MODES_N (sizeof builtin_modes_ / sizeof builtin_modes_[0])

static bool mode_name_valid_(const char *name)
{
    const char *p;

    if(!name || !*name || strlen(name) > FYTIM_MODE_NAME_MAX) return false;
    for(p = name; *p; p++)
        if(!isalnum((unsigned char)*p) && *p != '-' && *p != '_' &&
           *p != '.' && *p != ':')
            return false;
    return true;
}

static struct fytim_mode *mode_find_(const struct fytim *ft, const char *name)
{
    size_t i;

    for(i = 0; i < ft->nmodes; i++)
        if(!strcmp(ft->modes[i]->name, name)) return ft->modes[i];
    return NULL;
}

static void mode_free_(struct fytim_mode *m)
{
    if(!m) return;
    free(m->slots);
    free(m->nodes);
    free(m->index);
    free(m);
}

static void modes_free_(struct fytim *ft)
{
    size_t i;

    for(i = 0; i < ft->nmodes; i++) mode_free_(ft->modes[i]);
    ft->nmodes = 0;
}

static uint32_t chord_hash_(const struct fytim_key_binding *keys, int n)
{
    uint32_t h = 0x811c9dc5u;
    int i;

    for(i = 0; i < n; i++)
        h = (h ^ key_binding_hash_(&keys[i])) * 0x01000193u;
    return h ^ (h >> 13);
}

/* The node of the sequence @keys in @m itself; NULL for none. */
static const struct fytim_chord_node *
mode_node_(const struct fytim_mode *m, const struct fytim_key_binding *keys,
           int n, uint32_t h)
{
    const struct fytim_chord_node *nd;
    uint32_t e;
    int i;

    if(!m->index) return NULL;
    for(e = h & m->index_mask; m->index[e]; e = (e + 1) & m->index_mask){
        nd = &m->nodes[m->index[e] - 1];
        if(nd->seq.n != n) continue;
        for(i = 0; i < n; i++)
            if(!key_binding_same_(&nd->seq.keys[i], &keys[i])) break;
        if(i == n) return nd;
    }
    return NULL;
}

/*
 * The node of a sequence in @m or, when @m has none, in the modes it
 * inherits. This runs for every key typed: it hashes the sequence once and
 * probes a table for each mode of the chain.
 */
static const struct fytim_chord_node *
keymap_find_(const struct fytim_mode *m, const struct fytim_key_binding *keys,
             int n)
{
    const struct fytim_chord_node *nd;
    uint32_t h = chord_hash_(keys, n);
    int depth;

    for(depth = 0; m && depth < FYTIM_MODES_MAX; m = m->parent, depth++){
        nd = mode_node_(m, keys, n, h);
        if(nd) return nd;
    }
    return NULL;
}

/* Run an action. False: the key is not taken and goes on. */
static bool action_run_(struct fytim *ft, const char *action,
                        const struct key_ctx *kc)
{
    const struct fytim_action_def *def;
    char *name;

    def = action_find_(action);
    if(def) return def->fn(ft, kc);
    name = strdup(action);
    /* Without memory the key goes to the prompt rather than nowhere. */
    if(!name) return false;
    ev_push(ft, FYTIM_EVENT_KEY, name, strlen(name), 0, 0);
    return true;
}

static uint64_t clock_ms_(const struct fytim *ft)
{
    struct timespec ts;

    if(ft->clock_fn) return ft->clock_fn(ft->clock_user);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* End the chord that has begun; the host is told when @notify. */
static void chord_clear_(struct fytim *ft, bool notify)
{
    if(!ft->chord_n) return;
    ft->chord_n = 0;
    ft->chord_mode = NULL;
    ft->chord_text[0] = '\0';
    if(notify) ev_push(ft, FYTIM_EVENT_CHORD, NULL, 0, 0, 0);
}

static bool chord_expired_(const struct fytim *ft)
{
    return ft->chord_timeout_ms &&
           clock_ms_(ft) - ft->chord_time >= ft->chord_timeout_ms;
}

/* The chord has begun with @k, and ends with the keys of @nd. */
static void chord_arm_(struct fytim *ft, struct fytim_mode *m,
                       const struct fytim_key_binding *k,
                       const struct fytim_chord_node *nd)
{
    char *text;

    ft->chord_keys[ft->chord_n++] = *k;
    ft->chord_mode = m;
    ft->chord_time = clock_ms_(ft);
    snprintf(ft->chord_text, sizeof ft->chord_text, "%s", nd->text);
    text = strdup(nd->text);
    if(text) ev_push(ft, FYTIM_EVENT_CHORD, text, strlen(text), 0, 0);
}

/*
 * One key in mode @m. A key that begins a chord, or continues the chord that
 * has begun, is taken; a key that the chord does not continue ends it and is
 * looked up again alone. A key that is a binding and begins a longer one runs
 * its action at once and keeps the chord open, so a single press waits for
 * nothing. When @flush is not NULL the bytes it holds are given to the host
 * before an action runs. Returns whether the key was taken.
 */
static int key_dispatch_(struct fytim *ft, struct fytim_mode *m, TimuiKey key,
                         uint32_t cp, uint32_t mods, struct key_out *flush)
{
    struct fytim_key_binding seq[FYTIM_CHORD_MAX], k = { key, cp, mods };
    const struct fytim_chord_node *nd;
    struct key_ctx kc = { key, cp, mods };
    bool taken;

    key_binding_canon_(&k);
    if(ft->chord_n && (ft->chord_mode != m || chord_expired_(ft)))
        chord_clear_(ft, true);
    for(;;){
        memcpy(seq, ft->chord_keys, (size_t)ft->chord_n * sizeof seq[0]);
        seq[ft->chord_n] = k;
        nd = keymap_find_(m, seq, ft->chord_n + 1);
        if(nd || !ft->chord_n) break;
        chord_clear_(ft, true);
    }
    if(!nd) return 0;
    taken = nd->prefix;
    if(nd->has_action && nd->action[0]){
        if(flush) surface_keys_emit(ft, flush, FYTIM_PASTE_NONE);
        taken = action_run_(ft, nd->action, &kc) || nd->prefix;
    }
    if(nd->prefix && taken){
        chord_arm_(ft, m, &k, nd);
        return 1;
    }
    chord_clear_(ft, true);
    return taken;
}

/* The library must keep a key that leaves the program. */
static bool slots_can_leave_(const struct fytim_keymap_slot *slots, size_t n)
{
    size_t i;

    for(i = 0; i < n; i++)
        if(!strcmp(slots[i].action, "fytim.interrupt") ||
           !strcmp(slots[i].action, "fytim.interrupt.tty") ||
           !strcmp(slots[i].action, "fytim.quit"))
            return true;
    return false;
}

/* The length of the text of the first @k keys of a binding named @text. */
static size_t chord_text_len_(const char *text, int k)
{
    size_t i;

    for(i = 0; text[i]; i++)
        if(text[i] == ' ' && --k == 0) break;
    return i;
}

/* The node of @c in @nodes, which it adds when the table has none. */
static struct fytim_chord_node *
nodes_get_(struct fytim_chord_node *nodes, size_t *nnodes, uint32_t *index,
           size_t mask, const struct fytim_chord *c, const char *text,
           size_t textlen)
{
    struct fytim_chord_node *nd;
    uint32_t e = chord_hash_(c->keys, c->n) & mask;

    for(; index[e]; e = (e + 1) & mask){
        nd = &nodes[index[e] - 1];
        if(chord_same_(&nd->seq, c)) return nd;
    }
    nd = &nodes[(*nnodes)++];
    nd->seq = *c;
    memcpy(nd->text, text, textlen);
    nd->text[textlen] = '\0';
    index[e] = (uint32_t)*nnodes;
    return nd;
}

/*
 * Take @slots (owned) as the bindings of @m and index them: every binding
 * and every prefix of one is a node. The index is at most half full, so a
 * probe ends at an empty entry. Without memory the mode keeps its old keys
 * and false is returned.
 */
static bool mode_set_slots_(struct fytim_mode *m,
                            struct fytim_keymap_slot *slots, size_t n)
{
    struct fytim_chord_node *nodes = NULL, *nd;
    uint32_t *index = NULL;
    struct fytim_chord c;
    size_t cap = 0, nnodes = 0, i, len;
    const char *p;
    int k;

    if(n){
        for(cap = 8; cap < n * FYTIM_CHORD_MAX * 2; cap <<= 1)
            ;
        nodes = calloc(n * FYTIM_CHORD_MAX, sizeof *nodes);
        index = calloc(cap, sizeof *index);
        if(!nodes || !index){
            free(nodes);
            free(index);
            free(slots);
            return false;
        }
        for(i = 0; i < n; i++){
            c = slots[i].seq;
            p = slots[i].text;
            for(k = 1; k <= c.n; k++){
                struct fytim_chord pre = c;

                pre.n = k;
                len = chord_text_len_(p, k);
                nd = nodes_get_(nodes, &nnodes, index, cap - 1, &pre, p, len);
                if(k < c.n){
                    nd->prefix = true;
                }else{
                    nd->has_action = true;
                    memcpy(nd->action, slots[i].action, sizeof nd->action);
                }
            }
        }
    }
    free(m->slots);
    free(m->nodes);
    free(m->index);
    m->slots = slots;
    m->nslots = n;
    m->nodes = nodes;
    m->nnodes = nnodes;
    m->index = index;
    m->index_mask = cap ? cap - 1 : 0;
    return true;
}

static struct fytim_mode *mode_create_(struct fytim *ft, const char *name,
                                       const char *parent)
{
    struct fytim_mode *m;

    if(ft->nmodes >= FYTIM_MODES_MAX) return NULL;
    m = calloc(1, sizeof *m);
    if(!m) return NULL;
    snprintf(m->name, sizeof m->name, "%s", name);
    m->parent = parent && *parent ? mode_find_(ft, parent) : NULL;
    ft->modes[ft->nmodes++] = m;
    return m;
}

enum fytim_result fytim_key_valid(const char *name)
{
    struct fytim_chord c;

    return chord_parse_(name, &c) ? FYTIM_OK : FYTIM_ERR_INVALID;
}

enum fytim_result fytim_mode_bind(struct fytim *ft, const char *mode,
                                  const struct fytim_keymap_entry *entries,
                                  size_t count)
{
    struct fytim_chord seqs[FYTIM_MODE_KEYS_MAX];
    struct fytim_keymap_slot *slots;
    struct fytim_mode *m;
    size_t i, j, n;

    if(!ft || !mode_name_valid_(mode) || (count && !entries) ||
       count > FYTIM_MODE_KEYS_MAX)
        return FYTIM_ERR_INVALID;
    for(i = 0; i < count; i++){
        if(!chord_parse_(entries[i].key, &seqs[i]) ||
           !action_valid_(entries[i].action))
            return FYTIM_ERR_INVALID;
        /* A program holds the keys of a surface: it cannot lose the first
         * of a chord. */
        if(!strcmp(mode, "surface") && seqs[i].n > 1) return FYTIM_ERR_INVALID;
        for(j = 0; j < i; j++)
            if(chord_same_(&seqs[i], &seqs[j])) return FYTIM_ERR_INVALID;
    }
    m = mode_find_(ft, mode);
    if(!m && ft->nmodes >= FYTIM_MODES_MAX) return FYTIM_ERR_INVALID;
    slots = calloc((m ? m->nslots : 0) + count + 1, sizeof *slots);
    if(!slots) return FYTIM_ERR_NOMEM;
    n = 0;
    if(m && m->nslots){
        memcpy(slots, m->slots, m->nslots * sizeof *slots);
        n = m->nslots;
    }
    for(i = 0; i < count; i++){
        for(j = 0; j < n; j++)
            if(chord_same_(&slots[j].seq, &seqs[i])) break;
        if(j == n) n++;
        slots[j].seq = seqs[i];
        snprintf(slots[j].text, sizeof slots[j].text, "%s", entries[i].key);
        snprintf(slots[j].action, sizeof slots[j].action, "%s",
                 entries[i].action ? entries[i].action : "");
    }
    if(n > FYTIM_MODE_KEYS_MAX ||
       (!strcmp(mode, "prompt") && !slots_can_leave_(slots, n))){
        free(slots);
        return FYTIM_ERR_INVALID;
    }
    if(!m) m = mode_create_(ft, mode, "");
    if(!m){
        free(slots);
        return FYTIM_ERR_NOMEM;
    }
    return mode_set_slots_(m, slots, n) ? FYTIM_OK : FYTIM_ERR_NOMEM;
}

enum fytim_result fytim_mode_reset(struct fytim *ft, const char *mode,
                                   int defaults)
{
    struct fytim_keymap_entry e[FYTIM_MODE_KEYS_MAX];
    struct fytim_mode *m;
    size_t i, b;

    if(!ft || !mode_name_valid_(mode)) return FYTIM_ERR_INVALID;
    m = mode_find_(ft, mode);
    if(!m) return FYTIM_ERR_INVALID;
    for(b = 0; b < BUILTIN_MODES_N; b++)
        if(!strcmp(builtin_modes_[b].name, mode)) break;
    if(b == BUILTIN_MODES_N)
        return mode_set_slots_(m, NULL, 0) ? FYTIM_OK : FYTIM_ERR_NOMEM;
    if(!defaults){
        /* Nothing is bound, so a prompt would have no way out. */
        if(b == 0) return FYTIM_ERR_INVALID;
        return mode_set_slots_(m, NULL, 0) ? FYTIM_OK : FYTIM_ERR_NOMEM;
    }
    for(i = 0; i < builtin_modes_[b].n; i++){
        e[i].key = builtin_modes_[b].keys[i].key;
        e[i].action = builtin_modes_[b].keys[i].action;
    }
    if(!mode_set_slots_(m, NULL, 0)) return FYTIM_ERR_NOMEM;
    m->parent = *builtin_modes_[b].parent ?
                mode_find_(ft, builtin_modes_[b].parent) : NULL;
    return fytim_mode_bind(ft, mode, e, builtin_modes_[b].n);
}

enum fytim_result fytim_mode_set_parent(struct fytim *ft, const char *mode,
                                        const char *parent)
{
    const struct fytim_mode *p;
    struct fytim_mode *m, *np;
    int depth;

    if(!ft || !mode_name_valid_(mode)) return FYTIM_ERR_INVALID;
    m = mode_find_(ft, mode);
    if(!m) return FYTIM_ERR_INVALID;
    if(!parent || !*parent){
        m->parent = NULL;
        return FYTIM_OK;
    }
    if(!mode_name_valid_(parent)) return FYTIM_ERR_INVALID;
    np = mode_find_(ft, parent);
    if(!np) return FYTIM_ERR_INVALID;
    /* A mode cannot inherit from itself, directly or by a chain. */
    for(p = np, depth = 0; p && depth <= FYTIM_MODES_MAX; p = p->parent, depth++)
        if(p == m) return FYTIM_ERR_INVALID;
    m->parent = np;
    return FYTIM_OK;
}

enum fytim_result fytim_set_mode(struct fytim *ft, const char *mode)
{
    struct fytim_mode *m;

    if(!ft) return FYTIM_ERR_INVALID;
    if(!mode || !*mode) mode = "prompt";
    if(!mode_name_valid_(mode)) return FYTIM_ERR_INVALID;
    m = mode_find_(ft, mode);
    if(!m) return FYTIM_ERR_INVALID;
    if(ft->mode != m) chord_clear_(ft, true);
    ft->mode = m;
    return FYTIM_OK;
}

const char *fytim_mode(const struct fytim *ft)
{
    return ft && ft->mode ? ft->mode->name : "";
}

enum fytim_result fytim_set_idle_poll_ms(struct fytim *ft, int ms)
{
    if(!ft || ms == 0) return FYTIM_ERR_INVALID;
    ft->idle_poll_ms = ms < 0 ? -1 : ms;
    return FYTIM_OK;
}

enum fytim_result fytim_set_chord_timeout(struct fytim *ft, unsigned ms)
{
    if(!ft) return FYTIM_ERR_INVALID;
    ft->chord_timeout_ms = ms;
    return FYTIM_OK;
}

enum fytim_result fytim_set_clock(struct fytim *ft, fytim_clock_fn fn,
                                  void *user)
{
    if(!ft) return FYTIM_ERR_INVALID;
    ft->clock_fn = fn;
    ft->clock_user = fn ? user : NULL;
    return FYTIM_OK;
}

const char *fytim_chord_pending(const struct fytim *ft)
{
    return ft ? ft->chord_text : "";
}

int fytim_chord_remaining_ms(const struct fytim *ft)
{
    uint64_t gone;

    if(!ft || !ft->chord_n || !ft->chord_timeout_ms) return -1;
    gone = clock_ms_(ft) - ft->chord_time;
    return gone >= ft->chord_timeout_ms ? 0 :
           (int)(ft->chord_timeout_ms - gone);
}

/*
 * Whether the terminal can send @name: without the kitty keyboard protocol a
 * chord of Ctrl with Tab, Enter, Escape, Backspace, a digit or a symbol, any
 * Ctrl-Shift chord and Shift with Enter, Escape or Backspace arrive as
 * another key, or not at all.
 */
bool fytim_key_available(const struct fytim *ft, const char *name)
{
    const struct fytim_key_binding *b;
    struct fytim_chord c;
    int i;

    if(!ft || !ft->ui || !chord_parse_(name, &c)) return false;
    if(timui_caps_has(timui_caps(ft->ui), TIMUI_CAP_KITTY_KEYBOARD))
        return true;
    for(i = 0; i < c.n; i++){
        b = &c.keys[i];
        if((b->mods & TIMUI_MOD_CTRL) && (b->mods & TIMUI_MOD_SHIFT))
            return false;
        if(b->key == TIMUI_KEY_ENTER || b->key == TIMUI_KEY_ESCAPE ||
           b->key == TIMUI_KEY_BACKSPACE){
            if(b->mods & (TIMUI_MOD_CTRL | TIMUI_MOD_SHIFT)) return false;
        }else if(b->key == TIMUI_KEY_TAB){
            if(b->mods & TIMUI_MOD_CTRL) return false;
        }else if(b->key == TIMUI_KEY_UNKNOWN && (b->mods & TIMUI_MOD_CTRL) &&
                 !(b->cp >= 'a' && b->cp <= 'z') && !strchr("@[\\]^_", (int)b->cp))
            return false;
    }
    return true;
}

static bool modes_init_(struct fytim *ft)
{
    size_t b;

    for(b = 0; b < BUILTIN_MODES_N; b++){
        if(!mode_create_(ft, builtin_modes_[b].name, builtin_modes_[b].parent))
            return false;
        if(fytim_mode_reset(ft, builtin_modes_[b].name, 1) != FYTIM_OK)
            return false;
    }
    ft->mode = mode_find_(ft, "prompt");
    ft->mode_completion = mode_find_(ft, "completion");
    ft->mode_surface = mode_find_(ft, "surface");
    return true;
}

static int key_filter_(void *user, TimuiKey key, uint32_t cp, uint32_t mods)
{
    struct fytim *ft = user;
    size_t before;

    if(!ft || ft->keys) return 0;
    /* After a focus key the input of the frame is the next owner's. */
    if(ft->focus_hold){
        before = ft->held.len;
        key_hold_(&ft->held, key, cp, mods);
        if(ft->held.len == before) ft->held_lost = true;
        return 1;
    }
    /* An open popup has its own keys, and the prompt's behind them. */
    return key_dispatch_(ft, ft->comp_active ? ft->mode_completion : ft->mode,
                         key, cp, mods, NULL);
}

/* ---- history ------------------------------------------------------------ */

enum fytim_result fytim_history_add(struct fytim *ft, const char *line)
{
    char *dup;
    if(!ft || !line) return FYTIM_ERR_INVALID;
    if(ft->hist_n > 0 && strcmp(ft->hist[ft->hist_n - 1], line) == 0){
        ft->hist_pos = ft->hist_n;
        return FYTIM_OK;                 /* consecutive duplicates collapse */
    }
    if(ft->hist_n == ft->hist_max){      /* full: drop the oldest */
        free(ft->hist[0]);
        memmove(&ft->hist[0], &ft->hist[1],
                (size_t)(ft->hist_n - 1) * sizeof ft->hist[0]);
        ft->hist_n--;
    }
    if(ft->hist_n == ft->hist_cap){
        int ncap = ft->hist_cap ? ft->hist_cap * 2 : 16;
        char **nh = realloc(ft->hist, (size_t)ncap * sizeof *nh);
        if(!nh) return FYTIM_ERR_NOMEM;
        ft->hist = nh;
        ft->hist_cap = ncap;
    }
    dup = strdup(line);
    if(!dup) return FYTIM_ERR_NOMEM;
    ft->hist[ft->hist_n++] = dup;
    ft->hist_pos = ft->hist_n;
    return FYTIM_OK;
}

enum fytim_result fytim_history_set_max_len(struct fytim *ft, int max_len)
{
    if(!ft || max_len < 1) return FYTIM_ERR_INVALID;
    while(ft->hist_n > max_len){         /* shrink: oldest go first */
        free(ft->hist[0]);
        memmove(&ft->hist[0], &ft->hist[1],
                (size_t)(ft->hist_n - 1) * sizeof ft->hist[0]);
        ft->hist_n--;
    }
    ft->hist_max = max_len;
    if(ft->hist_pos > ft->hist_n) ft->hist_pos = ft->hist_n;
    return FYTIM_OK;
}

static void hist_prev(struct fytim *ft)
{
    if(ft->hist_pos == 0) return;
    if(ft->hist_pos == ft->hist_n){      /* leaving the live draft: keep it */
        free(ft->draft);
        ft->draft = strdup(ft->input);
        if(!ft->draft) return;
    }
    ft->hist_pos--;
    input_load(ft, ft->hist[ft->hist_pos]);
    complete_seen(ft);
}

static void hist_next(struct fytim *ft)
{
    if(ft->hist_pos >= ft->hist_n) return;
    ft->hist_pos++;
    input_load(ft, ft->hist_pos == ft->hist_n ? (ft->draft ? ft->draft : "")
                                              : ft->hist[ft->hist_pos]);
    complete_seen(ft);
}

/* Multiline guard: arrows browse history only from the edge lines. */
static int cursor_on_first_line(const struct fytim *ft)
{
    return memchr(ft->input, '\n', ft->pst.cursor) == NULL;
}
static int cursor_on_last_line(const struct fytim *ft)
{
    return strchr(ft->input + ft->pst.cursor, '\n') == NULL;
}

/* ---- completion --------------------------------------------------------- */

enum fytim_result fytim_set_complete_fn(struct fytim *ft,
                                        fytim_complete_fn fn, void *user)
{
    if(!ft) return FYTIM_ERR_INVALID;
    ft->complete_fn = fn;
    ft->complete_user = user;
    return FYTIM_OK;
}

static char *comp_dup_row(const char *s)
{
    char *d, *p;

    d = strdup(s);
    if(!d) return NULL;
    /* One row: a control character would move the cursor of the terminal. */
    for(p = d; *p; p++)
        if((unsigned char)*p < 0x20 || *p == 0x7f) *p = ' ';
    return d;
}

enum fytim_result fytim_completion_add_item(struct fytim_completions *c,
                                            const char *candidate,
                                            const char *label,
                                            const char *description)
{
    struct fytim *ft;
    struct comp_item it = { NULL, NULL, NULL };

    if(!c || !c->owner || !candidate) return FYTIM_ERR_INVALID;
    ft = c->owner;
    if(!ft->comp_collecting) return FYTIM_ERR_INVALID;   /* outside the callback */
    if(ft->comp_n == ft->comp_cap){
        int ncap = ft->comp_cap ? ft->comp_cap * 2 : 8;
        struct comp_item *nc = realloc(ft->comp, (size_t)ncap * sizeof *nc);
        if(!nc) return FYTIM_ERR_NOMEM;
        ft->comp = nc;
        ft->comp_cap = ncap;
    }
    it.cand = strdup(candidate);
    it.label = label ? comp_dup_row(label) : NULL;
    it.desc = description && description[0] ? comp_dup_row(description) : NULL;
    if(!it.cand || (label && !it.label) ||
       (description && description[0] && !it.desc)){
        free(it.cand);
        free(it.label);
        free(it.desc);
        return FYTIM_ERR_NOMEM;
    }
    ft->comp[ft->comp_n++] = it;
    return FYTIM_OK;
}

enum fytim_result fytim_completion_add(struct fytim_completions *c,
                                       const char *candidate)
{
    return fytim_completion_add_item(c, candidate, NULL, NULL);
}

enum fytim_result fytim_completion_set_anchor(struct fytim_completions *c,
                                              size_t offset)
{
    struct fytim *ft;

    if(!c || !c->owner) return FYTIM_ERR_INVALID;
    ft = c->owner;
    if(!ft->comp_collecting || offset > strlen(ft->input))
        return FYTIM_ERR_INVALID;
    ft->comp_anchor = offset;
    ft->comp_anchor_set = true;
    return FYTIM_OK;
}

enum fytim_result fytim_set_completion_rows(struct fytim *ft, int rows)
{
    if(!ft || rows < 1) return FYTIM_ERR_INVALID;
    ft->comp_rows_max = rows;
    return FYTIM_OK;
}

enum fytim_result fytim_set_completion_mark(struct fytim *ft, const char *mark)
{
    if(!ft) return FYTIM_ERR_INVALID;
    if(mark && *mark && sgr_disp_width(mark) != COMP_MARK_COLS)
        return FYTIM_ERR_INVALID;
    return set_dup_sgr(&ft->comp_mark, mark && *mark ? mark : NULL);
}

enum fytim_result fytim_set_completion_auto(struct fytim *ft, bool on)
{
    if(!ft) return FYTIM_ERR_INVALID;
    if(ft->comp_auto != on) complete_seen(ft);
    ft->comp_auto = on;
    return FYTIM_OK;
}

/* The line as it stands asks nothing of an automatic popup. */
static void complete_seen(struct fytim *ft)
{
    memcpy(ft->comp_seen, ft->input, strlen(ft->input) + 1);
    ft->comp_seen_set = true;
}

static void complete_leave(struct fytim *ft)
{
    ft->comp_active = 0;
    comp_free_candidates(ft);
    free(ft->comp_query);
    ft->comp_query = NULL;
}

/* Ask the host for the candidates of the line as it stands. */
static bool complete_collect(struct fytim *ft, bool tab)
{
    const char *sp;

    comp_free_candidates(ft);
    free(ft->comp_query);
    ft->comp_query = strdup(ft->input);
    if(!ft->comp_query) return false;
    ft->comp_anchor_set = false;
    ft->comp_collecting = 1;
    ft->complete_fn(ft->complete_user, ft->input, &ft->comps);
    ft->comp_collecting = 0;
    if(!ft->comp_anchor_set){
        sp = strrchr(ft->input, ' ');
        ft->comp_anchor = sp ? (size_t)(sp - ft->input) + 1 : 0;
    }
    ft->comp_idx = 0;
    ft->comp_top = 0;
    /* Remember a line that had no candidates: the host may have them when
     * it says so, and fytim_completion_refresh() asks again for that line. */
    free(ft->comp_missed);
    ft->comp_missed = NULL;
    if(!ft->comp_n){
        ft->comp_missed = strdup(ft->input);
        ft->comp_missed_tab = tab;
    }
    return ft->comp_n > 0;
}

/*
 * Extend the line to the longest common prefix of the candidates, when that
 * is longer than the line. The candidates stay as they are, and the line
 * counts as the query they answer. Returns whether the line changed, and
 * false when it could not keep the line, with the popup closed.
 */
static bool complete_extend(struct fytim *ft)
{
    size_t plen, common;
    char *q;
    int i;

    plen = strlen(ft->input);
    common = strlen(ft->comp[0].cand);
    for(i = 1; i < ft->comp_n; i++){
        size_t j = 0;
        while(j < common && ft->comp[i].cand[j] == ft->comp[0].cand[j]) j++;
        common = j;
    }
    if(common <= plen || common >= sizeof ft->input ||
       strncmp(ft->comp[0].cand, ft->input, plen))
        return false;
    memcpy(ft->input, ft->comp[0].cand, common);
    ft->input[common] = '\0';
    ft->pst.cursor = common;
    ft->pst.scroll_y = 0;
    q = strdup(ft->input);
    if(!q){
        complete_leave(ft);
        return false;
    }
    free(ft->comp_query);
    ft->comp_query = q;
    return true;
}

static void complete_tab(struct fytim *ft)
{
    if(!ft->complete_fn) return;
    if(!complete_collect(ft, true)){              /* nothing matches */
        complete_leave(ft);
        return;
    }
    if(ft->comp_n == 1){                          /* unique: complete outright */
        input_load(ft, ft->comp[0].cand);
        complete_leave(ft);
        return;
    }
    /* The line first extends to the longest common prefix, and the popup
     * then offers what is left to choose. */
    (void)complete_extend(ft);
    if(ft->comp_n > 0) ft->comp_active = 1;
}

/* Whether candidate @idx is the line, but for trailing blanks. */
static bool complete_is_line(const struct fytim *ft, int idx)
{
    const char *c = ft->comp[idx].cand;
    size_t cl = strlen(c), il = strlen(ft->input);

    while(cl && c[cl - 1] == ' ') cl--;
    while(il && ft->input[il - 1] == ' ') il--;
    return cl == il && !memcmp(c, ft->input, cl);
}

/* A popup that offers only what is typed offers nothing. */
static bool complete_only_line(const struct fytim *ft)
{
    return ft->comp_n == 1 && complete_is_line(ft, 0);
}

/* The line changed under an open popup: ask again, and close when nothing
 * but the line matches. */
static void complete_refresh(struct fytim *ft)
{
    if(!ft->comp_active || !ft->comp_query ||
       !strcmp(ft->comp_query, ft->input))
        return;
    complete_seen(ft);
    if(!complete_collect(ft, false) || complete_only_line(ft))
        complete_leave(ft);
}

/* An automatic popup opens on each edit of the line that has a candidate
 * other than the line itself. */
static void complete_auto(struct fytim *ft)
{
    if(!ft->comp_auto || ft->comp_active || !ft->complete_fn) return;
    if(ft->comp_seen_set && !strcmp(ft->comp_seen, ft->input)) return;
    complete_seen(ft);
    if(complete_collect(ft, false) && !complete_only_line(ft))
        ft->comp_active = 1;
    else complete_leave(ft);
}

enum fytim_result fytim_completion_refresh(struct fytim *ft)
{
    bool tab;

    if(!ft) return FYTIM_ERR_INVALID;
    if(!ft->complete_fn || ft->comp_collecting) return FYTIM_OK;
    if(ft->comp_active){                  /* the popup stands: ask again */
        if(!complete_collect(ft, false) || complete_only_line(ft))
            complete_leave(ft);
        return FYTIM_OK;
    }
    /* Only the line that found nothing is served, and once. */
    if(!ft->comp_missed || strcmp(ft->comp_missed, ft->input))
        return FYTIM_OK;
    tab = ft->comp_missed_tab;
    free(ft->comp_missed);
    ft->comp_missed = NULL;
    if(tab){
        complete_tab(ft);
    } else if(ft->comp_auto){
        ft->comp_seen_set = false;
        complete_auto(ft);
    }
    return FYTIM_OK;
}

static void complete_move(struct fytim *ft, int delta)
{
    if(ft->comp_n < 1) return;
    ft->comp_idx = (ft->comp_idx + delta + ft->comp_n) % ft->comp_n;
}

/* The rows the popup showed last, else the rows it shows at most. */
static int complete_page_rows(const struct fytim *ft)
{
    int rows = ft->comp_rect_seq == ft->draw_seq ? ft->comp_rect.h - 2
                                                 : ft->comp_rows_max;

    return rows > 0 ? rows : 1;
}

/* Move by @delta and stop at either end: a page does not wrap. */
static void complete_move_clamp(struct fytim *ft, int delta)
{
    int idx = ft->comp_idx + delta;

    if(idx >= ft->comp_n) idx = ft->comp_n - 1;
    if(idx < 0) idx = 0;
    ft->comp_idx = idx;
}

/*
 * Put candidate @idx into the line. Returns false when it changes nothing
 * but trailing blanks: the line is then what the user meant already.
 */
static bool complete_take(struct fytim *ft, int idx)
{
    bool changed = false;

    if(idx >= 0 && idx < ft->comp_n){
        changed = !complete_is_line(ft, idx);
        if(changed) input_load(ft, ft->comp[idx].cand);
    }
    complete_leave(ft);
    if(!changed) complete_seen(ft);
    return changed;
}

/*
 * The mouse over an open popup: the wheel moves the selection a row for each
 * step, and a click on a row takes it. A click outside the popup closes it
 * and goes on to what is under it. Returns whether the popup took the event.
 */
static bool complete_mouse(struct fytim *ft, TimuiFrame *f)
{
    const struct fytim_rect *r = &ft->comp_rect;
    int x = 0, y = 0, down = 0, wheel, row;
    bool inside;

    if(!ft->comp_active || ft->comp_rect_seq != ft->draw_seq) return false;
    wheel = timui_mouse_wheel(f);
    if(wheel){
        (void)timui_mouse_state(f, &x, &y, &down);
        if(x < r->x || x >= r->x + r->w || y < r->y || y >= r->y + r->h)
            return false;
        complete_move_clamp(ft, -wheel);
        return true;
    }
    if(!timui_mouse_clicked(f, &x, &y)) return false;
    inside = x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
    if(!inside){
        complete_leave(ft);
        complete_seen(ft);
        return false;
    }
    row = y - ft->comp_rect_row0;
    if(row >= 0 && row < r->h - 2 && x > r->x && x < r->x + r->w - 1)
        (void)complete_take(ft, ft->comp_top + row);
    return true;
}

/* ---- band drawing ------------------------------------------------------- */

/* Draw one SGR-styled string into the frame as cells, clipped to the row. */
/*
 * A ground is a colour, or FYTIM_COLOR_REVERSED for the one the terminal
 * draws text in. These take the value, not the thing wearing it: a tile and
 * the prompt stand on the same ground and are drawn by the same rules.
 */
struct ground {
    const struct fytim *ft;
    uint32_t bg;                   /* FYTIM_COLOR_DEFAULT: no ground */
    int mix;                       /* percent of it in a colour of the cell */
};

struct draw_run_ctx {
    TimuiCellBuffer *buf;
    /* @x is where the next glyph goes and @origin_x is where a row starts.
     * They differ for anything drawn away from the left edge - a tile of a
     * work pane - and a newline has to return to the region's edge and not
     * to the terminal's, or every row after the first lands on whatever
     * stands to the left. */
    int x, y, max_x, origin_x;
    /* Colors and attributes an SGR run leaves unset inherit the base style,
     * so inline chrome (for example a colored status margin) does not cancel
     * the row's dim/bold/reverse presentation. */
    TimuiStyle base;
    /* The ground the run stands on. A row of chrome is a row of what owns
     * it and does not keep a background of its own: the renderer that drew
     * it painted the theme's ground, which is what this replaces. */
    struct ground ground;
};
/* Indexed (16/256-palette) colors pass through AS INDEXED: the core
 * emits the classic 30-37/90-97 codes, so the terminal's own theme
 * palette applies. (They were once dropped to the default -- colorless
 * -- and briefly mapped to hard-coded xterm RGB.) */
static uint32_t sgr_color_(uint32_t c)
{
    if(c == FYTIM_COLOR_DEFAULT) return TIMUI_COLOR_DEFAULT;
    if(c & FYTIM_COLOR_INDEXED)  return TIMUI_COLOR_ANSI | (c & 0xFFu);
    return c;
}

/*
 * The tile's own ground, under a cell that has @bg. A cell with no colour of
 * its own takes the wash; one the program coloured keeps that colour, mixed
 * toward the wash. An indexed colour is a palette entry this library does not
 * know the value of, so there is nothing to mix and it is left alone.
 */
/* @bg mixed @mix percent toward @ground, which only 24-bit colour can say. */
static uint32_t ground_mix_(uint32_t ground, int mix, bool truecolor,
                            uint32_t bg)
{
    uint32_t out = 0;
    int i, a, b;

    if(!truecolor) return bg;
    for(i = 16; i >= 0; i -= 8){
        a = (int)((bg >> i) & 0xff);
        b = (int)((ground >> i) & 0xff);
        out |= (uint32_t)(a + (b - a) * mix / 100) << i;
    }
    return out;
}

/* The ground under a cell that has @bg of its own. */
static uint32_t ground_bg_(const struct ground *g, uint32_t bg)
{
    if(g->bg == FYTIM_COLOR_DEFAULT) return bg;
    if(bg == FYTIM_COLOR_DEFAULT) return g->bg;
    if(bg & FYTIM_COLOR_INDEXED) return bg;
    if(g->mix <= 0) return bg;
    if(g->mix >= 100) return g->bg;
    return ground_mix_(g->bg, g->mix, timui_caps_has(timui_caps(g->ft->ui),
                                                     TIMUI_CAP_TRUECOLOR), bg);
}

/*
 * Put @st on @g. @fg and @bg are what the cell or the run asked for, and @st
 * already carries them.
 *
 * A ground the terminal names is applied by reversing: what the cell said in
 * its foreground becomes the colour of its text, because the ground is now
 * the one the terminal draws text in. A cell that has a ground of its own
 * keeps it, as it keeps a colour there is nothing to mix.
 */
static TimuiStyle ground_on_(const struct ground *g, TimuiStyle st,
                             uint32_t fg, uint32_t bg)
{
    if(g->bg == FYTIM_COLOR_DEFAULT) return st;
    /*
     * Dim darkens the whole cell, ground and all, so chrome drawn dim would
     * lay a grey band across a tile whose body is not grey. A ground is one
     * colour or it is not a ground; what a row says is still its own.
     */
    st.attrs &= ~(unsigned)TIMUI_ATTR_DIM;
    if(g->bg == FYTIM_COLOR_REVERSED){
        /* A cell already reversed shows its foreground as its ground. */
        if((st.attrs & TIMUI_ATTR_REVERSE) || bg != FYTIM_COLOR_DEFAULT)
            return st;
        st.bg = sgr_color_(fg);
        st.fg = TIMUI_COLOR_DEFAULT;
        st.attrs |= TIMUI_ATTR_REVERSE;
        return st;
    }
    if(st.attrs & TIMUI_ATTR_REVERSE) st.fg = sgr_color_(ground_bg_(g, fg));
    else                              st.bg = sgr_color_(ground_bg_(g, bg));
    return st;
}

/*
 * Put a run of chrome on @g. A row of chrome belongs to what owns it, so
 * whatever ground the renderer that drew it painted - a colour it declared,
 * or a reverse that makes its foreground one - is not a ground it keeps.
 * What it says survives as the colour of its text.
 */
static TimuiStyle ground_run_(const struct ground *g, TimuiStyle st)
{
    uint32_t fg;

    if(g->bg == FYTIM_COLOR_DEFAULT) return st;
    /* Dim darkens the ground with the text; the ground is not the row's. */
    st.attrs &= ~(unsigned)TIMUI_ATTR_DIM;
    if(st.attrs & TIMUI_ATTR_REVERSE){
        fg = st.fg;
        st.fg = st.bg;
        st.bg = fg;
        st.attrs &= ~(unsigned)TIMUI_ATTR_REVERSE;
    }
    if(g->bg == FYTIM_COLOR_REVERSED){
        st.bg = st.fg;
        st.fg = TIMUI_COLOR_DEFAULT;
        st.attrs |= TIMUI_ATTR_REVERSE;
        return st;
    }
    st.bg = sgr_color_(g->bg);
    return st;
}

/* The style @g itself is drawn in, for the rows nothing else covers. */
static TimuiStyle ground_style_(const struct ground *g, TimuiStyle st)
{
    if(g->bg == FYTIM_COLOR_DEFAULT) return st;
    st.attrs &= ~(unsigned)TIMUI_ATTR_DIM;
    if(g->bg == FYTIM_COLOR_REVERSED){
        st.fg = TIMUI_COLOR_DEFAULT;
        st.bg = TIMUI_COLOR_DEFAULT;
        st.attrs |= TIMUI_ATTR_REVERSE;
        return st;
    }
    st.bg = sgr_color_(g->bg);
    return st;
}

/* The ground of a tile. */
static struct ground surface_ground_(const struct fytim_surface *sf)
{
    struct ground g = { sf->owner, sf->wash, sf->wash_mix };

    return g;
}

static uint32_t timui_attrs_from_fytim_(uint32_t attrs)
{
    uint32_t out = 0;
    if(attrs & FYTIM_ATTR_BOLD)      out |= TIMUI_ATTR_BOLD;
    if(attrs & FYTIM_ATTR_DIM)       out |= TIMUI_ATTR_DIM;
    if(attrs & FYTIM_ATTR_ITALIC)    out |= TIMUI_ATTR_ITALIC;
    if(attrs & FYTIM_ATTR_UNDERLINE) out |= TIMUI_ATTR_UNDERLINE;
    if(attrs & FYTIM_ATTR_REVERSE)   out |= TIMUI_ATTR_REVERSE;
    if(attrs & FYTIM_ATTR_STRIKE)    out |= TIMUI_ATTR_STRIKE;
    return out;
}

/* Encode one code point; @out holds at least 4 bytes. */
static size_t fytim_utf8_put_(char *out, uint32_t cp)
{
    if(cp < 0x80){ out[0] = (char)cp; return 1; }
    if(cp < 0x800){
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if(cp < 0x10000){
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static TimuiStyle timui_style_from_sgr_(const struct fytim_sgr_style *s,
                                        TimuiStyle base)
{
    TimuiStyle st;

    st.fg = s->fg == FYTIM_COLOR_DEFAULT ? base.fg
          : sgr_color_(fytim_sgr_legible_fg(s->fg, s->bg, s->attrs));
    st.bg = s->bg == FYTIM_COLOR_DEFAULT ? base.bg : sgr_color_(s->bg);
    st.attrs = base.attrs;
    if(s->attrs & FYTIM_ATTR_BOLD)      st.attrs |= TIMUI_ATTR_BOLD;
    if(s->attrs & FYTIM_ATTR_DIM)       st.attrs |= TIMUI_ATTR_DIM;
    if(s->attrs & FYTIM_ATTR_ITALIC)    st.attrs |= TIMUI_ATTR_ITALIC;
    if(s->attrs & FYTIM_ATTR_UNDERLINE) st.attrs |= TIMUI_ATTR_UNDERLINE;
    if(s->attrs & FYTIM_ATTR_REVERSE)   st.attrs |= TIMUI_ATTR_REVERSE;
    if(s->attrs & FYTIM_ATTR_STRIKE)    st.attrs |= TIMUI_ATTR_STRIKE;
    return st;
}

static bool draw_run_(void *user, const char *text, size_t len,
                      const struct fytim_sgr_style *style)
{
    struct draw_run_ctx *ctx = user;
    TimuiStyle st;
    TimuiStr s;
    size_t i, start = 0;
    /* The colour of a run of placeholders is the id of its image. */
    st.fg = style->fg == FYTIM_COLOR_DEFAULT ? ctx->base.fg
          : fytim_sgr_is_placeholder(text, len) ? sgr_color_(style->fg)
                                             : sgr_color_(fytim_sgr_legible_fg(
                                                   style->fg, style->bg,
                                                   style->attrs));
    st.bg = style->bg == FYTIM_COLOR_DEFAULT ? ctx->base.bg
                                             : sgr_color_(style->bg);
    st.attrs = ctx->base.attrs;
    if(style->attrs & FYTIM_ATTR_BOLD)      st.attrs |= TIMUI_ATTR_BOLD;
    if(style->attrs & FYTIM_ATTR_DIM)       st.attrs |= TIMUI_ATTR_DIM;
    if(style->attrs & FYTIM_ATTR_ITALIC)    st.attrs |= TIMUI_ATTR_ITALIC;
    if(style->attrs & FYTIM_ATTR_UNDERLINE) st.attrs |= TIMUI_ATTR_UNDERLINE;
    if(style->attrs & FYTIM_ATTR_REVERSE)   st.attrs |= TIMUI_ATTR_REVERSE;
    if(style->attrs & FYTIM_ATTR_STRIKE)    st.attrs |= TIMUI_ATTR_STRIKE;
    /*
     * A row of chrome belongs to the tile: whatever ground the renderer that
     * drew it painted is the theme's, not the tile's, so it is given the
     * tile's instead and only what it says is kept.
     */
    st = ground_run_(&ctx->ground, st);
    for(i = 0; i <= len; i++){
        if(i == len || text[i] == '\n'){
            if(ctx->x < ctx->max_x && i > start){
                /*
                 * Draw only what fits in the region, measured cluster by
                 * cluster. A row wider than the region is cut at its edge:
                 * the columns past it belong to whatever stands there.
                 */
                size_t off = 0, fit = 0;
                bool cut = false;
                int w = 0;
                s.ptr = text + start;
                s.len = i - start;
                while(off < s.len){
                    size_t nx = timui_grapheme_next(s.ptr, s.len, off);
                    int gw;
                    if(nx <= off) break;
                    gw = timui_grapheme_width(s.ptr + off, nx - off);
                    if(ctx->x + w + gw > ctx->max_x){ cut = true; break; }
                    w += gw;
                    off = nx;
                    fit = nx;
                }
                if(fit){
                    s.len = fit;
                    timui_draw_text(ctx->buf, ctx->x, ctx->y, s, st);
                    ctx->x += w;
                }
                /*
                 * Say that the row goes on. A row that simply stops at the
                 * edge of a tile reads as damage; one that ends in an
                 * ellipsis reads as a row too long for the space.
                 */
                if(cut && ctx->max_x > ctx->origin_x){
                    TimuiStr e = { "\xe2\x80\xa6", 3 };
                    timui_draw_text(ctx->buf, ctx->max_x - 1, ctx->y, e, st);
                    ctx->x = ctx->max_x;
                }
            }
            /* A newline starts a new row at the region's left edge. */
            if(i < len){ ctx->x = ctx->origin_x; ctx->y++; }
            start = i + 1;
        }
    }
    return true;
}

/* Draw one chrome row that may carry SGR styling (rendered markdown).
 * Unstyled text keeps the row's plain style; styled text is parsed to
 * cells like work-band content. */
/* Display width of SGR-styled text: escapes are zero-width. */
static bool width_run_(void *user, const char *text, size_t len,
                       const struct fytim_sgr_style *style)
{
    int *w = user;
    size_t off = 0;
    (void)style;
    while(off < len){
        size_t nx = timui_grapheme_next(text, len, off);
        if(nx <= off) break;
        *w += timui_grapheme_width(text + off, nx - off);
        off = nx;
    }
    return true;
}

static int sgr_disp_width(const char *s)
{
    struct fytim_sgr_parser p;
    int w = 0;
    if(!strchr(s, '\x1b')) return timui_display_width(s);
    fytim_sgr_init(&p);
    fytim_sgr_feed(&p, s, strlen(s), width_run_, &w);
    return w;
}

static void draw_row_styled_bg(TimuiFrame *f, TimuiCellBuffer *buf,
                               int x, int y, int w,
                               const char *text, TimuiStyle plain,
                               struct ground g)
{
    if(strchr(text, '\x1b')){
        struct draw_run_ctx ctx;
        struct fytim_sgr_parser sp;
        ctx.buf = buf; ctx.x = x; ctx.y = y; ctx.max_x = x + w;
        ctx.origin_x = x;
        ctx.base = plain;
        ctx.ground = g;
        fytim_sgr_init(&sp);
        fytim_sgr_feed(&sp, text, strlen(text), draw_run_, &ctx);
    }else{
        timui_label(f, x, y, (TimuiStr){ text, strlen(text) }, plain);
    }
}

static void draw_row_styled(TimuiFrame *f, TimuiCellBuffer *buf,
                            int x, int y, int w,
                            const char *text, TimuiStyle plain)
{
    struct ground none = { NULL, FYTIM_COLOR_DEFAULT, 0 };

    draw_row_styled_bg(f, buf, x, y, w, text, plain, none);
}

/*
 * Rows a chrome slot draws. A slot holds a head, and a head can be more than
 * one row: a shell says what it is and then what it was asked to run. NULL
 * draws none.
 */
static int chrome_rows(const char *s)
{
    int n = 1;

    if(!s) return 0;
    for(; *s; s++) if(*s == '\n') n++;
    return n;
}

/*
 * Draw a chrome slot at @y, one row for each of its lines, at most @max of
 * them. An empty slot draws a rule. Returns the rows drawn.
 */
static int draw_chrome_bg(TimuiFrame *f, TimuiCellBuffer *buf, int x, int y,
                          int w, const char *s, TimuiStyle st, int max,
                          struct ground g)
{
    const char *nl;
    char *line;
    size_t len;
    int n = 0;

    if(!s || max < 1) return 0;
    if(!s[0]){ timui_draw_hline(buf, x, y, w, st); return 1; }
    /*
     * @st dims chrome, which is right for a rule or a caption: chrome that
     * frames the work is not the work. A slot that carries its own styling
     * was styled by whoever set it - a rendered head naming the call - and
     * dimming it a second time takes the emphasis it was given. Such a slot
     * is drawn on a plain base and keeps what it asked for.
     */
    if(strchr(s, '\x1b'))
        st = timui_style_make(TIMUI_COLOR_DEFAULT, TIMUI_COLOR_DEFAULT, 0);
    while(*s && n < max){
        nl = strchr(s, '\n');
        len = nl ? (size_t)(nl - s) : strlen(s);
        line = malloc(len + 1);
        if(!line) break;
        memcpy(line, s, len);
        line[len] = '\0';
        draw_row_styled_bg(f, buf, x, y + n, w, line, st, g);
        free(line);
        n++;
        if(!nl) break;
        s = nl + 1;
    }
    return n;
}

static int draw_chrome(TimuiFrame *f, TimuiCellBuffer *buf, int x, int y,
                       int w, const char *s, TimuiStyle st, int max)
{
    struct ground none = { NULL, FYTIM_COLOR_DEFAULT, 0 };

    return draw_chrome_bg(f, buf, x, y, w, s, st, max, none);
}

/*
 * Draw @rows rows of the grid at @y, the LAST rows of it when the region is
 * short: the bottom of a screen is where a program is working, so that is
 * what a shortened surface keeps.
 *
 * One cell is drawn as text rather than written to the buffer directly,
 * because a cell here carries a base character and the characters that
 * combine with it, and the core resolves such a cluster - its width, and the
 * continuation cell a wide glyph needs - on the way in.
 */
static void draw_surface(TimuiFrame *f, TimuiCellBuffer *buf,
                         struct fytim_surface *sf, TimuiStyle chrome,
                         int x, int y, int w, int rows)
{
    char utf8[FYTIM_CELL_CHARS * 4];
    const struct fytim_cell *cell;
    struct ground g = surface_ground_(sf);
    TimuiStyle st;
    TimuiStr str;
    uint32_t *frame_link = NULL, nlinks, link;
    const char *uri;
    int first, row, col, i;
    int margin_w;
    size_t len;

    /* A surface link id maps to an id of this frame, made on first use. A
     * frame that cannot map them draws the cells unlinked. */
    nlinks = fytim_links_count(sf->links);
    if(nlinks && nlinks < UINT32_MAX)
        frame_link = calloc((size_t)nlinks + 1, sizeof *frame_link);
    first = sf->rows - rows;
    if(first < 0) first = 0;

    /* The margin is chrome drawn at the left of every row; the grid gets what
     * is left of the width, which is what the host is told it has. */
    margin_w = sf->margin ? sgr_disp_width(sf->margin) : 0;
    if(margin_w > w) margin_w = w;
    sf->granted_cols = w - margin_w;

    /* The ground of the tile, so that the part of it the grid does not cover
     * carries it as the grid does. */
    if(sf->wash != FYTIM_COLOR_DEFAULT)
        timui_draw_fill(buf, TIMUI_RECT(x, y, w, rows),
                        ground_style_(&g, chrome));

    for(row = first; row < sf->rows; row++, y++){
        if(margin_w)
            draw_row_styled_bg(f, buf, x, y, margin_w, sf->margin,
                               ground_style_(&g, chrome), g);
        for(col = 0; col < sf->cols && col < w - margin_w; col++){
            bool cursor;

            cell = &sf->grid[(size_t)row * (size_t)sf->cols + (size_t)col];
            st = timui_style_make(cell->chars[0] == 0x10EEEE
                                  ? sgr_color_(cell->fg)
                                  : sgr_color_(fytim_sgr_legible_fg(
                                      cell->fg, cell->bg, cell->attrs)),
                                  sgr_color_(cell->bg),
                                  timui_attrs_from_fytim_(cell->attrs));
            /* The cursor is a reverse-video cell: the cursor of the terminal
             * belongs to the prompt, and a surface is watched while the user
             * types somewhere else. */
            cursor = sf->cur_visible && row == sf->cur_row &&
                     col == sf->cur_col;
            /*
             * The ground first, then the cursor, which is the one cell that
             * is NOT on it: reversing a ground the terminal names takes the
             * cell off it, and reversing a coloured one shows the colour the
             * ground was drawn against.
             */
            st = ground_on_(&g, st, cell->fg, cell->bg);
            if(cursor)
                st.attrs ^= TIMUI_ATTR_REVERSE;
            len = 0;
            for(i = 0; i < FYTIM_CELL_CHARS && cell->chars[i]; i++)
                len += fytim_utf8_put_(utf8 + len, cell->chars[i]);
            if(!len){
                /* A blank cell still carries its colours. */
                utf8[0] = ' ';
                len = 1;
            }
            str.ptr = utf8;
            str.len = len;
            link = 0;
            if(frame_link && cell->link && cell->link <= nlinks){
                if(!frame_link[cell->link]){
                    uri = fytim_links_uri(sf->links, cell->link);
                    frame_link[cell->link] = timui_hyperlink_set(buf, uri);
                }
                link = frame_link[cell->link];
            }
            timui_draw_text_linked(buf, x + margin_w + col, y, str, st, link);
            /* A double-width glyph owns the cell after it. */
            if(cell->width > 1) col++;
        }
    }
    free(frame_link);
}

/* Draw surface chrome beside the same margin as the program grid. */
static int draw_surface_chrome(TimuiFrame *f, TimuiCellBuffer *buf,
                               struct fytim_surface *sf, int x, int y, int w,
                               const char *text, TimuiStyle chrome, int max)
{
    struct ground g = surface_ground_(sf);
    int margin_w, n, row;

    margin_w = sf->margin ? sgr_disp_width(sf->margin) : 0;
    if(margin_w > w) margin_w = w;
    chrome = ground_style_(&g, chrome);
    if(sf->wash != FYTIM_COLOR_DEFAULT && max > 0)
        timui_draw_fill(buf, TIMUI_RECT(x, y, w, max), chrome);
    n = draw_chrome_bg(f, buf, x + margin_w, y, w - margin_w, text, chrome,
                       max, g);
    for(row = 0; margin_w > 0 && row < n; row++)
        draw_row_styled_bg(f, buf, x, y + row, margin_w, sf->margin, chrome,
                           g);
    return n;
}

/*
 * The marks a tile carries at the top right, and the bar down its right edge.
 * They are drawn only when the host grabbed the mouse: a control the user
 * cannot reach is a column taken from the program for nothing.
 */
#define FYTIM_TILE_ZOOM_MARK   "\xe2\xa4\xa2"   /* U+2922 */
#define FYTIM_TILE_CLOSE_MARK  "\xc3\x97"       /* U+00D7 */
#define FYTIM_TILE_ARROW_UP    "\xe2\x96\xb4"   /* U+25B4 */
#define FYTIM_TILE_ARROW_DOWN  "\xe2\x96\xbe"   /* U+25BE */
#define FYTIM_TILE_BAR_TRACK   "\xe2\x94\x82"   /* U+2502 */
#define FYTIM_TILE_BAR_THUMB   "\xe2\x96\x88"   /* U+2588 */

/* A bar drawn into cells is at most this tall; a style takes 120 bytes. */
#define FYTIM_BAR_ROWS_MAX     512
#define FYTIM_BAR_STYLE_MAX    120
#define FYTIM_BAR_TEXT_MAX     (FYTIM_BAR_ROWS_MAX * (FYTIM_BAR_STYLE_MAX + 16))

static bool pane_controls_live(const struct fytim_workpane *wp)
{
    return wp->controls && wp->owner->mouse;
}

/* Columns the bar takes from the grid of a tile. */
static int pane_bar_cols(const struct fytim_workpane *wp)
{
    return (pane_controls_live(wp) &&
            (wp->controls & FYTIM_WORKPANE_SCROLLBAR)) ? 1 : 0;
}

/*
 * Where the parts of a bar of @h rows for @sf go: the track starts @track_off
 * rows down and is @track_h rows, with the thumb @thumb_y rows into it and
 * @thumb_h rows tall. With nothing behind the screen the thumb fills the
 * track, which is how a bar says there is nowhere to go.
 */
static void bar_layout(const struct fytim_surface *sf, int h, bool arrows,
                       int *track_off, int *track_h, int *thumb_y,
                       int *thumb_h)
{
    int total, top, rows = sf->rows > 0 ? sf->rows : 1;

    *track_off = 0;
    *track_h = h;
    if(arrows && h >= 3){
        *track_off = 1;
        *track_h = h - 2;
    }
    total = sf->scroll_total > 0 ? sf->scroll_total : rows;
    if(total < rows) total = rows;
    top = sf->scroll_top;
    if(top > total - rows) top = total - rows;
    if(top < 0) top = 0;

    *thumb_h = (int)(((long)*track_h * rows + total - 1) / total);
    if(*thumb_h < 1) *thumb_h = 1;
    if(*thumb_h > *track_h) *thumb_h = *track_h;
    *thumb_y = total > rows
             ? (int)(((long)(*track_h - *thumb_h) * top) / (total - rows))
             : 0;
}

/* The glyph of row @i of a bar of @h rows; *@track says it is the track and
 * not a part the user acts on. */
static const char *bar_glyph(const struct fytim_surface *sf, int h,
                             bool arrows, int i, bool *track)
{
    int off, track_h, thumb_y, thumb_h;

    *track = false;
    bar_layout(sf, h, arrows, &off, &track_h, &thumb_y, &thumb_h);
    if(off && i == 0) return FYTIM_TILE_ARROW_UP;
    if(off && i == h - 1) return FYTIM_TILE_ARROW_DOWN;
    i -= off;
    if(i >= thumb_y && i < thumb_y + thumb_h) return FYTIM_TILE_BAR_THUMB;
    *track = true;
    return FYTIM_TILE_BAR_TRACK;
}

/* Draw the bar for @sf down the column at @x, @h rows tall: the track in
 * @track, and the arrows and the thumb, which the user acts on, in @ctl. */
static void draw_tile_bar(TimuiCellBuffer *buf, struct fytim_surface *sf,
                          unsigned int controls, TimuiStyle track,
                          TimuiStyle ctl, int x, int y, int h)
{
    bool arrows = (controls & FYTIM_WORKPANE_ARROWS) != 0;
    bool is_track;
    TimuiStr s;
    int i;

    if(h < 1) return;
    sf->bar_x = x;
    sf->bar_y = y;
    sf->bar_h = h;
    for(i = 0; i < h; i++){
        s.ptr = bar_glyph(sf, h, arrows, i, &is_track);
        s.len = strlen(s.ptr);
        timui_draw_text(buf, x, y + i, s, is_track ? track : ctl);
    }
}

int fytim_cells_draw_scroll_bar(struct fytim_cell *grid, int grid_rows,
                                int grid_cols, int row, int col, int height,
                                const struct fytim_surface *sf, bool arrows,
                                const char *track, const char *control)
{
    char text[FYTIM_BAR_TEXT_MAX];
    const char *glyph, *style;
    bool is_track;
    size_t len = 0;
    int i, n;

    if(!grid || !sf || grid_rows < 0 || grid_cols < 0 || row < 0 || col < 0)
        return -1;
    if(height < 1) return 0;
    if(height > FYTIM_BAR_ROWS_MAX) height = FYTIM_BAR_ROWS_MAX;
    for(i = 0; i < height; i++){
        glyph = bar_glyph(sf, height, arrows, i, &is_track);
        style = is_track ? track : control;
        n = snprintf(text + len, sizeof text - len, "%s%s%s\n",
                     style ? style : "", glyph, style ? "\x1b[0m" : "");
        if(n < 0 || (size_t)n >= sizeof text - len) return -1;
        len += (size_t)n;
    }
    return fytim_cells_draw_text(grid, grid_rows, grid_cols, row, col, 1,
                                 height, text, len);
}

enum fytim_result fytim_surface_scroll_extent(const struct fytim_surface *sf,
                                              int *total_rows, int *top_row)
{
    if(!sf) return FYTIM_ERR_INVALID;
    if(total_rows) *total_rows = sf->scroll_total;
    if(top_row) *top_row = sf->scroll_top;
    return FYTIM_OK;
}

/*
 * Draw the zoom and close marks at the right of the tile's first row and
 * record where they went. They sit on the tile's own chrome row when it has
 * one, so that they cost the program nothing.
 */
/*
 * The style of what the user acts on in the chrome of a tile: the zoom and
 * close marks, the arrows and the thumb. They stand on @chrome without its
 * dim, in FYTIM_CHROME_CONTROL, else bold: a dim control is hard to find.
 */
static TimuiStyle control_style(const struct fytim *ft, TimuiStyle chrome)
{
    TimuiStyle base = chrome;

    base.attrs &= ~TIMUI_ATTR_DIM;
    if(ft->chrome_style_set[FYTIM_CHROME_CONTROL])
        return timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_CONTROL],
                                     base);
    base.attrs |= TIMUI_ATTR_BOLD;
    return base;
}

static void draw_tile_marks(TimuiCellBuffer *buf, struct fytim_surface *sf,
                            unsigned int controls, TimuiStyle st, int x,
                            int y, int w)
{
    TimuiStr s;
    int cx = x + w;

    if(w < 1) return;
    if(controls & FYTIM_WORKPANE_CLOSE){
        cx--;
        if(cx < x) return;
        s.ptr = FYTIM_TILE_CLOSE_MARK; s.len = strlen(s.ptr);
        timui_draw_text(buf, cx, y, s, st);
        sf->close_x = cx;
    }
    if(controls & FYTIM_WORKPANE_ZOOM){
        cx--;
        if(cx < x) return;
        s.ptr = FYTIM_TILE_ZOOM_MARK; s.len = strlen(s.ptr);
        timui_draw_text(buf, cx, y, s, st);
        sf->zoom_x = cx;
    }
    sf->ctl_y = y;
}

/*
 * Draw the tiles of @wp into the region at @y, @rows high. Every tile of a
 * grid row is drawn to the same height and every tile of a column to the same
 * width, so the screens read as one thing; a short region takes rows from the
 * grid rows evenly, and the tile sheds its content before its chrome, as a
 * surface standing alone does.
 */
/*
 * Draw one tile into the cell it holds. @shared_top and @shared_bottom are
 * the chrome its neighbours reserve, so that every screen beside it is given
 * the same content height.
 */
static void draw_tile(TimuiFrame *f, TimuiCellBuffer *buf,
                      struct fytim_workpane *wp, struct fytim_workband *t,
                      TimuiStyle chrome, int tx, int y, int tw, int th,
                      int shared_top, int shared_bottom)
{
    struct fytim_surface *sf;
    int ty = y, top, bottom, content, lines;
    int reserve_top = shared_top, reserve_bottom = shared_bottom;

    {
        {
            if(tw < 1 || th < 1) return;
            sf = t->surface;
            if(sf){
                /* Last frame's placement says nothing about this one. */
                sf->rect_x = tx; sf->rect_y = y;
                sf->rect_w = tw; sf->rect_h = th;
                sf->rect_seq = wp->owner->draw_seq;
                sf->bar_x = sf->zoom_x = sf->close_x = sf->ctl_y = -1;
    sf->head_rows = 0;
            }
            lines = sf ? surface_content_rows(sf) : styled_rows(t->content);
            content = lines;
            if(content < 1)
                content = ((sf && !sf->collapsed) ||
                           !(t->top || t->bottom)) ? 1 : 0;
            if(content > t->max_rows) content = t->max_rows;
            top = tile_top_rows(t);
            bottom = tile_bottom_rows(t);
            if(sf){
                sf->page_top_n = sf->page_bottom_n = 0;
            }
            /* A surface reserves the tallest chrome in its grid row, so all
             * equal-sized screens receive the same content height. */
            while((sf ? reserve_top + content + reserve_bottom
                      : top + content + bottom) > th){
                if(sf && content > 1) content--;
                else if(sf && reserve_top > 0) reserve_top--;
                else if(sf && reserve_bottom > 0) reserve_bottom--;
                else if(top) top--;
                else if(bottom) bottom = 0;
                else content--;
            }
            if(sf){
                if(top > reserve_top) top = reserve_top;
                if(bottom > reserve_bottom) bottom = reserve_bottom;
            }
            if(top && sf && sf->page_rows){
                /* The head of the page, which places its own controls. The
                 * screen view draws no head, and the screen takes its rows'
                 * place at the top of the tile. */
                if(sf->page_view != FYTIM_PAGE_VIEW_SCREEN){
                    int n = draw_surface_chrome(f, buf, sf, tx, ty, tw,
                                                sf->page_rows, chrome, top);
                    int mw = sf->margin ? sgr_disp_width(sf->margin) : 0;
                    sf->page_x = tx + (mw < tw ? mw : tw);
                    sf->page_top_y = ty;
                    sf->page_top_n = n;
                    ty += n;
                }
            }else if(top){
                if(sf && pane_controls_live(wp))
                    draw_tile_marks(buf, sf, wp->controls,
                                    control_style(wp->owner, chrome), tx, ty,
                                    tw);
                if(sf){
                    int n = draw_surface_chrome(f, buf, sf, tx, ty, tw,
                                                t->top, chrome, top);
                    int mw = sf->margin ? sgr_disp_width(sf->margin) : 0;
                    sf->head_x = tx + (mw < tw ? mw : tw);
                    sf->head_y = ty;
                    sf->head_rows = n;
                    ty += n;
                }
                else
                    ty += draw_chrome(f, buf, tx, ty, tw, t->top, chrome,
                                      top);
            }else if(sf && !sf->page_rows && pane_controls_live(wp)){
                /* With no chrome row of its own the tile carries the marks
                 * on its first row: a cell of the program is a smaller cost
                 * than a row taken from every tile. */
                draw_tile_marks(buf, sf, wp->controls,
                                control_style(wp->owner, chrome), tx, ty, tw);
            }
            if(sf){
                /* The bar is chrome down the right edge: the grid gets what
                 * is left, which is what the host is told it has. */
                int bar = pane_bar_cols(wp);
                if(bar >= tw) bar = 0;
                /* The head view keeps the grant and draws no screen. */
                if(content > 0 &&
                   !(sf->page_rows && sf->page_view == FYTIM_PAGE_VIEW_HEAD))
                    draw_surface(f, buf, sf, chrome, tx, ty, tw - bar,
                                 content);
                if(bar)
                    draw_tile_bar(buf, sf, wp->controls, chrome,
                                  control_style(wp->owner, chrome),
                                  tx + tw - bar, ty, content);
                sf->granted = content > 0 ? content : 0;
                /* A tile that draws no screen still has its width: the host
                 * makes its head at it. */
                if(content <= 0){
                    int mw = sf->margin ? sgr_disp_width(sf->margin) : 0;
                    sf->granted_cols = tw - bar - (mw < tw ? mw : tw);
                    if(sf->granted_cols < 0) sf->granted_cols = 0;
                }
            }else{
                t->granted_cols = tw;
            }
            if(!sf && content > 0 && t->content){
                /* A tile of styled text shows its LAST rows, as a band of
                 * its own does: the end of a report is what is being made. */
                const char *p = t->content;
                struct draw_run_ctx ctx;
                struct fytim_sgr_parser sp;
                int skip = lines - content;
                while(skip > 0 && (p = strchr(p, '\n')) != NULL){ p++; skip--; }
                if(p){
                    ctx.buf = buf; ctx.x = tx; ctx.y = ty;
                    ctx.max_x = tx + tw;
                    ctx.origin_x = ctx.x;
                    ctx.ground = (struct ground){ NULL,
                                                  FYTIM_COLOR_DEFAULT, 0 };
                    ctx.base = timui_style_make(TIMUI_COLOR_DEFAULT,
                                                TIMUI_COLOR_DEFAULT, 0);
                    fytim_sgr_init(&sp);
                    fytim_sgr_feed(&sp, p, strlen(p), draw_run_, &ctx);
                }
            }
            ty += content;
            if(bottom && sf && sf->page_rows){
                /* Only the whole page has a foot. */
                if(sf->page_view == FYTIM_PAGE_VIEW_FULL){
                    int mw = sf->margin ? sgr_disp_width(sf->margin) : 0;
                    sf->page_x = tx + (mw < tw ? mw : tw);
                    sf->page_bottom_y = ty;
                    sf->page_bottom_n = draw_surface_chrome(f, buf, sf, tx, ty,
                            tw, rows_after(sf->page_rows,
                                           sf->page_above + sf->page_screen_h),
                            chrome, bottom);
                }
            }else if(bottom){
                if(t->bottom[0] && sf)
                    (void)draw_surface_chrome(f, buf, sf, tx, ty, tw,
                                              t->bottom, chrome, 1);
                else if(t->bottom[0])
                    draw_row_styled(f, buf, tx, ty, tw, t->bottom, chrome);
                else
                    timui_draw_hline(buf, tx, ty, tw, chrome);
            }
        }
    }
}

/* The chrome the tiles of one grid row reserve between them. */
static void row_chrome(struct fytim_workband **arr, int first, int last,
                       int *topp, int *bottomp)
{
    int i;

    *topp = *bottomp = 0;
    for(i = first; i < last; i++){
        if(!arr[i]->surface) continue;
        if(tile_top_rows(arr[i]) > *topp)
            *topp = tile_top_rows(arr[i]);
        if(tile_bottom_rows(arr[i]) > *bottomp)
            *bottomp = tile_bottom_rows(arr[i]);
    }
}

/* A tile no arrangement could place shows nothing, and must say so: a host
 * sizing a program to its granted rows would otherwise draw into rows
 * nobody has. */
static void tile_unplaced(struct fytim_workband *t)
{
    struct fytim_surface *sf = t->surface;

    t->granted_cols = 0;
    if(!sf) return;
    sf->granted = 0;
    sf->rect_w = sf->rect_h = 0;
    sf->bar_x = sf->zoom_x = sf->close_x = -1;
    sf->head_rows = 0;
}

/*
 * Place the tiles of an explicit grid and draw each in the cell it holds.
 * The tracks are solved once, so a tile that spans cells takes their sizes
 * and the rules between them.
 */
static void draw_pane_grid(TimuiFrame *f, TimuiCellBuffer *buf,
                           struct fytim_workpane *wp, TimuiStyle chrome,
                           int x, int y, int w, int rows)
{
    /* Where each tile of a grid row was placed, resolved before anything is
     * drawn: the chrome a tile reserves is what its whole row reserves. */
    struct placed { struct fytim_workband *t; int col, row_span, col_span; };
    struct placed row_tiles[FYTIM_GRID_MAX][FYTIM_GRID_MAX];
    int cw[FYTIM_GRID_MAX], rh[FYTIM_GRID_MAX];
    int cx[FYTIM_GRID_MAX], cy[FYTIM_GRID_MAX];
    int row_n[FYTIM_GRID_MAX];
    bool taken[FYTIM_GRID_MAX][FYTIM_GRID_MAX];
    struct fytim_workband *t;
    int nr = wp->grid_rows, nc = wp->grid_cols;
    int sep_w, i, j, next = 0;

    memset(taken, 0, sizeof taken);
    memset(row_n, 0, sizeof row_n);
    sep_w = (wp->sep && wp->sep[0]) ? sgr_disp_width(wp->sep) : 0;
    if(nc > 1 && w - (nc - 1) * sep_w < nc) sep_w = 0;

    {
        int nat[FYTIM_GRID_MAX] = { 0 };

        for(i = 0; i < nr; i++) nat[i] = grid_row_rows(wp, i);
        tracks_solve(wp->col_size, NULL, nc, w - (nc - 1) * sep_w, cw);
        tracks_solve(wp->row_size, nat, nr, rows, rh);
    }
    for(i = 0, j = x; i < nc; i++){ cx[i] = j; j += cw[i] + sep_w; }
    for(i = 0, j = y; i < nr; i++){ cy[i] = j; j += rh[i]; }

    /* Claim the placed cells first: an unplaced tile takes what is left. */
    for(t = wp->tiles; t; t = t->next){
        if(t->cell_row < 0) continue;
        for(i = t->cell_row; i < t->cell_row + t->cell_row_span; i++)
            for(j = t->cell_col; j < t->cell_col + t->cell_col_span; j++)
                if(i < nr && j < nc) taken[i][j] = true;
    }

    /* Resolve every placement first: the chrome a tile reserves is what its
     * whole grid row reserves, so the row has to be known before it draws. */
    for(t = wp->tiles; t; t = t->next){
        int r, c, rs, cs;

        if(t->cell_row >= 0){
            r = t->cell_row; c = t->cell_col;
            rs = t->cell_row_span; cs = t->cell_col_span;
        }else{
            while(next < nr * nc && taken[next / nc][next % nc]) next++;
            if(next >= nr * nc){ tile_unplaced(t); continue; }
            r = next / nc; c = next % nc;
            rs = cs = 1;
            taken[r][c] = true;
            next++;
        }
        if(r >= nr || c >= nc || row_n[r] >= FYTIM_GRID_MAX){
            tile_unplaced(t);
            continue;
        }
        if(r + rs > nr) rs = nr - r;
        if(c + cs > nc) cs = nc - c;
        row_tiles[r][row_n[r]].t = t;
        row_tiles[r][row_n[r]].col = c;
        row_tiles[r][row_n[r]].row_span = rs;
        row_tiles[r][row_n[r]].col_span = cs;
        row_n[r]++;
    }

    /* The rule between adjacent columns runs down every grid row, except
     * where one tile spans both columns: a span covers the rules it
     * swallows. */
    if(sep_w){
        bool crossed[FYTIM_GRID_MAX][FYTIM_GRID_MAX];
        int k, r, c;

        memset(crossed, 0, sizeof crossed);
        for(i = 0; i < nr; i++)
            for(j = 0; j < row_n[i]; j++)
                for(r = i; r < i + row_tiles[i][j].row_span; r++)
                    for(c = row_tiles[i][j].col + 1;
                        c < row_tiles[i][j].col + row_tiles[i][j].col_span;
                        c++)
                        crossed[r][c] = true;
        for(i = 0; i < nr; i++)
            for(c = 1; c < nc; c++){
                if(crossed[i][c]) continue;
                for(k = cy[i]; k < cy[i] + rh[i] && k < y + rows; k++)
                    draw_row_styled(f, buf, cx[c] - sep_w, k, sep_w, wp->sep,
                                    chrome);
            }
    }

    for(i = 0; i < nr; i++){
        int shared_top = 0, shared_bottom = 0;

        for(j = 0; j < row_n[i]; j++){
            struct fytim_workband *rt = row_tiles[i][j].t;

            if(!rt->surface) continue;
            if(tile_top_rows(rt) > shared_top)
                shared_top = tile_top_rows(rt);
            if(tile_bottom_rows(rt) > shared_bottom)
                shared_bottom = tile_bottom_rows(rt);
        }
        for(j = 0; j < row_n[i]; j++){
            int c = row_tiles[i][j].col;
            int rs = row_tiles[i][j].row_span;
            int cs = row_tiles[i][j].col_span;
            int tw = 0, th = 0, k;

            for(k = 0; k < cs; k++) tw += cw[c + k];
            /* A span swallows the rules it crosses. */
            tw += (cs - 1) * sep_w;
            for(k = 0; k < rs; k++) th += rh[i + k];
            draw_tile(f, buf, wp, row_tiles[i][j].t, chrome, cx[c], cy[i],
                      tw, th, shared_top, shared_bottom);
        }
    }
}

static void draw_pane(TimuiFrame *f, TimuiCellBuffer *buf,
                      struct fytim_workpane *wp, TimuiStyle chrome,
                      int x, int y, int w, int rows)
{
    struct fytim_workband *arr[FYTIM_PANE_TILES_MAX];
    struct fytim_workband *t;
    int n = 0, cols, grows, sep_w, i, gr, gc;
    int base_h, extra_h, base_w, extra_w;

    /* A hidden pane draws no tile, so no tile takes a click either. */
    if(wp->hidden) return;

    if(wp->zoom){
        arr[n++] = wp->zoom;
    }else{
        for(t = wp->tiles; t && n < FYTIM_PANE_TILES_MAX; t = t->next)
            arr[n++] = t;
    }
    if(n < 1 || rows < 1 || w < 1) return;

    /* A host that declared an arrangement gets it; a zoomed tile is one
     * screen and needs none. */
    if(!wp->zoom && wp->grid_rows > 0){
        draw_pane_grid(f, buf, wp, chrome, x, y, w, rows);
        return;
    }

    pane_grid(wp, n, w, &cols, &grows);
    sep_w = (wp->sep && wp->sep[0]) ? sgr_disp_width(wp->sep) : 0;
    /* A separator that leaves no room for the screens is not drawn. */
    if(cols > 1 && w - (cols - 1) * sep_w < cols) sep_w = 0;

    base_h = rows / grows;
    extra_h = rows - base_h * grows;
    base_w = (w - (cols - 1) * sep_w) / cols;
    extra_w = (w - (cols - 1) * sep_w) - base_w * cols;

    for(i = 0, gr = 0; gr < grows; gr++){
        /* The spare rows go to the newest grid row, which is the one the
         * user is most likely watching. */
        int th = base_h + (gr >= grows - extra_h ? 1 : 0);
        int shared_top = 0, shared_bottom = 0;
        int last = i + cols;
        int tx = x;

        if(last > n) last = n;
        /* Surface chrome is a grid-row reservation.  Otherwise a command
         * that wraps in only one tile makes only that tile's PTY shorter;
         * a width remainder can then make the short PTY jump between tiles. */
        row_chrome(arr, i, last, &shared_top, &shared_bottom);
        for(gc = 0; gc < cols; gc++, i++){
            int tw = base_w + (gc < extra_w ? 1 : 0);

            if(gc && sep_w){
                int sy;
                for(sy = y; sy < y + th; sy++)
                    draw_row_styled(f, buf, tx, sy, sep_w, wp->sep, chrome);
                tx += sep_w;
            }
            if(i < n)
                draw_tile(f, buf, wp, arr[i], chrome, tx, y, tw, th,
                          shared_top, shared_bottom);
            tx += tw;
        }
        y += th;
    }
    for(; i < n; i++)
        tile_unplaced(arr[i]);
}

/* Rows the tail occupies: its '\n'-terminated rows, plus the trailing
 * partial row only when it holds VISIBLE text. The cursor row after a
 * final '\n' -- empty, or only an SGR carry-over residue -- must not
 * count: it is a phantom row with no matching commit, and every miscount
 * moves the bubble (the frame resize it forces has no commit to cancel
 * against). */
static bool sgr_probe_(void *user, const char *text, size_t len,
                       const struct fytim_sgr_style *style)
{
    (void)text; (void)len; (void)style;
    *(bool *)user = true;      /* a run was delivered: visible bytes exist */
    return false;
}

/* Rows styled text occupies: its '\n'-terminated rows, plus the trailing
 * partial row only when it holds VISIBLE text. The row after a final '\n'
 * -- empty, or only an SGR carry-over residue -- must not count: it is a
 * phantom row. In the transcript tail it has no matching commit, and every
 * miscount moves the bubble (the frame resize it forces has no commit to
 * cancel against). In a work band, whose rendered content always ends on a
 * newline, it costs the band a row and pushes the newest real row out of a
 * capped window. */
static int styled_rows(const char *s)
{
    int n = 0;
    const char *p, *last;
    bool visible = false;
    if(!s || !*s) return 0;
    for(p = s, last = s; *p; p++)
        if(*p == '\n'){ n++; last = p + 1; }
    if(*last){
        struct fytim_sgr_parser sp;
        fytim_sgr_init(&sp);
        fytim_sgr_feed(&sp, last, strlen(last), sgr_probe_, &visible);
        if(visible) n++;
    }
    return n;
}

/* Rows a work-band wants: its content up to max_rows (at least one row, so
 * an idle band still shows), plus the optional top/bottom chrome rows. */
static int wb_rows(const struct fytim_workband *wb)
{
    int n;

    /* A pane solves its own geometry, chrome included, and an empty one
     * takes nothing: a region with no program in it is not a region. */
    if(wb->pane) return pane_rows(wb->pane);

    n = wb->surface ? surface_content_rows(wb->surface)
                    : styled_rows(wb->content);
    /* An idle band still shows: one row for it, unless it has chrome that
     * already says what it is. A screen always keeps a row of its own. */
    if(n < 1) n = ((wb->surface && !wb->surface->collapsed) ||
                   !(wb->top || wb->bottom)) ? 1 : 0;
    if(n > wb->max_rows) n = wb->max_rows;
    return n + tile_top_rows(wb) + tile_bottom_rows(wb);
}

/* Rows above the chrome: the transcript's live tail, then the work-bands;
 * one spare row when nothing is live -- the layout always reserves a
 * transcript row, and sizing the band to exactly the chrome would shed a
 * status row to pay for it. */
/*
 * The band that asked for the rows below the prompt, if there is one. It is
 * drawn after the chrome, so it is left out of the region the transcript and
 * the other bands share.
 */
static struct fytim_workband *wb_footer(const struct fytim *ft)
{
    struct fytim_workband *wb;

    for(wb = ft->wbands; wb; wb = wb->next)
        if(wb->pane && wb->pane->place == FYTIM_WORKPANE_BELOW_PROMPT)
            return wb;
    return NULL;
}

static int wb_footer_rows(const struct fytim *ft)
{
    const struct fytim_workband *wb = wb_footer(ft);

    return wb ? wb_rows(wb) : 0;
}

/*
 * The rows the band chrome is solved in. A pane below the prompt keeps the
 * last rows of the band for itself, and the chrome stands above them. It
 * never takes the whole band: the prompt outranks it.
 */
static int layout_height(const struct fytim *ft, int height)
{
    int foot = wb_footer_rows(ft);

    if(foot >= height) foot = 0;
    return height - foot;
}

static int wb_rows_total(const struct fytim *ft)
{
    const struct fytim_workband *foot = wb_footer(ft);
    const struct fytim_workband *wb;
    int n = styled_rows(ft->tail);
    for(wb = ft->wbands; wb; wb = wb->next)
        if(wb != foot) n += wb_rows(wb);
    return n > 0 ? n : 1;
}

/*
 * Rows the prompt asks for, and none at all while a surface holds the keys:
 * a prompt that cannot be typed into is a row taken from the program.
 */
static int prompt_lines(const struct fytim *ft)
{
    const char *marker = ft->marker ? ft->marker : "> ";
    /*
     * A tile that took the keys did not take the prompt: it is where the
     * user goes back to, and a row that is there but not lit says so. Only
     * a host that asked for no prompt has none, and one row is all a prompt
     * nobody is typing into needs.
     */
    if(ft->no_prompt) return 0;
    if(ft->keys) return 1;
    const char *p = ft->input;
    size_t len = strlen(p), i = 0, next;
    int width = ft->term_w - sgr_disp_width(marker) - prompt_edge_cols(ft);
    int n = 1, col = 0, gw;
    if(width < 1) width = 1;
    while(i < len && n < FYTIM_PROMPT_MAX){
        if(p[i] == '\r' || p[i] == '\n'){
            if(p[i] == '\r' && i + 1 < len && p[i + 1] == '\n') i++;
            i++;
            n++;
            col = 0;
            continue;
        }
        next = timui_grapheme_next(p, len, i);
        if(next <= i) next = i + 1;
        gw = timui_grapheme_width(p + i, next - i);
        if(gw < 1) gw = 1;
        if(col > 0 && col + gw > width){
            n++;
            col = 0;
        }
        col += gw;
        i = next;
        if(col >= width){
            n++;
            col = 0;
        }
    }
    return n < FYTIM_PROMPT_MAX ? n : FYTIM_PROMPT_MAX;
}

/* The status row of an open popup says which keys it takes. */
static void draw_completion_ribbon(struct fytim *ft, TimuiFrame *f,
                                   const struct fytim_rect *r, TimuiStyle st)
{
    static const char hint[] =
        " \xe2\x86\x91\xe2\x86\x93/Tab select \xc2\xb7 Enter take \xc2\xb7 Esc close";

    (void)ft;
    draw_row_styled(f, timui_frame_buffer(f), r->x, r->y, r->w, hint, st);
}

/* Display columns of @s, stopped at @len bytes. */
static int text_cols(const char *s, size_t len)
{
    size_t i = 0, next;
    int w = 0, gw;

    while(i < len && s[i]){
        next = timui_grapheme_next(s, len, i);
        if(next <= i) next = i + 1;
        gw = timui_grapheme_width(s + i, next - i);
        w += gw > 0 ? gw : 1;
        i = next;
    }
    return w;
}

/*
 * The cell of byte @off of the input in an editor @width columns wide, as
 * prompt_lines() wraps it.
 */
static void input_cell_at(const struct fytim *ft, int width, size_t off,
                          int *rowp, int *colp)
{
    const char *p = ft->input;
    size_t len = strlen(p), i = 0, next;
    int row = 0, col = 0, gw;

    if(width < 1) width = 1;
    if(off > len) off = len;
    while(i < off){
        if(p[i] == '\r' || p[i] == '\n'){
            if(p[i] == '\r' && i + 1 < len && p[i + 1] == '\n') i++;
            i++;
            row++;
            col = 0;
            continue;
        }
        next = timui_grapheme_next(p, len, i);
        if(next <= i) next = i + 1;
        gw = timui_grapheme_width(p + i, next - i);
        if(gw < 1) gw = 1;
        if(col > 0 && col + gw > width){
            row++;
            col = 0;
        }
        col += gw;
        i = next;
        if(col >= width){
            row++;
            col = 0;
        }
    }
    *rowp = row;
    *colp = col;
}

static TimuiStyle popup_style(const struct fytim *ft, enum fytim_chrome_style
                              slot, TimuiStyle fallback)
{
    return ft->chrome_style_set[slot] ?
           timui_style_from_sgr_(&ft->chrome_style[slot], fallback) :
           fallback;
}

/*
 * Draw @text at @x of row @y in at most @w columns; its first @match bytes
 * take @mst. A text that does not fit ends in an ellipsis, so nothing is
 * drawn past the columns and a cut label is seen to be cut.
 */
static void popup_text(TimuiCellBuffer *buf, int x, int y, int w,
                       const char *text, size_t match, TimuiStyle st,
                       TimuiStyle mst)
{
    static const char ell[] = "\xe2\x80\xa6";
    size_t len = strlen(text), i = 0, next;
    int col = 0, gw, room;
    bool cut;

    if(w < 1) return;
    cut = text_cols(text, len) > w;
    room = cut ? w - text_cols(ell, sizeof ell - 1) : w;
    while(i < len){
        next = timui_grapheme_next(text, len, i);
        if(next <= i) next = i + 1;
        gw = timui_grapheme_width(text + i, next - i);
        if(gw < 1) gw = 1;
        if(col + gw > room) break;
        timui_draw_text(buf, x + col, y, (TimuiStr){ text + i, next - i },
                        i < match ? mst : st);
        col += gw;
        i = next;
    }
    if(cut)
        timui_draw_text(buf, x + col, y, (TimuiStr){ ell, sizeof ell - 1 },
                        st);
}

/* Bytes of whole graphemes that @label starts with from @typed. */
static size_t popup_match(const char *label, const char *typed)
{
    size_t len = strlen(label), i = 0, next, n = strlen(typed);

    while(i < len){
        next = timui_grapheme_next(label, len, i);
        if(next <= i) next = i + 1;
        if(next > n || memcmp(label + i, typed + i, next - i)) break;
        i = next;
    }
    return i;
}

/*
 * The completion popup, a layer over the screen. It stands above the word it
 * completes, with its labels at the column of the word, or under it when the
 * rows above are fewer. It takes the rows that are there and moves nothing:
 * a short screen shows fewer candidates.
 */
static void draw_completion_popup(struct fytim *ft, TimuiFrame *f)
{
    TimuiCellBuffer *buf = timui_frame_buffer(f);
    TimuiStyle body, sel, desc_st, row_st, border, match_st;
    int W = timui_width(f), H = timui_height(f);
    int lw = 0, dw = 0, inner, box_w, above, below, rows, y0, x0, i, y, lx;
    int end;
    bool up;
    char count[32];
    const char *word = "";

    if(!ft->comp_active || ft->comp_n < 1 || ft->comp_at_seq != ft->draw_seq)
        return;
    for(i = 0; i < ft->comp_n; i++){
        const char *l = ft->comp[i].label ? ft->comp[i].label
                                          : ft->comp[i].cand;
        int w = text_cols(l, strlen(l));

        if(w > lw) lw = w;
        if(ft->comp[i].desc){
            w = text_cols(ft->comp[i].desc, strlen(ft->comp[i].desc));
            if(w > dw) dw = w;
        }
    }
    inner = 1 + lw + (dw ? 2 + dw : 0) + 1;
    /* A list longer than the popup counts in the bottom rule: room for
     * " N/N " between its corners. */
    if(ft->comp_n > ft->comp_rows_max){
        i = snprintf(count, sizeof count, " %d/%d ", ft->comp_n, ft->comp_n);
        if(inner < i) inner = i;
    }
    box_w = inner + 2;
    if(box_w > W) box_w = W;
    if(box_w < 5) return;
    above = ft->comp_ay;
    below = H - ft->comp_ay - 1;
    rows = ft->comp_n < ft->comp_rows_max ? ft->comp_n : ft->comp_rows_max;
    up = above >= rows + 2 || above >= below;
    if(rows > (up ? above : below) - 2) rows = (up ? above : below) - 2;
    if(rows < 1) return;
    y0 = up ? ft->comp_ay - rows - 2 : ft->comp_ay + 1;
    x0 = ft->comp_ax - 2;
    if(x0 + box_w > W) x0 = W - box_w;
    if(x0 < 0) x0 = 0;
    if(ft->comp_idx < ft->comp_top) ft->comp_top = ft->comp_idx;
    if(ft->comp_idx >= ft->comp_top + rows)
        ft->comp_top = ft->comp_idx - rows + 1;
    if(ft->comp_top > ft->comp_n - rows) ft->comp_top = ft->comp_n - rows;
    if(ft->comp_top < 0) ft->comp_top = 0;

    body = popup_style(ft, FYTIM_CHROME_POPUP,
                       timui_style_make(TIMUI_COLOR_DEFAULT,
                                        TIMUI_COLOR_DEFAULT, 0));
    /* A styled selection replaces the reverse video it has without one: a
     * wash under reverse video is drawn as the text colour. */
    sel = ft->chrome_style_set[FYTIM_CHROME_POPUP_SELECTED] ?
          popup_style(ft, FYTIM_CHROME_POPUP_SELECTED, body) :
          timui_style_make(TIMUI_COLOR_DEFAULT, TIMUI_COLOR_DEFAULT,
                           TIMUI_ATTR_REVERSE);
    border = popup_style(ft, FYTIM_CHROME_POPUP_BORDER, body);
    if(ft->comp_query && ft->comp_anchor <= strlen(ft->comp_query))
        word = ft->comp_query + ft->comp_anchor;
    timui_draw_fill(buf, TIMUI_RECT(x0, y0, box_w, rows + 2), body);
    timui_draw_box(buf, TIMUI_RECT(x0, y0, box_w, rows + 2),
                   TIMUI_BORDER_ROUND, border);
    /* The text stops one column before the right frame. */
    end = x0 + box_w - 2;
    for(i = 0; i < rows; i++){
        const struct comp_item *it = &ft->comp[ft->comp_top + i];
        const char *l = it->label ? it->label : it->cand;
        bool selected = ft->comp_top + i == ft->comp_idx;

        y = y0 + 1 + i;
        row_st = selected ? sel : body;
        desc_st = row_st;
        desc_st.attrs |= TIMUI_ATTR_DIM;
        if(row_st.attrs & TIMUI_ATTR_REVERSE) desc_st.attrs &= ~TIMUI_ATTR_DIM;
        match_st = row_st;
        match_st.attrs |= TIMUI_ATTR_BOLD;
        match_st = popup_style(ft, FYTIM_CHROME_POPUP_MATCH, match_st);
        timui_draw_fill(buf, TIMUI_RECT(x0 + 1, y, box_w - 2, 1), row_st);
        if(selected && ft->comp_mark)
            draw_row_styled(f, buf, x0 + 1, y, COMP_MARK_COLS, ft->comp_mark,
                            row_st);
        lx = x0 + 2;
        popup_text(buf, lx, y, end - lx, l,
                   popup_match(l, it->label ? word : ft->comp_query ?
                                                     ft->comp_query : ""),
                   row_st, match_st);
        lx += lw + 2;
        if(it->desc)
            popup_text(buf, lx, y, end - lx, it->desc, 0, desc_st, desc_st);
    }
    /* A list longer than the popup says where the selection is. */
    if(ft->comp_n > rows){
        snprintf(count, sizeof count, " %d/%d ", ft->comp_idx + 1,
                 ft->comp_n);
        i = (int)strlen(count);
        if(i <= box_w - 2)
            timui_draw_text(buf, x0 + box_w - 1 - i, y0 + rows + 1,
                            (TimuiStr){ count, (size_t)i }, border);
    }
    ft->comp_rect = (struct fytim_rect){ x0, y0, box_w, rows + 2 };
    ft->comp_rect_row0 = y0 + 1;
    ft->comp_rect_seq = ft->draw_seq;
}

/*
 * Layers drawn over the screen, in ascending order. A layer takes no rows:
 * what it covers keeps its place, and the next frame draws it again.
 */
static const struct {
    int z;
    void (*draw)(struct fytim *ft, TimuiFrame *f);
} layers[] = {
    { 100, draw_completion_popup },
};

static void draw_layers(struct fytim *ft, TimuiFrame *f)
{
    size_t i;

    for(i = 0; i < sizeof layers / sizeof layers[0]; i++)
        layers[i].draw(ft, f);
}

/*
 * A chrome row with nothing in it is not a row, while a surface holds the
 * keys.
 *
 * The layout solves geometry and cannot know whether the host set a header or
 * a status line, so it reserves them. Here the content is known. This applies
 * only to the full-screen case, though: the streaming transcript pins its
 * bubble against the chrome below it, and taking those rows away when they
 * happen to be empty would move it.
 */
static void layout_drop_empty_chrome(const struct fytim *ft,
                                     struct fytim_layout *lay)
{
    int freed = 0;
    size_t i;

    /*
     * Only a host that asked for no prompt takes these rows. Giving them to
     * a tile while it holds the keys would move everything on the screen the
     * moment the keys went to it, and give them back when they came home.
     */
    if(!ft->no_prompt) return;

    if(!ft->header && !ft->header_right && lay->band[FYTIM_BAND_HEADER].h){
        freed += lay->band[FYTIM_BAND_HEADER].h;
        lay->band[FYTIM_BAND_HEADER].h = 0;
    }
    if(!ft->status[0] && !ft->status[1] && !ft->comp_active &&
       lay->band[FYTIM_BAND_STATUS].h){
        freed += lay->band[FYTIM_BAND_STATUS].h;
        lay->band[FYTIM_BAND_STATUS].h = 0;
        /* The trailing separator borders nothing once the status is gone. */
        freed += lay->band[FYTIM_BAND_SEP_BOTTOM].h;
        lay->band[FYTIM_BAND_SEP_BOTTOM].h = 0;
    }
    if(!freed) return;

    lay->band[FYTIM_BAND_TRANSCRIPT].h += freed;
    /* The bands below the transcript move up by what it took. */
    for(i = 0; i < FYTIM_BAND_COUNT; i++){
        int y = 0;
        size_t j;
        for(j = 0; j < i; j++)
            y += lay->band[j].h;
        lay->band[i].y = lay->band[i].h ? y : 0;
    }
}

/*
 * One band that holds a pane, in a region of @rows. The pane places its own
 * tiles; the band gives it the region and its own frame. Returns the rows
 * taken, which is @rows.
 */
static int draw_pane_band(TimuiFrame *f, TimuiCellBuffer *buf,
                          struct fytim_workband *wb, TimuiStyle wb_st,
                          int x, int y, int w, int rows)
{
    int top = chrome_rows(wb->top);
    int bottom = chrome_rows(wb->bottom);
    int content = rows - top - bottom;

    if(content < 1){ top = bottom = 0; content = rows; }
    if(top) y += draw_chrome(f, buf, x, y, w, wb->top, wb_st, top);
    draw_pane(f, buf, wb->pane, wb_st, x, y, w, content);
    y += content;
    if(bottom) draw_chrome(f, buf, x, y, w, wb->bottom, wb_st, bottom);
    return rows;
}

/*
 * The styles of the prompt block. The prompt is one filled card of three
 * rows, rather than an editor between two rules, when it was given a style or
 * a ground of its own.
 */
struct prompt_style {
    TimuiStyle in;
    TimuiStyle sep;
    TimuiStyle marker;
    bool card;
};

static struct prompt_style prompt_style_(const struct fytim *ft)
{
    TimuiStyle in_st  = timui_slot_style(ft->ui, TIMUI_SLOT_INPUT_FOCUSED);
    TimuiStyle sep_st = timui_style_make(in_st.fg, in_st.bg, TIMUI_ATTR_DIM);
    TimuiStyle marker_st;
    struct prompt_style ps;
    bool card = ft->prompt_style_set;

    if(ft->prompt_style_set){
        in_st.fg = sgr_color_(ft->prompt_style.fg);
        in_st.bg = sgr_color_(ft->prompt_style.bg);
        in_st.attrs = 0;
        if(ft->prompt_style.attrs & FYTIM_ATTR_BOLD)
            in_st.attrs |= TIMUI_ATTR_BOLD;
        if(ft->prompt_style.attrs & FYTIM_ATTR_DIM)
            in_st.attrs |= TIMUI_ATTR_DIM;
        if(ft->prompt_style.attrs & FYTIM_ATTR_ITALIC)
            in_st.attrs |= TIMUI_ATTR_ITALIC;
        if(ft->prompt_style.attrs & FYTIM_ATTR_UNDERLINE)
            in_st.attrs |= TIMUI_ATTR_UNDERLINE;
        if(ft->prompt_style.attrs & FYTIM_ATTR_REVERSE)
            in_st.attrs |= TIMUI_ATTR_REVERSE;
        if(ft->prompt_style.attrs & FYTIM_ATTR_STRIKE)
            in_st.attrs |= TIMUI_ATTR_STRIKE;
        sep_st = in_st;
    }
    /*
     * A ground under the prompt block replaces the style of its rows: it is
     * the same ground a focused tile stands on, so that the place the keys
     * are reads the same wherever they are. The marker is drawn on it and
     * keeps what it says, as the head of a tile does.
     */
    if(ft->prompt_bg != FYTIM_COLOR_DEFAULT && !ft->keys){
        struct ground g = { (struct fytim *)ft, ft->prompt_bg, 100 };

        in_st = ground_style_(&g, in_st);
        sep_st = in_st;
        card = true;
    }
    marker_st = ft->chrome_style_set[FYTIM_CHROME_MARKER] ?
            timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_MARKER],
                    timui_style_make(in_st.fg, in_st.bg,
                                     in_st.attrs | TIMUI_ATTR_BOLD)) :
            timui_style_make(in_st.fg, in_st.bg, in_st.attrs | TIMUI_ATTR_BOLD);


    ps.in = in_st;
    ps.sep = sep_st;
    ps.marker = marker_st;
    ps.card = card;
    return ps;
}

/*
 * The marker and the editor in a region of @h rows. The editor is drawn only
 * when the prompt has the keys: a focused text area would eat the text the
 * surface was just given. The row still shows what was typed, so the user
 * sees the line waiting for them.
 */
/*
 * The edge of the prompt over @h rows from @y. The card rows above and below
 * the editor belong to the prompt, so the keys are marked on the whole block
 * and not on the editor row alone. Blank while a tile holds the keys, so
 * nothing moves when the keys do.
 */
static void draw_prompt_edge(struct fytim *ft, TimuiFrame *f,
                             const struct prompt_style *ps, int x, int y,
                             int w, int h)
{
    TimuiCellBuffer *buf = timui_frame_buffer(f);
    int ew, row;

    if(!ft->prompt_edge || ft->keys) return;
    ew = prompt_edge_cols(ft);
    if(ew < 1 || ew >= w) return;
    for(row = 0; row < h; row++)
        draw_row_styled(f, buf, x, y + row, ew, ft->prompt_edge, ps->in);
}

static void draw_prompt(struct fytim *ft, TimuiFrame *f,
                        const struct prompt_style *ps, int x, int y, int w,
                        int h, bool *submitted)
{
    TimuiCellBuffer *buf = timui_frame_buffer(f);
    const char *marker = ft->marker ? ft->marker : "> ";
    TimuiId id = TIMUI_ID("fytim.prompt");
    TimuiTextAreaResult res;
    int marker_w;

    if(w < 1 || h < 1) return;
    timui_draw_fill(buf, TIMUI_RECT(x, y, w, h), ps->in);
    /* The edge stands at the start of every row while the prompt holds the
     * keys, and its columns stay blank while a tile holds them, so nothing
     * moves when the keys do. */
    if(ft->prompt_edge){
        int ew = prompt_edge_cols(ft);

        if(ew >= w) return;
        draw_prompt_edge(ft, f, ps, x, y, w, h);
        x += ew;
        w -= ew;
    }
    /* the marker may carry SGR (a colored activity dot): draw it through the
     * styled path, width from visible glyphs only */
    draw_row_styled(f, buf, x, y, w, marker, ps->marker);
    marker_w = sgr_disp_width(marker);
    if(marker_w > w) marker_w = w;
    if(ft->keys && ft->input[0])
        draw_row_styled(f, buf, x + marker_w, y, w - marker_w, ft->input,
                        ps->in);
    if(ft->keys) return;
    timui_set_focus(f, id);   /* no focus model: the prompt owns keys */
    if(ps->card)
        res = timui_text_area_mut_styled(
            f, id, TIMUI_RECT(x + marker_w, y, w - marker_w, h),
            &ft->pst, TIMUI_TEXT_AREA_ENTER_SUBMITS, ps->in);
    else
        res = timui_text_area_mut(
            f, id, TIMUI_RECT(x + marker_w, y, w - marker_w, h),
            &ft->pst, TIMUI_TEXT_AREA_ENTER_SUBMITS);
    if(res.submitted) *submitted = true;
    complete_refresh(ft);
    complete_auto(ft);
    if(ft->comp_active){
        int row, col;

        input_cell_at(ft, w - marker_w, ft->comp_anchor, &row, &col);
        ft->comp_ax = x + marker_w + col;
        ft->comp_ay = y + row - ft->pst.scroll_y;
        if(ft->comp_ay < y) ft->comp_ay = y;
        if(ft->comp_ay >= y + h) ft->comp_ay = y + h - 1;
        ft->comp_at_seq = ft->draw_seq;
    }
}

static void draw_band(struct fytim *ft, TimuiFrame *f,
                      const struct fytim_layout *lay, bool *submitted)
{
    TimuiCellBuffer *buf = timui_frame_buffer(f);
    const struct fytim_rect *r;
    struct prompt_style ps = prompt_style_(ft);
    TimuiStyle sep_st = ps.sep;
    TimuiStyle dim    = timui_style_make(TIMUI_COLOR_DEFAULT, TIMUI_COLOR_DEFAULT,
                                         TIMUI_ATTR_DIM);
    TimuiStyle bold   = timui_style_make(TIMUI_COLOR_DEFAULT, TIMUI_COLOR_DEFAULT,
                                         TIMUI_ATTR_BOLD);
    TimuiStyle wb_st, header_st, status_st;
    bool card = ps.card;

    wb_st = ft->chrome_style_set[FYTIM_CHROME_WORKBAND] ?
            timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_WORKBAND],
                                  dim) : dim;
    header_st = ft->chrome_style_set[FYTIM_CHROME_HEADER] ?
            timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_HEADER],
                                  bold) : bold;
    status_st = ft->chrome_style_set[FYTIM_CHROME_STATUS] ?
            timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_STATUS],
                                  dim) : dim;

    r = &lay->band[FYTIM_BAND_TRANSCRIPT];
    if(r->h > 0 && (ft->wbands || ft->tail)){
        /* The transcript's live tail sits at the TOP of the region, then
         * the work-bands stack oldest-first below it. Rows are granted
         * bottom-up (newest work-band first, the tail last), so when the
         * region is short the topmost content loses rows first; within a
         * shorted band the top row goes first, then the bottom, then the
         * earliest content lines. */
        struct fytim_workband *foot = wb_footer(ft);
        struct fytim_workband *wb;
        int nb = 0, i, y, avail, tl = styled_rows(ft->tail);
        for(wb = ft->wbands; wb; wb = wb->next) if(wb != foot) nb++;
        {
            struct fytim_workband *arr[nb > 0 ? nb : 1];
            int give[nb > 0 ? nb : 1];
            for(wb = ft->wbands, i = 0; wb; wb = wb->next)
                if(wb != foot) arr[i++] = wb;
            avail = r->h;
            for(i = nb - 1; i >= 0; i--){
                int want = wb_rows(arr[i]);
                give[i] = want < avail ? want : avail;
                avail -= give[i];
            }
            y = r->y;
            if(tl > 0){
                /* the transcript tail: last rows that fit, no chrome */
                int tgive = tl < avail ? tl : avail;
                const char *p = ft->tail;
                int skip = tl - tgive;
                struct draw_run_ctx ctx;
                struct fytim_sgr_parser sp;
                while(skip > 0 && (p = strchr(p, '\n')) != NULL){ p++; skip--; }
                if(tgive > 0 && p){
                    ctx.buf = buf; ctx.x = r->x; ctx.y = y;
                    ctx.max_x = r->x + r->w;
                    ctx.origin_x = ctx.x;
                    ctx.ground = (struct ground){ NULL,
                                                  FYTIM_COLOR_DEFAULT, 0 };
                    ctx.base = timui_style_make(TIMUI_COLOR_DEFAULT,
                                                TIMUI_COLOR_DEFAULT, 0);
                    fytim_sgr_init(&sp);
                    fytim_sgr_feed(&sp, p, strlen(p), draw_run_, &ctx);
                }
                y += tgive;
            }
            for(i = 0; i < nb; i++){
                int rows = give[i], top, bottom, content, lines, skip;
                wb = arr[i];
                if(wb->pane){
                    y += draw_pane_band(f, buf, wb, wb_st, r->x, y, r->w,
                                        rows);
                    continue;
                }
                lines = wb->surface ? surface_content_rows(wb->surface)
                                    : styled_rows(wb->content);
                /* The band's own cap applies FIRST: past it, content shows
                 * its last max_rows lines and the chrome stays -- the rule
                 * and status row are what keep adjacent bands readable.
                 * Only a genuine row shortage (give < wb_rows) then sheds
                 * chrome: top rule first, bottom status next, content last. */
                content = lines;
                if(content < 1)
                    content = ((wb->surface && !wb->surface->collapsed) ||
                               !(wb->top || wb->bottom)) ?
                              1 : 0;
                if(content > wb->max_rows) content = wb->max_rows;
                top = chrome_rows(wb->top);
                bottom = chrome_rows(wb->bottom);
                /*
                 * A band sheds its chrome first, because its content is the
                 * report. A surface sheds content first: its chrome is the
                 * state row of a running program, and a screen one row
                 * shorter costs less than losing what the program is doing.
                 */
                while(top + content + bottom > rows){
                    if(wb->surface && content > 1) content--;
                    else if(top) top--;
                    else if(bottom) bottom = 0;
                    else content--;
                }
                if(top)
                    y += draw_chrome(f, buf, r->x, y, r->w, wb->top, wb_st,
                                     top);
                if(wb->surface){
                    if(content > 0)
                        draw_surface(f, buf, wb->surface, wb_st, r->x, y,
                                     r->w, content);
                    wb->surface->granted = content > 0 ? content : 0;
                }else if(content > 0 && wb->content){
                    const char *p = wb->content;
                    struct draw_run_ctx ctx;
                    struct fytim_sgr_parser sp;
                    skip = lines - content;
                    while(skip > 0 && (p = strchr(p, '\n')) != NULL){ p++; skip--; }
                    if(p){
                        ctx.buf = buf; ctx.x = r->x; ctx.y = y;
                        ctx.max_x = r->x + r->w;
                    ctx.origin_x = ctx.x;
                    ctx.ground = (struct ground){ NULL,
                                                  FYTIM_COLOR_DEFAULT, 0 };
                        ctx.base = timui_style_make(TIMUI_COLOR_DEFAULT,
                                                    TIMUI_COLOR_DEFAULT, 0);
                        fytim_sgr_init(&sp);
                        fytim_sgr_feed(&sp, p, strlen(p), draw_run_, &ctx);
                    }
                }
                y += content;
                if(bottom){
                    if(wb->bottom[0])
                        draw_row_styled(f, buf, r->x, y, r->w, wb->bottom, wb_st);
                    else
                        timui_draw_hline(buf, r->x, y, r->w, wb_st);
                    y++;
                }
            }
        }
    }
    r = &lay->band[FYTIM_BAND_HEADER];
    /* The text goes on the last row; the rows above it stand blank. The
     * right part stands at the right edge, and the text is cut short of
     * it by a blank. */
    if(r->h > 0 && (ft->header || ft->header_right)){
        int rw = ft->header_right ? sgr_disp_width(ft->header_right) : 0;
        int lw = r->w;

        if(rw > r->w) rw = r->w;
        if(rw > 0) lw = r->w - rw - 1;
        if(ft->header && lw > 0)
            draw_row_styled(f, buf, r->x, r->y + r->h - 1, lw, ft->header,
                            header_st);
        if(rw > 0){
            ft->header_right_x = r->x + r->w - rw;
            ft->header_right_y = r->y + r->h - 1;
            ft->header_right_seq = ft->draw_seq;
            /* A plain header is not cut at its width: the blank before the
             * right part is drawn over what ran into it. */
            if(rw < r->w)
                timui_draw_text(buf, ft->header_right_x - 1,
                                ft->header_right_y, (TimuiStr){ " ", 1 },
                                header_st);
            draw_row_styled(f, buf, ft->header_right_x, ft->header_right_y,
                            rw, ft->header_right, header_st);
        }
    }
    r = &lay->band[FYTIM_BAND_SEP_TOP];
    if(r->h > 0){
        if(card){
            timui_draw_fill(buf, TIMUI_RECT(r->x, r->y, r->w, r->h), sep_st);
            draw_prompt_edge(ft, f, &ps, r->x, r->y, r->w, r->h);
        }else
            timui_draw_hline(buf, r->x, r->y, r->w, sep_st);
    }
    r = &lay->band[FYTIM_BAND_PROMPT];
    if(r->h > 0)
        draw_prompt(ft, f, &ps, r->x, r->y, r->w, r->h, submitted);
    r = &lay->band[FYTIM_BAND_SEP_BOTTOM];
    if(r->h > 0){
        if(card){
            timui_draw_fill(buf, TIMUI_RECT(r->x, r->y, r->w, r->h), sep_st);
            draw_prompt_edge(ft, f, &ps, r->x, r->y, r->w, r->h);
        }else
            timui_draw_hline(buf, r->x, r->y, r->w, sep_st);
    }
    r = &lay->band[FYTIM_BAND_STATUS];
    if(r->h > 0){
        if(ft->comp_active)
            draw_completion_ribbon(ft, f, r, status_st);
        else if(ft->status[0])
            draw_row_styled(f, buf, r->x, r->y, r->w,
                            ft->status[0], status_st);
        if(r->h > 1 && ft->status[1])
            draw_row_styled(f, buf, r->x, r->y + 1, r->w,
                            ft->status[1], status_st);
    }
    /*
     * A pane that asked for the rows below the prompt takes the last rows of
     * the band. The layout above was solved for what is left, so nothing it
     * placed reaches them.
     */
    {
        struct fytim_workband *foot = wb_footer(ft);
        int rows = foot ? wb_rows(foot) : 0;
        int h = timui_height(f), w = timui_width(f);

        if(rows > h) rows = h;
        if(foot && rows > 0)
            draw_pane_band(f, buf, foot, wb_st, 0, h - rows, w, rows);
    }
}


/* ---- keys handed to a surface ------------------------------------------ */

static void key_put(struct key_out *k, const char *bytes, size_t n)
{
    size_t cap;
    char *grown;

    if(!n || (k->max && k->len + n > k->max)) return;
    if(k->len + n > k->cap){
        cap = k->cap ? k->cap : 256;
        while(cap < k->len + n) cap *= 2;
        grown = realloc(k->buf, cap);
        if(!grown) return;
        k->buf = grown;
        k->cap = cap;
    }
    memcpy(k->buf + k->len, bytes, n);
    k->len += n;
}

static void key_put_str(struct key_out *k, const char *s)
{
    key_put(k, s, strlen(s));
}

/* The bytes a terminal sends for a named key, or NULL when it has none. */
static const char *key_sequence(TimuiKey key)
{
    switch(key){
    case TIMUI_KEY_ENTER:     return "\r";
    case TIMUI_KEY_TAB:       return "\t";
    case TIMUI_KEY_BACKSPACE: return "\x7f";
    case TIMUI_KEY_ESCAPE:    return "\x1b";
    case TIMUI_KEY_UP:        return "\x1b[A";
    case TIMUI_KEY_DOWN:      return "\x1b[B";
    case TIMUI_KEY_RIGHT:     return "\x1b[C";
    case TIMUI_KEY_LEFT:      return "\x1b[D";
    case TIMUI_KEY_HOME:      return "\x1b[H";
    case TIMUI_KEY_END:       return "\x1b[F";
    case TIMUI_KEY_INSERT:    return "\x1b[2~";
    case TIMUI_KEY_DELETE:    return "\x1b[3~";
    case TIMUI_KEY_PAGE_UP:   return "\x1b[5~";
    case TIMUI_KEY_PAGE_DOWN: return "\x1b[6~";
    case TIMUI_KEY_F1:        return "\x1bOP";
    case TIMUI_KEY_F2:        return "\x1bOQ";
    case TIMUI_KEY_F3:        return "\x1bOR";
    case TIMUI_KEY_F4:        return "\x1bOS";
    case TIMUI_KEY_F5:        return "\x1b[15~";
    case TIMUI_KEY_F6:        return "\x1b[17~";
    case TIMUI_KEY_F7:        return "\x1b[18~";
    case TIMUI_KEY_F8:        return "\x1b[19~";
    case TIMUI_KEY_F9:        return "\x1b[20~";
    case TIMUI_KEY_F10:       return "\x1b[21~";
    case TIMUI_KEY_F11:       return "\x1b[23~";
    case TIMUI_KEY_F12:       return "\x1b[24~";
    default:                  return NULL;
    }
}

/*
 * The control byte of a chord, or 0 when it is not one. A chord is reported
 * either as the letter it was typed with or as the control byte itself, and a
 * host reserving a key such as ^\ needs both to arrive.
 */
static char key_control_byte(uint32_t cp)
{
    if(cp >= 'a' && cp <= 'z') return (char)(cp - 'a' + 1);
    if(cp >= 'A' && cp <= 'Z') return (char)(cp - 'A' + 1);
    if(cp >= '@' && cp <= '_') return (char)(cp - '@');
    if(cp && (cp < 0x20 || cp == 0x7f)) return (char)cp;
    return 0;
}

/* Give @k to the host as one chunk. The last part of a paste goes even when
 * it is empty: the host needs it to end the paste. */
static void surface_keys_emit(struct fytim *ft, struct key_out *k,
                              enum fytim_paste_part part)
{
    struct fytim_event *ev;
    char *dup;

    if(!k->len && part != FYTIM_PASTE_LAST) return;
    dup = malloc(k->len + 1);
    if(!dup){ k->len = 0; return; }
    if(k->len) memcpy(dup, k->buf, k->len);
    dup[k->len] = '\0';
    ev_push(ft, FYTIM_EVENT_SURFACE_KEYS, dup, k->len, 0, 0);
    ev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    ev->surface = ft->keys;
    ev->paste = part;
    k->len = 0;
}

/* The part of a paste that @rec is, after what came before it. */
static enum fytim_paste_part paste_part(struct fytim *ft,
                                        const TimuiInputRecord *rec)
{
    enum fytim_paste_part part;

    if(ft->keys_pasting)
        part = rec->paste_more ? FYTIM_PASTE_MIDDLE : FYTIM_PASTE_LAST;
    else
        part = rec->paste_more ? FYTIM_PASTE_FIRST : FYTIM_PASTE_WHOLE;
    ft->keys_pasting = rec->paste_more != 0;
    return part;
}

/*
 * Encode the input of one frame for the surface holding the keys, in the order
 * it was typed. Order is the whole point: a host reserves a key for itself and
 * reads the key after it, so a chord and its command must not be swapped, and
 * two presses of one key are two presses.
 */
static void surface_keys_collect(struct fytim *ft, TimuiFrame *f)
{
    TimuiInputRecord rec;
    struct key_out k = { 0 };
    const char *seq;
    char utf8[4];
    char ctl;
    int i, n;

    n = timui_input_log_count(f);
    for(i = 0; i < n; i++){
        if(!timui_input_log_at(f, i, &rec)) break;
        /* The keys of the surface mode are the host's or the library's; the
         * bytes before one are the program's. */
        if(!rec.is_text &&
           key_dispatch_(ft, ft->mode_surface, rec.key, rec.codepoint,
                         rec.mods, &k))
            continue;
        /* A paste is a chunk of its own: the host wraps it, not the keys
         * around it. An empty end of nothing started is no paste. */
        if(rec.paste){
            surface_keys_emit(ft, &k, FYTIM_PASTE_NONE);
            if(!rec.paste_len && !rec.paste_more && !ft->keys_pasting)
                continue;
            key_put(&k, rec.paste, rec.paste_len);
            surface_keys_emit(ft, &k, paste_part(ft, &rec));
            continue;
        }
        if(rec.is_text){
            key_put(&k, utf8, fytim_utf8_put_(utf8, rec.codepoint));
            continue;
        }
        if(rec.key == TIMUI_KEY_TAB && (rec.mods & TIMUI_MOD_SHIFT)){
            key_put_str(&k, "\x1b[Z");
            continue;
        }
        seq = key_sequence(rec.key);
        if(seq){
            key_put_str(&k, seq);
            continue;
        }
        /* A chord the key table cannot name: ^C is 0x03, which is the byte
         * the program wants and not an interrupt for this library to act on.
         * An Alt chord is the same byte with an escape before it, which is
         * how a terminal sends one. */
        ctl = (rec.mods & TIMUI_MOD_CTRL) ? key_control_byte(rec.codepoint) : 0;
        if(ctl){
            if(rec.mods & TIMUI_MOD_ALT) key_put_str(&k, "\x1b");
            key_put(&k, &ctl, 1);
            continue;
        }
        if(rec.codepoint && (rec.mods & TIMUI_MOD_ALT)){
            key_put_str(&k, "\x1b");
            key_put(&k, utf8, fytim_utf8_put_(utf8, rec.codepoint));
            continue;
        }
        if(rec.codepoint && !rec.mods)
            key_put(&k, utf8, fytim_utf8_put_(utf8, rec.codepoint));
    }

    surface_keys_emit(ft, &k, FYTIM_PASTE_NONE);
    free(k.buf);
}

/* ---- the mouse on a tile ------------------------------------------------ */

static void ev_push_surface(struct fytim *ft, enum fytim_event_type type,
                            struct fytim_surface *sf, int delta)
{
    struct fytim_event *ev;

    ev_push(ft, type, NULL, 0, 0, 0);
    ev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    ev->surface = sf;
    ev->delta = delta;
    ev->row = 0;
    ev->col = 0;
}

/* A click on the head text of @sf, at its (@row, @col). */
static void ev_push_click(struct fytim *ft, struct fytim_surface *sf, int row,
                          int col)
{
    struct fytim_event *ev;

    ev_push_surface(ft, FYTIM_EVENT_SURFACE_CLICK, sf, 0);
    ev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    ev->row = row;
    ev->col = col;
}

/* The tile drawn over (@x, @y) at the last frame, or NULL. With @controls,
 * only a tile of a pane that draws its controls. */
static struct fytim_surface *tile_at(struct fytim *ft, int x, int y,
                                     bool controls)
{
    struct fytim_workband *wb, *t;
    struct fytim_surface *sf;

    for(wb = ft->wbands; wb; wb = wb->next){
        if(!wb->pane || (controls && !pane_controls_live(wb->pane)))
            continue;
        for(t = wb->pane->tiles; t; t = t->next){
            sf = t->surface;
            if(!sf || sf->rect_w < 1 || sf->rect_h < 1 ||
               sf->rect_seq != ft->draw_seq)
                continue;
            if(x >= sf->rect_x && x < sf->rect_x + sf->rect_w &&
               y >= sf->rect_y && y < sf->rect_y + sf->rect_h)
                return sf;
        }
    }
    return NULL;
}

/*
 * Give a click or a wheel turn to the tile under it. Returns true when the
 * wheel was a tile's, so that it does not also reach the transcript: the
 * user was pointing at one screen and meant that one.
 */
static bool pane_mouse(struct fytim *ft, TimuiFrame *f, bool page_took)
{
    struct fytim_surface *sf;
    int x = 0, y = 0, wheel;
    bool took = false;

    if(!ft->mouse) return false;

    if(timui_mouse_clicked(f, &x, &y)){
        sf = tile_at(ft, x, y, false);
        if(!sf && !page_took){
            /* Off every tile the library drew. A page names the region
             * under the click: a host that draws its tiles on the page
             * finds them there. */
            const char *region = page_region_at(ft, x, y);
            char *text = region ? strdup(region) : NULL;

            ev_push(ft, FYTIM_EVENT_FOCUS_PROMPT, text,
                    text ? strlen(text) : 0, 0, 0);
        }else if(sf){
            unsigned int ctl = sf->wb->in_pane->controls;
            if(y == sf->ctl_y && sf->close_x >= 0 && x == sf->close_x){
                ev_push_surface(ft, FYTIM_EVENT_SURFACE_CLOSE, sf, 0);
            }else if(y == sf->ctl_y && sf->zoom_x >= 0 && x == sf->zoom_x){
                ev_push_surface(ft, FYTIM_EVENT_SURFACE_ZOOM, sf, 0);
            }else if(sf->page_rows && page_tile_act(ft, sf, x, y)){
                /* The host placed its controls: it said which one. */
            }else if(sf->bar_x >= 0 && x == sf->bar_x){
                /* On the bar: the ends step a row when they are arrows, and
                 * the track pages toward where the user pointed. */
                /* The bar stands under the head, not at the top of the
                 * tile. */
                int top = sf->bar_y, bot = sf->bar_y + sf->bar_h - 1;
                int page = sf->granted > 0 ? sf->granted : 1;
                if((ctl & FYTIM_WORKPANE_ARROWS) && y == top)
                    ev_push_surface(ft, FYTIM_EVENT_SURFACE_SCROLL, sf, 1);
                else if((ctl & FYTIM_WORKPANE_ARROWS) && y == bot)
                    ev_push_surface(ft, FYTIM_EVENT_SURFACE_SCROLL, sf, -1);
                else if(y < top + sf->bar_h / 2)
                    ev_push_surface(ft, FYTIM_EVENT_SURFACE_SCROLL, sf, page);
                else
                    ev_push_surface(ft, FYTIM_EVENT_SURFACE_SCROLL, sf, -page);
            }else{
                /* Anywhere else on the tile gives it the keys. */
                ev_push_surface(ft, FYTIM_EVENT_SURFACE_FOCUS, sf, 0);
                if(sf->head_rows > 0 && y >= sf->head_y &&
                   y < sf->head_y + sf->head_rows && x >= sf->head_x)
                    /* The head is the host's: say which of its cells it
                     * was. */
                    ev_push_click(ft, sf, y - sf->head_y, x - sf->head_x);
            }
        }
    }

    wheel = timui_mouse_wheel(f);
    if(wheel){
        int down = 0;
        timui_mouse_state(f, &x, &y, &down);
        /* A pane without controls leaves the wheel to the transcript. */
        sf = tile_at(ft, x, y, true);
        if(sf){
            /* A turn of the wheel is three rows, as over the transcript. */
            ev_push_surface(ft, FYTIM_EVENT_SURFACE_SCROLL, sf, wheel * 3);
            took = true;
        }
    }
    return took;
}

/* ---- the page ----------------------------------------------------------- */

static bool page_id_valid(const char *id)
{
    size_t n;

    if(!id) return false;
    for(n = 0; id[n]; n++){
        char c = id[n];

        if(n >= FYTIM_PAGE_ID_MAX) return false;
        if(!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
             c == ':' || c == '/'))
            return false;
    }
    return n > 0;
}

/* The ids the library draws itself; no component can be bound to them. */
static bool page_id_builtin(const char *id)
{
    return !strcmp(id, "tail") || !strcmp(id, "prompt") ||
           !strcmp(id, "completion");
}

static void page_free(struct fytim *ft)
{
    regions_free(ft->page_regions, ft->page_nregions);
    free(ft->page_rows);
    ft->page_regions = NULL;
    ft->page_rows = NULL;
    ft->page_nregions = 0;
    ft->page_h = 0;
    ft->page_set = false;
}

static bool page_region_valid(const struct fytim_page_region *r)
{
    if(!page_id_valid(r->id)) return false;
    if(r->row < 0 || r->col < 0 || r->width < 0 || r->height < 0)
        return false;
    if(r->height > INT_MAX - r->row || r->width > INT_MAX - r->col)
        return false;
    if(r->kind == FYTIM_PAGE_ACT) return r->height == 1;
    return r->kind == FYTIM_PAGE_SLOT || r->kind == FYTIM_PAGE_TEXT;
}

/*
 * Check and copy the rows and the regions of a page. On success *@textp and
 * *@copyp are owned by the caller, *@rowsp is the number of rows, the lowest
 * region bottom included. Nothing is allocated on failure.
 */
static enum fytim_result page_copy(const char *rows, size_t len,
                                   const struct fytim_page_region *regions,
                                   size_t count, char **textp,
                                   struct fytim_page_region **copyp,
                                   int *rowsp)
{
    struct fytim_page_region *copy = NULL;
    char *text;
    size_t i;
    int h;

    if((!rows && len) || (!regions && count) ||
       count > FYTIM_PAGE_REGIONS_MAX)
        return FYTIM_ERR_INVALID;
    if(len && !rendered_only(rows, len)) return FYTIM_ERR_INVALID;
    for(i = 0; i < count; i++)
        if(!page_region_valid(&regions[i])) return FYTIM_ERR_INVALID;

    text = malloc(len + 1);
    if(!text) return FYTIM_ERR_NOMEM;
    if(len) memcpy(text, rows, len);
    text[len] = '\0';
    if(count){
        copy = calloc(count, sizeof *copy);
        if(!copy){
            free(text);
            return FYTIM_ERR_NOMEM;
        }
    }
    h = styled_rows(text);
    for(i = 0; i < count; i++){
        copy[i] = regions[i];
        copy[i].id = strdup(regions[i].id);
        if(!copy[i].id){
            regions_free(copy, i);
            free(text);
            return FYTIM_ERR_NOMEM;
        }
        if(regions[i].row + regions[i].height > h)
            h = regions[i].row + regions[i].height;
    }
    *textp = text;
    *copyp = copy;
    *rowsp = h;
    return FYTIM_OK;
}

/* The text region @id of the page, or NULL. */
static const struct fytim_page_region *page_text_region(const struct fytim *ft,
                                                        const char *id)
{
    size_t i;

    if(!ft->page_set || !id || !*id) return NULL;
    for(i = 0; i < ft->page_nregions; i++)
        if((ft->page_regions[i].kind == FYTIM_PAGE_TEXT ||
            ft->page_regions[i].kind == FYTIM_PAGE_SLOT) &&
           ft->page_regions[i].width > 0 && ft->page_regions[i].height > 0 &&
           !strcmp(ft->page_regions[i].id, id))
            return &ft->page_regions[i];
    return NULL;
}

enum fytim_result fytim_page_set(struct fytim *ft, const char *rows,
                                 size_t len,
                                 const struct fytim_page_region *regions,
                                 size_t count)
{
    struct fytim_page_region *copy;
    enum fytim_result res;
    char *text;
    int h;

    if(!ft) return FYTIM_ERR_INVALID;
    res = page_copy(rows, len, regions, count, &text, &copy, &h);
    if(res != FYTIM_OK) return res;
    page_free(ft);
    ft->page_rows = text;
    ft->page_regions = copy;
    ft->page_nregions = count;
    ft->page_h = h;
    ft->page_set = true;
    /* A selection stands only on the region it was made in. */
    if((ft->sel_shown || ft->sel_dragging) && !page_text_region(ft, ft->sel_id))
        fytim_selection_clear(ft);
    return FYTIM_OK;
}

void fytim_page_clear(struct fytim *ft)
{
    if(!ft) return;
    fytim_selection_clear(ft);
    page_free(ft);
}

void fytim_selection_clear(struct fytim *ft)
{
    if(!ft) return;
    ft->sel_dragging = false;
    ft->sel_shown = false;
    ft->sel_id[0] = '\0';
}

/* Write all @n bytes to @fd, and wait for writability; in timui_core.c. */
int timui_write_all_(int fd, const void *d, size_t n);

/* The transport of fytim_copy(): the output of the terminal, written whole.
 * The output shares the non-blocking description of the input, so a terminal
 * that has not read what it was sent makes a write return EAGAIN. A copy that
 * stopped there would leave an OSC 52 with no end, which no terminal acts on. */
static int copy_write_(TimuiTransport *t, const void *data, size_t len)
{
    const int *fd = t->ctx;

    if(len > INT_MAX) return -1;
    return timui_write_all_(*fd, data, len) == (int)len ? 0 : -1;
}

enum fytim_result fytim_copy(struct fytim *ft, const char *text, size_t len)
{
    TimuiTransport t;
    TimuiStr str;

    if(!ft || !text || !len) return FYTIM_ERR_INVALID;
    if(!ft->clipboard) return FYTIM_ERR_UNSUPPORTED;
    memset(&t, 0, sizeof t);
    t.write = copy_write_;
    t.ctx = &ft->out_fd;
    str.ptr = text;
    str.len = len;
    timui_clipboard_set(&t, str);
    return FYTIM_OK;
}

static char *paste_cb_(void *user, const char *ptr, size_t len)
{
    struct fytim *ft = user;

    return ft->paste_fn ? ft->paste_fn(ft->paste_user, ptr, len) : NULL;
}

void fytim_set_paste_filter(struct fytim *ft, fytim_paste_fn fn, void *user)
{
    if(!ft || !ft->ui) return;
    ft->paste_fn = fn;
    ft->paste_user = user;
    timui_set_paste_filter(ft->ui, fn ? paste_cb_ : NULL, ft);
}

/* A string of the answer to a read of the clipboard: the end of it is an
 * event. */
static void osc_cb_(void *user, const char *ptr, size_t len)
{
    struct fytim *ft = user;
    enum fytim_clip_status st = fytim_clip_feed(&ft->clip, ptr, len);
    struct fytim_event *qe;
    size_t n = 0;
    char *data = NULL;

    if(st == FYTIM_CLIP_PENDING) return;
    if(st == FYTIM_CLIP_OK) data = (char *)fytim_clip_take(&ft->clip, &n);
    if(st == FYTIM_CLIP_OK && !data) st = FYTIM_CLIP_FAILED;
    ev_push(ft, FYTIM_EVENT_CLIPBOARD, data, n, 0, 0);
    qe = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    qe->clipboard = (enum fytim_clipboard_status)st;
    fytim_clip_cancel(&ft->clip);
}

enum fytim_result fytim_clipboard_request(struct fytim *ft, const char *mime,
                                          size_t max_bytes)
{
    char *req;
    size_t n;
    int rc;

    if(!ft || !mime || !max_bytes) return FYTIM_ERR_INVALID;
    if(!ft->clipboard_read) return FYTIM_ERR_UNSUPPORTED;
    if(ft->closed) return FYTIM_ERR_CLOSED;
    rc = fytim_clip_begin(&ft->clip, mime, max_bytes, &req, &n);
    if(rc) return rc == -2 ? FYTIM_ERR_NOMEM : FYTIM_ERR_INVALID;
    if(timui_write_all_(ft->out_fd, req, n) != (int)n){
        fytim_clip_cancel(&ft->clip);
        free(req);
        return FYTIM_ERR_IO;
    }
    free(req);
    return FYTIM_OK;
}

void fytim_clipboard_cancel(struct fytim *ft)
{
    if(ft) fytim_clip_cancel(&ft->clip);
}

bool fytim_clipboard_pending(const struct fytim *ft)
{
    return ft && ft->clip.active;
}

enum fytim_result fytim_emit(struct fytim *ft, const void *data, size_t len)
{
    if(!ft || !data || !len || len > INT_MAX) return FYTIM_ERR_INVALID;
    if(ft->closed) return FYTIM_ERR_CLOSED;
    return timui_write_all_(ft->out_fd, data, len) == (int)len ?
           FYTIM_OK : FYTIM_ERR_IO;
}

bool fytim_page_active(const struct fytim *ft)
{
    return ft && ft->page_set;
}

int fytim_page_rows(const struct fytim *ft)
{
    return ft && ft->page_set ? ft->page_h : 0;
}

bool fytim_prompt_card(const struct fytim *ft)
{
    return ft && ft->ui && prompt_style_(ft).card;
}

int fytim_tail_rows(const struct fytim *ft)
{
    return ft ? styled_rows(ft->tail) : 0;
}

const char *fytim_tail_content(const struct fytim *ft, int *rows)
{
    if(rows) *rows = ft ? styled_rows(ft->tail) : 0;
    return ft ? ft->tail : NULL;
}

int fytim_prompt_rows(const struct fytim *ft)
{
    return ft ? prompt_lines(ft) : 0;
}

bool fytim_completion_active(const struct fytim *ft)
{
    return ft && ft->comp_active;
}

int fytim_surface_rows(const struct fytim_surface *sf)
{
    return sf ? wb_rows(sf->wb) : 0;
}

int fytim_workband_rows(const struct fytim_workband *wb)
{
    return wb ? wb_rows(wb) : 0;
}

int fytim_workpane_rows(const struct fytim_workpane *wp)
{
    int rows;

    if(!wp) return 0;
    rows = pane_rows(wp);
    if(rows < 1) return 0;
    /* A slot draws no chrome of the pane: the page states the chrome. */
    rows -= chrome_rows(wp->wb->top) + chrome_rows(wp->wb->bottom);
    return rows > 0 ? rows : 0;
}

enum fytim_result fytim_surface_set_page(struct fytim_surface *sf,
                                         const char *rows, size_t len,
                                         const struct fytim_page_region *regions,
                                         size_t count)
{
    const struct fytim_page_region *screen = NULL;
    struct fytim_page_region *copy;
    enum fytim_result res;
    char *text;
    size_t i;
    int h, lines;

    /* A page is a tile's: a pane places it, and only a pane draws one. */
    if(!sf || !sf->wb || !sf->wb->in_pane) return FYTIM_ERR_INVALID;
    if(!rows){
        if(len || count) return FYTIM_ERR_INVALID;
        surface_page_free(sf);
        return FYTIM_OK;
    }
    for(i = 0; regions && i < count; i++){
        if(regions[i].kind != FYTIM_PAGE_SLOT || !regions[i].id ||
           strcmp(regions[i].id, "screen"))
            continue;
        if(screen) return FYTIM_ERR_INVALID;
        screen = &regions[i];
    }
    res = page_copy(rows, len, regions, count, &text, &copy, &h);
    if(res != FYTIM_OK) return res;
    surface_page_free(sf);
    lines = styled_rows(text);
    sf->page_rows = text;
    sf->page_regions = copy;
    sf->page_nregions = count;
    if(screen){
        sf->page_above = screen->row < lines ? screen->row : lines;
        sf->page_screen_h = screen->height;
        sf->page_below = lines - screen->row - screen->height;
        if(sf->page_below < 0) sf->page_below = 0;
    }else{
        sf->page_above = lines;
        sf->page_screen_h = 0;
        sf->page_below = 0;
    }
    (void)h;
    return FYTIM_OK;
}

enum fytim_result fytim_surface_set_page_view(struct fytim_surface *sf,
                                              enum fytim_page_view view)
{
    if(!sf) return FYTIM_ERR_INVALID;
    if(view != FYTIM_PAGE_VIEW_FULL && view != FYTIM_PAGE_VIEW_SCREEN &&
       view != FYTIM_PAGE_VIEW_HEAD)
        return FYTIM_ERR_INVALID;
    sf->page_view = view;
    return FYTIM_OK;
}

/* The rows a tile takes above and below its content: its page, or its
 * chrome. */
static int tile_top_rows(const struct fytim_workband *t)
{
    if(t->surface && t->surface->page_rows) return t->surface->page_above;
    return chrome_rows(t->top);
}

static int tile_bottom_rows(const struct fytim_workband *t)
{
    if(t->surface && t->surface->page_rows) return t->surface->page_below;
    return chrome_rows(t->bottom);
}

/* The text after the first @n rows of @text. */
static const char *rows_after(const char *text, int n)
{
    const char *p = text;

    while(n-- > 0 && p && (p = strchr(p, '\n')) != NULL)
        p++;
    return p ? p : "";
}

/* A click on the rows of a tile page: report the act under it, if any. */
static bool page_tile_act(struct fytim *ft, struct fytim_surface *sf, int x,
                          int y)
{
    const struct fytim_page_region *r;
    struct fytim_event *ev;
    char *text;
    size_t i;
    int line, col;

    if(!sf->page_rows) return false;
    if(y >= sf->page_top_y && y < sf->page_top_y + sf->page_top_n)
        line = y - sf->page_top_y;
    else if(y >= sf->page_bottom_y &&
            y < sf->page_bottom_y + sf->page_bottom_n)
        line = sf->page_above + sf->page_screen_h + (y - sf->page_bottom_y);
    else
        return false;
    col = x - sf->page_x;
    for(i = 0; i < sf->page_nregions; i++){
        r = &sf->page_regions[i];
        if(r->kind != FYTIM_PAGE_ACT || r->row != line || col < r->col ||
           col >= r->col + r->width)
            continue;
        text = strdup(r->id);
        if(!text) return true;
        ev_push(ft, FYTIM_EVENT_ACT, text, strlen(text), 0, 0);
        ev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
        ev->surface = sf;
        ev->row = line;
        ev->col = col;
        return true;
    }
    return false;
}

/*
 * The band that holds slot @id, among the bands of @ft and the tiles of its
 * panes, or NULL.
 */
static struct fytim_workband *slot_holder(const struct fytim *ft,
                                          const char *id)
{
    struct fytim_workband *wb, *t;

    for(wb = ft->wbands; wb; wb = wb->next){
        if(wb->slot_id && !strcmp(wb->slot_id, id)) return wb;
        if(!wb->pane) continue;
        for(t = wb->pane->tiles; t; t = t->next)
            if(t->slot_id && !strcmp(t->slot_id, id)) return t;
    }
    return NULL;
}

/*
 * An id is held by one band at a time: binding it takes it from another. A
 * tile of a pane can hold one too, so that a page places the tiles itself; a
 * page binds the pane or its tiles, not both.
 */
static enum fytim_result wb_bind(struct fytim_workband *wb, const char *id)
{
    struct fytim_workband *o;
    char *copy = NULL;

    if(!wb) return FYTIM_ERR_INVALID;
    if(id){
        if(!page_id_valid(id) || page_id_builtin(id))
            return FYTIM_ERR_INVALID;
        copy = strdup(id);
        if(!copy) return FYTIM_ERR_NOMEM;
        while((o = slot_holder(wb->owner, id)) != NULL && o != wb){
            free(o->slot_id);
            o->slot_id = NULL;
        }
    }
    free(wb->slot_id);
    wb->slot_id = copy;
    return FYTIM_OK;
}

enum fytim_result fytim_workband_bind(struct fytim_workband *wb,
                                      const char *id)
{
    return wb_bind(wb, id);
}

enum fytim_result fytim_surface_bind(struct fytim_surface *sf, const char *id)
{
    return sf ? wb_bind(sf->wb, id) : FYTIM_ERR_INVALID;
}

enum fytim_result fytim_workpane_bind(struct fytim_workpane *wp,
                                      const char *id)
{
    return wp ? wb_bind(wp->wb, id) : FYTIM_ERR_INVALID;
}

static struct fytim_workband *wb_bound(const struct fytim *ft, const char *id)
{
    return slot_holder(ft, id);
}

/*
 * Draw styled rows into a region of @h rows: the first rows, or the last rows
 * when @last is set, which is what a band or the tail shows. Nothing is drawn
 * below the region.
 */
static void draw_rows_in(TimuiCellBuffer *buf, const char *text, int x, int y,
                         int w, int h, bool last)
{
    struct draw_run_ctx ctx;
    struct fytim_sgr_parser sp;
    const char *p = text, *end;
    int skip, n;

    if(!text || !*text || w < 1 || h < 1) return;
    skip = last ? styled_rows(text) - h : 0;
    while(skip > 0 && (p = strchr(p, '\n')) != NULL){ p++; skip--; }
    if(!p) return;
    for(end = p, n = 0; *end && n < h; end++)
        if(*end == '\n') n++;
    ctx.buf = buf;
    ctx.x = x;
    ctx.y = y;
    ctx.max_x = x + w;
    ctx.origin_x = x;
    ctx.ground = (struct ground){ NULL, FYTIM_COLOR_DEFAULT, 0 };
    ctx.base = timui_style_make(TIMUI_COLOR_DEFAULT, TIMUI_COLOR_DEFAULT, 0);
    fytim_sgr_init(&sp);
    fytim_sgr_feed(&sp, p, (size_t)(end - p), draw_run_, &ctx);
}

/* The head and foot rows the tiles placed in slots on page row @row reserve. */
static void slot_row_reserve(const struct fytim *ft, int row, int *topp,
                             int *bottomp)
{
    const struct fytim_page_region *pr;
    struct fytim_workband *t;
    size_t i;

    *topp = *bottomp = 0;
    for(i = 0; i < ft->page_nregions; i++){
        pr = &ft->page_regions[i];
        if(pr->kind != FYTIM_PAGE_SLOT || pr->row != row) continue;
        t = wb_bound(ft, pr->id);
        if(!t || !t->in_pane || !t->surface) continue;
        if(tile_top_rows(t) > *topp) *topp = tile_top_rows(t);
        if(tile_bottom_rows(t) > *bottomp) *bottomp = tile_bottom_rows(t);
    }
}

/*
 * One slot: the component bound to its id draws in the region, and a surface
 * there is granted the region. Chrome that a band or a pane was given with
 * set_top or set_bottom is not drawn in a slot: the page states the chrome.
 */
static void draw_slot(struct fytim *ft, TimuiFrame *f,
                      const struct fytim_page_region *r, TimuiStyle chrome,
                      TimuiStyle status_st, bool *submitted)
{
    TimuiCellBuffer *buf = timui_frame_buffer(f);
    int fw = timui_width(f), fh = timui_height(f);
    int x = r->col, y = r->row, w = r->width, h = r->height;
    struct fytim_workband *wb;
    struct fytim_surface *sf;
    int rows;

    if(x >= fw || y >= fh) return;
    if(w > fw - x) w = fw - x;
    if(h > fh - y) h = fh - y;
    if(w < 1 || h < 1) return;

    if(!strcmp(r->id, "tail")){
        draw_rows_in(buf, ft->tail, x, y, w, h, true);
        return;
    }
    if(!strcmp(r->id, "prompt")){
        struct prompt_style ps = prompt_style_(ft);

        /* On a card the slot is the card: its first and last rows frame the
         * editor, as the band stack frames it. */
        if(ps.card && h >= 3){
            timui_draw_fill(buf, TIMUI_RECT(x, y, w, h), ps.in);
            draw_prompt_edge(ft, f, &ps, x, y, w, h);
            draw_prompt(ft, f, &ps, x, y + 1, w, h - 2, submitted);
        }else{
            draw_prompt(ft, f, &ps, x, y, w, h, submitted);
        }
        return;
    }
    if(!strcmp(r->id, "completion")){
        struct fytim_rect rect = { x, y, w, h };

        if(ft->comp_active)
            draw_completion_ribbon(ft, f, &rect, status_st);
        return;
    }
    wb = wb_bound(ft, r->id);
    if(!wb) return;
    /* A tile the page placed is drawn as its pane draws it: head, marks,
     * screen and foot, granted the slot. The tiles whose slots start on this
     * row reserve the tallest head and foot among them, as the tiles of one
     * grid row do, so their screens stand level. */
    if(wb->in_pane){
        int top = 0, bottom = 0;

        slot_row_reserve(ft, r->row, &top, &bottom);
        draw_tile(f, buf, wb->in_pane, wb, chrome, x, y, w, h, top, bottom);
        return;
    }
    if(wb->pane){
        draw_pane(f, buf, wb->pane, chrome, x, y, w, h);
        return;
    }
    sf = wb->surface;
    if(!sf){
        draw_rows_in(buf, wb->content, x, y, w, h, true);
        wb->granted_cols = w;
        return;
    }
    rows = surface_content_rows(sf);
    if(rows > h) rows = h;
    if(rows < 1) rows = 1;
    sf->rect_x = x; sf->rect_y = y;
    sf->rect_w = w; sf->rect_h = h;
    sf->rect_seq = ft->draw_seq;
    sf->bar_x = sf->zoom_x = sf->close_x = sf->ctl_y = -1;
    sf->head_rows = 0;
    draw_surface(f, buf, sf, chrome, x, y, w, rows);
    sf->granted = rows;
}

/* Reverse the cells of the selection, in reading order between its ends. */
static void page_selection_draw(struct fytim *ft, TimuiFrame *f)
{
    TimuiCellBuffer *b = timui_frame_buffer(f);
    const struct fytim_page_region *r;
    int r0, c0, r1, c1, row, col, from, to, x, y;

    if(!ft->sel_shown || !b) return;
    r = page_text_region(ft, ft->sel_id);
    if(!r) return;
    r0 = ft->sel_row0; c0 = ft->sel_col0;
    r1 = ft->sel_row1; c1 = ft->sel_col1;
    if(r1 < r0 || (r1 == r0 && c1 < c0)){
        r0 = ft->sel_row1; c0 = ft->sel_col1;
        r1 = ft->sel_row0; c1 = ft->sel_col0;
    }
    for(row = r0; row <= r1; row++){
        from = row == r0 ? c0 : 0;
        to = row == r1 ? c1 : r->width - 1;
        for(col = from; col <= to; col++){
            x = r->col + col;
            y = r->row + row;
            if(x < 0 || y < 0 || x >= b->w || y >= b->h) continue;
            b->cells[(size_t)y * (size_t)b->w + (size_t)x].attrs |=
                TIMUI_ATTR_REVERSE;
        }
    }
}

static void draw_page(struct fytim *ft, TimuiFrame *f, bool *submitted)
{
    TimuiStyle dim = timui_style_make(TIMUI_COLOR_DEFAULT, TIMUI_COLOR_DEFAULT,
                                      TIMUI_ATTR_DIM);
    TimuiStyle wb_st, status_st;
    struct fytim_workband *pb, *t;
    size_t i;

    /* A tile is granted what a slot or its pane draws it in this frame, and
     * nothing when the page placed it nowhere. */
    for(pb = ft->wbands; pb; pb = pb->next)
        if(pb->pane)
            for(t = pb->pane->tiles; t; t = t->next)
                tile_unplaced(t);

    wb_st = ft->chrome_style_set[FYTIM_CHROME_WORKBAND] ?
            timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_WORKBAND],
                                  dim) : dim;
    status_st = ft->chrome_style_set[FYTIM_CHROME_STATUS] ?
            timui_style_from_sgr_(&ft->chrome_style[FYTIM_CHROME_STATUS],
                                  dim) : dim;
    draw_rows_in(timui_frame_buffer(f), ft->page_rows, 0, 0, timui_width(f),
                 timui_height(f), false);
    for(i = 0; i < ft->page_nregions; i++)
        if(ft->page_regions[i].kind == FYTIM_PAGE_SLOT)
            draw_slot(ft, f, &ft->page_regions[i], wb_st, status_st,
                      submitted);
    page_selection_draw(ft, f);
}

/* The page when one is set, else the band stack. */
static void draw_screen(struct fytim *ft, TimuiFrame *f, bool *submitted)
{
    struct fytim_layout lay;

    /* A tile that this frame does not draw keeps the rectangle of an older
     * one: the sequence says which rectangles are on the screen. */
    ft->draw_seq++;
    if(ft->page_set){
        draw_page(ft, f, submitted);
    }else if(fytim_layout_compute_chrome(timui_width(f),
                                         layout_height(ft, timui_height(f)),
                                         prompt_lines(ft), ft->header_rows,
                                         &lay)){
        layout_drop_empty_chrome(ft, &lay);
        draw_band(ft, f, &lay, submitted);
    }
    draw_layers(ft, f);
}

/* The cell @x, @y of the screen as a cell of @r, stopped at its edges. */
static void page_text_cell(const struct fytim_page_region *r, int x, int y,
                           int *rowp, int *colp)
{
    int row = y - r->row, col = x - r->col;

    if(row > r->height - 1) row = r->height - 1;
    if(row < 0) row = 0;
    if(col > r->width - 1) col = r->width - 1;
    if(col < 0) col = 0;
    *rowp = row;
    *colp = col;
}

/*
 * A drag over a text region: a press in it starts a selection, the mouse takes
 * its end to the cell it is over, and a release reports the selection when the
 * drag moved. A press and a release on one cell is a click.
 */
static void page_select(struct fytim *ft, TimuiFrame *f, bool pressed,
                        int px, int py)
{
    const struct fytim_page_region *r;
    struct fytim_event *ev;
    int x = 0, y = 0, down = 0;
    char *text;
    size_t i;

    if(pressed){
        fytim_selection_clear(ft);
        for(i = 0; i < ft->page_nregions; i++){
            r = &ft->page_regions[i];
            if((r->kind != FYTIM_PAGE_TEXT && r->kind != FYTIM_PAGE_SLOT) ||
               r->width < 1 || r->height < 1 ||
               py < r->row || py >= r->row + r->height ||
               px < r->col || px >= r->col + r->width)
                continue;
            snprintf(ft->sel_id, sizeof ft->sel_id, "%s", r->id);
            ft->sel_row0 = ft->sel_row1 = py - r->row;
            ft->sel_col0 = ft->sel_col1 = px - r->col;
            ft->sel_dragging = true;
            /* No break: a later region stands on an earlier one, as a tile
             * stands on the canvas of a page, so the last that holds the
             * cell is the one the user pressed. */
        }
    }
    if(!ft->sel_dragging) return;
    r = page_text_region(ft, ft->sel_id);
    if(!r){
        fytim_selection_clear(ft);
        return;
    }
    (void)timui_mouse_state(f, &x, &y, &down);
    page_text_cell(r, x, y, &ft->sel_row1, &ft->sel_col1);
    if(ft->sel_row1 != ft->sel_row0 || ft->sel_col1 != ft->sel_col0)
        ft->sel_shown = true;
    if(down) return;
    ft->sel_dragging = false;
    if(!ft->sel_shown) return;
    text = strdup(r->id);
    if(!text) return;
    ev_push(ft, FYTIM_EVENT_SELECT, text, strlen(text), 0, 0);
    ev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    ev->row = ft->sel_row0;
    ev->col = ft->sel_col0;
    ev->end_row = ft->sel_row1;
    ev->end_col = ft->sel_col1;
}

/* Two presses on one cell of a text region within FYTIM_DOUBLE_CLICK_MS are a
 * double click: report the region and the cell, counted from it. A third press
 * starts again, so a triple click is a double click and a click. */
#define FYTIM_DOUBLE_CLICK_MS 400

static void page_double_click(struct fytim *ft, int x, int y, int clicks)
{
    const struct fytim_page_region *r;
    struct fytim_event *ev;
    uint64_t now;
    const char *id;
    char *text;
    size_t i;

    id = page_region_at(ft, x, y);
    r = NULL;
    if(id)
        for(i = ft->page_nregions; i-- > 0; )
            if(ft->page_regions[i].kind == FYTIM_PAGE_TEXT &&
               !strcmp(ft->page_regions[i].id, id)){
                r = &ft->page_regions[i];
                break;
            }
    if(!r || r->width < 1 || r->height < 1 ||
       x < r->col || x >= r->col + r->width ||
       y < r->row || y >= r->row + r->height){
        ft->dc_armed = false;
        return;
    }
    now = clock_ms_(ft);
    /* Two presses that one frame read together are a double click. */
    if(clicks >= 2) ft->dc_armed = true, ft->dc_x = x, ft->dc_y = y,
                    ft->dc_time = now;
    if(!ft->dc_armed || ft->dc_x != x || ft->dc_y != y ||
       now - ft->dc_time > FYTIM_DOUBLE_CLICK_MS){
        ft->dc_armed = true;
        ft->dc_x = x;
        ft->dc_y = y;
        ft->dc_time = now;
        return;
    }
    ft->dc_armed = false;
    text = strdup(r->id);
    if(!text) return;
    ev_push(ft, FYTIM_EVENT_DOUBLE_CLICK, text, strlen(text), 0, 0);
    ev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
    ev->row = y - r->row;
    ev->col = x - r->col;
}

/* A click on an act region of the page, and a drag over a text region. The
 * library acts on nothing. */
/* Returns true when a click was on an act of the page. */
static bool page_mouse(struct fytim *ft, TimuiFrame *f)
{
    const struct fytim_page_region *r;
    int x = 0, y = 0;
    bool pressed;
    char *text;
    size_t i;

    if(!ft->mouse || !ft->page_set) return false;
    pressed = timui_mouse_clicked(f, &x, &y) != 0;
    page_select(ft, f, pressed, x, y);
    if(!pressed) return false;
    for(i = 0; i < ft->page_nregions; i++){
        r = &ft->page_regions[i];
        if(r->kind != FYTIM_PAGE_ACT || y != r->row || x < r->col ||
           x >= r->col + r->width)
            continue;
        text = strdup(r->id);
        if(text)
            ev_push(ft, FYTIM_EVENT_ACT, text, strlen(text), 0, 0);
        ft->dc_armed = false;
        return true;
    }
    page_double_click(ft, x, y, timui_mouse_click_count(f));
    return false;
}

/* The id of the last region of the page that holds the cell @x, @y, or NULL.
 * A later region stands on an earlier one. An act is a label, not a place to
 * scroll. */
static const char *page_region_at(const struct fytim *ft, int x, int y)
{
    const struct fytim_page_region *r;
    size_t i;

    if(!ft->page_set) return NULL;
    for(i = ft->page_nregions; i-- > 0; ){
        r = &ft->page_regions[i];
        if(r->kind == FYTIM_PAGE_ACT) continue;
        if(x >= r->col && x < r->col + r->width &&
           y >= r->row && y < r->row + r->height)
            return r->id;
    }
    return NULL;
}

/*
 * The mouse of one frame: the acts of the page, the tiles, and the wheel over
 * the rest. It runs whether the prompt or a tile holds the keys, so a click
 * can move the keys either way. PageUp and PageDown scroll only when @paging:
 * a tile that holds the keys takes them.
 */
static void pump_mouse(struct fytim *ft, TimuiFrame *f)
{
    bool page_took;

    page_took = page_mouse(ft, f);
    if(!page_took && ft->mouse){
        int cx = 0, cy = 0;

        if(timui_mouse_clicked(f, &cx, &cy) && header_act_click(ft, cx, cy))
            page_took = true;
    }
    if(!pane_mouse(ft, f, page_took) && timui_mouse_wheel(f)){
        struct fytim_event *sev;
        int delta = timui_mouse_wheel(f) * 3;
        int mx = 0, my = 0, down = 0;
        const char *region;
        char *text;

        (void)timui_mouse_state(f, &mx, &my, &down);
        region = page_region_at(ft, mx, my);
        /* The host moves the text of the region: a selection there would
         * stand on other text. */
        if(!region || !strcmp(region, ft->sel_id))
            fytim_selection_clear(ft);
        text = region ? strdup(region) : NULL;
        ev_push(ft, FYTIM_EVENT_SCROLLBACK, text, text ? strlen(text) : 0,
                0, 0);
        sev = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
        if(sev->type == FYTIM_EVENT_SCROLLBACK) sev->delta = delta;
    }
}

/* ---- the pump ----------------------------------------------------------- */

enum fytim_result fytim_pump(struct fytim *ft)
{
    TimuiFrame *f = NULL;
    bool submitted = false;
    bool resized = false;
    TimuiResult tr;

    if(!ft || !ft->ui) return FYTIM_ERR_INVALID;
    if(ft->closed) return FYTIM_ERR_CLOSED;
    if(ft->suspended) return FYTIM_OK;   /* terminal belongs to the child */

    /* the streaming reply ended: work-bands that finished during it may
     * now retire into the transcript, in finish order */
    if(!ft->tail && !ft->tail_streaming) wb_flush_finished(ft);

    /* geometry: sample the terminal (cheap ioctl; pipes keep the default)
     * and size the band for the work-bands and the prompt lines being
     * edited */
    {
        int nw = ft->term_w, nh = ft->term_h;
        int want;
        if(timui_term_size(ft->out_fd, &nw, &nh) == TIMUI_OK &&
           nw > 0 && nh > 0 && (nw != ft->term_w || nh != ft->term_h)){
            ft->term_w = nw;
            ft->term_h = nh;
            resized = true;
            /* the terminal rewrapped the screen: the page asks where it is */
            timui_inline_locate(ft->ui);
            ev_push(ft, FYTIM_EVENT_RESIZE, NULL, 0, nw, nh);
        }
        /*
         * With no prompt the separators that frame it go too, so the band
         * asks only for what is left: the header, the status and the work
         * bands. The layout drops an empty header or status after that.
         */
        if(ft->page_set)
            want = ft->page_h > 0 ? ft->page_h : 1;
        else if(prompt_lines(ft) > 0)
            want = FYTIM_CHROME_ROWS + wb_rows_total(ft) +
                   (prompt_lines(ft) - 1) +
                   (ft->header_rows - FYTIM_HEADER_ROWS);
        else
            want = ft->header_rows + FYTIM_STATUS_ROWS + wb_rows_total(ft);
        if(!ft->page_set)
            want += wb_footer_rows(ft);
        /* Growth is immediate; a shrink is allowed only up to the rows
         * COMMITTED in this same pump, so shrink and scroll cancel and the
         * bubble never moves -- all motion is text scrolling. An
         * unmatched shrink (a heal retracting rows: no commit to cancel
         * against) is HELD until later commits cover it; the stream-end
         * settle takes whatever remains in one atomic hop. styled_rows()
         * counting only visible rows is part of the same invariant. */
        if(ft->tail_streaming && want < ft->band_rows){
            int floor_rows = ft->band_rows - ft->pending_commit_rows;
            if(want < floor_rows) want = floor_rows;
        }
        ft->pending_commit_rows = 0;
        /* The alternate screen is as tall as the terminal. */
        if(ft->screen == FYTIM_SCREEN_ALT) want = ft->term_h;
        if(want > ft->term_h) want = ft->term_h;
        /* a WIDTH change must resize the frame too, not only a row change */
        if(want != ft->band_rows || ft->term_w != ft->band_w){
            if(timui_ui_resize(ft->ui, ft->term_w, want) == TIMUI_OK){
                ft->band_rows = want;
                ft->band_w = ft->term_w;
                /* Resize replaces both retained frame buffers. Invalidate
                 * the replacement, not the buffer that was just discarded:
                 * the terminal may have rewrapped any cell, blanks included. */
                timui_full_redraw(ft->ui);
            }
        }
    }

    /* A chord that nobody continued ends, though no key said so. */
    if(ft->chord_n && chord_expired_(ft)) chord_clear_(ft, true);
    ft->focus_hold = false;
    ft->held.len = 0;
    ft->held_lost = false;
    ft->pump_again = false;
    tr = timui_begin_result(ft->ui, &f);
    if(tr == TIMUI_ERR_EOF || tr == TIMUI_ERR_CLOSED){
        ft->closed = true;
        return FYTIM_ERR_CLOSED;
    }
    if(tr != TIMUI_OK) return FYTIM_ERR_IO;
    /* The frame is decoded: give the input held after a focus key back,
     * for the next frame to read after the host has moved the keys. */
    if(ft->held.len &&
       timui_input_push(ft->ui, ft->held.buf, ft->held.len) != TIMUI_OK)
        ft->held_lost = true;
    /* Held input is read by the next frame, which the host runs at once. */
    if(ft->held.len && !ft->held_lost) ft->pump_again = true;
    if(ft->held_lost)
        ev_push(ft, FYTIM_EVENT_KEYS_LOST, NULL, 0, 0, 0);
    /* Scheme reports ride the frame events with focus reports; the other
     * kinds are not read here and are dropped with the frame. */
    {
        TimuiEvent te;
        while(timui_poll_event(ft->ui, &te)){
            struct fytim_event *qe;
            if(te.kind != TIMUI_EVENT_SCHEME) continue;
            ev_push(ft, FYTIM_EVENT_SCHEME, NULL, 0, 0, 0);
            qe = &ft->evq[(ft->ev_head + ft->ev_n - 1) % FYTIM_EVQ_CAP];
            qe->light = te.as.scheme.light != 0;
        }
    }
    /* A glyph measured narrower than it was drawn moves every cell after
     * each of its places: draw the screen again, and tell the host. */
    if(timui_glyph_changed()){
        timui_full_redraw(ft->ui);
        ev_push(ft, FYTIM_EVENT_GLYPH_WIDTH, NULL, 0, 0, 0);
    }

    /* free the previous pop's text now that a pump invalidates it */
    free(ft->ev_last);
    ft->ev_last = NULL;

    /*
     * A surface holding the keys takes every one of them, Escape and ^C
     * included: they belong to the program it stands for. The host keeps a
     * key of its own and finds it in the bytes it is given.
     */
    if(ft->keys){
        pump_mouse(ft, f);
        surface_keys_collect(ft, f);
        draw_screen(ft, f, &submitted);
        timui_end(f);
        /* The host applies FYTIM_EVENT_RESIZE after this pump. The frame just
         * drawn still used its old surfaces, and can itself have wrapped on
         * the new physical width. Force the host-updated next frame too. */
        if(resized) timui_full_redraw(ft->ui);
        return FYTIM_OK;
    }

    /* A layer takes the mouse before what it covers. */
    if(!complete_mouse(ft, f))
        pump_mouse(ft, f);

    draw_screen(ft, f, &submitted);

    /* The editor has the text typed before the Tab; the next frame draws
     * what the completion made of it. */
    if(ft->comp_tab){
        ft->comp_tab = false;
        complete_tab(ft);
        ft->pump_again = true;
    }

    if(submitted){
        char *text = strdup(ft->input);
        if(text)
            ev_push(ft, FYTIM_EVENT_LINE, text, strlen(text), 0, 0);
        input_load(ft, NULL);
        free(ft->draft);
        ft->draft = NULL;
    }

    timui_end(f);
    if(resized) timui_full_redraw(ft->ui);
    return FYTIM_OK;
}
