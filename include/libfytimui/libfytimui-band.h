/*
 * libfytimui-band.h - the inline coding-agent surface.
 *
 * The library manages a small band at the bottom of the NORMAL screen (no
 * alt screen). Top to bottom:
 *
 *     [ transcript  ]   native scrollback: committed, stable lines
 *     [ tail        ]   the transcript's LIVE tail: the agent's own
 *                       streaming output, updated immediately
 *     [ work-band#1 ]   live progressive regions, oldest first; each is
 *     [ work-band#N ]   independent and retires into the transcript
 *     [ status-band ]   header, separators, prompt, status rows
 *
 * Finished lines are committed above the band into the terminal's native
 * scrollback, so scrolling, mouse selection, copy and search stay with the
 * terminal. The host publishes content and drains events; layout,
 * repainting, cursor, line editing, history navigation and completion
 * cycling are owned by the library.
 *
 * The prompt is a full readline-style editor: in-place cursor, mid-string
 * insertion, Left/Right/Home/End, Ctrl-A/E/B/F/D/K/U/W, Alt-b/f/d,
 * multiline via Shift+Enter (kitty keyboard protocol; degrades to submit),
 * history over Up/Ctrl-P and Down/Ctrl-N with the live draft preserved, and
 * Tab completion driven by the host callback below. ^L repaints the band.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIBFYTIMUI_BAND_H
#define LIBFYTIMUI_BAND_H

#include <libfytimui/libfytimui-util.h>

#include <stddef.h>

struct fytim;

/* ---- transcript --------------------------------------------------------- *
 * Commit finished lines into native scrollback. The bytes may carry SGR,
 * OSC-8 links, and libfymd4c's bare erase-to-EOL reverse-card fill. Cursor
 * movement, parameterized erase, and screen-mode sequences are rejected with
 * FYTIM_ERR_INVALID and nothing is committed. Lines must already be
 * hard-wrapped to the terminal width.
 * Embedded '\n' separates lines. Commits are batched and flushed by the
 * next fytim_pump as one update with the band repaint. */
enum fytim_result fytim_commit(struct fytim *ft, const char *buf, size_t len) FYTIM_EXPORT;

/*
 * Clear the screen and put the band back at the top of it. What the terminal
 * holds in its scrollback stays there. A host calls this when it is about to
 * commit the rows the screen was showing again, made at a new width: rows
 * committed earlier keep the width they were made at, and only the host has
 * the source to make them again.
 */
enum fytim_result fytim_clear_screen(struct fytim *ft) FYTIM_EXPORT;

/*
 * Draw the next frame in full. A frame normally writes only the cells that
 * differ from what the library last drew, which is right while the terminal
 * shows that. A host calls this when it does not: a recording that starts in
 * the middle of a session, or a program that drew over the screen and
 * returned. Every cell, blanks included, is written again.
 */
enum fytim_result fytim_redraw(struct fytim *ft) FYTIM_EXPORT;

/* The transcript's live tail: the agent's standard output while it is
 * still being produced. It flows straight into the transcript -- frozen
 * lines go through fytim_commit as they stabilize and the tail is replaced
 * wholesale (a progressive markdown renderer's active region maps directly
 * onto it). Drawn under the scrollback and above every work-band, with no
 * chrome of its own; content-sized (the host caps it at the renderer).
 * Same rendered-text contract as fytim_commit; NULL or empty clears.
 *
 * The stream-in-progress signal is EXPLICIT: any tail update (set or
 * apply) marks a stream in flight, and only fytim_tail_set(NULL) ends it
 * -- a freeze can empty the tail at a block boundary mid-stream. Deferred
 * work-band commits hold until the stream ends, so a host that streams
 * MUST clear the tail when the reply completes. */
enum fytim_result fytim_tail_set(struct fytim *ft, const char *buf, size_t len) FYTIM_EXPORT;

/* Apply one progressive-renderer update to the tail (the exact shape of
 * libfymd4c's fymd_render_push): drop the cursor-row residue plus
 * `backtrack` full rows from the end of the tail, append `content`
 * ('\n'-separated rows, possibly ending in a zero-width SGR carry-over),
 * then commit the first `freeze` rows of the result into the transcript.
 * The equivalent of replaying CUU(backtrack) + "\r" + erase-down +
 * content on a terminal, with the frozen prefix routed to scrollback.
 * Same rendered-text contract; on rejection the tail is unchanged. */
enum fytim_result fytim_tail_apply(struct fytim *ft, size_t backtrack,
                                   const char *content, size_t len,
                                   size_t freeze) FYTIM_EXPORT;

/* ---- work-bands --------------------------------------------------------- *
 * A work-band is a live progressive region above the status-band: the
 * streaming render of a tool, an agent turn, anything still in flight.
 * Bands stack in creation order, oldest nearest the transcript, but their
 * position is not a promise about the transcript: tasks finish in arbitrary
 * order, and whichever band commits first lands in the transcript first,
 * even while an older band streams on above it. Each band is independent:
 * its content is replaced wholesale while streaming, and when the work is
 * done the band is committed -- its content moves into the transcript's
 * native scrollback and the band retires.
 *
 * A band shows the LAST rows of its content, up to its max_rows cap
 * (host-settable, a small default otherwise). When the terminal is too
 * short for every band, the oldest bands lose rows first; the status-band
 * chrome then degrades as before, prompt last. */
struct fytim_workband;

/* Append a new band below any existing ones. NULL on failure. The handle
 * stays valid until fytim_workband_commit/destroy or fytim_destroy. */
struct fytim_workband *fytim_workband_create(struct fytim *ft) FYTIM_EXPORT;

/* Replace the band's live content. Same rendered-text contract as
 * fytim_commit; on rejection the previous content is retained. Embedded '\n'
 * separates rows; NULL or empty clears (the band keeps one blank row). */
enum fytim_result fytim_workband_set(struct fytim_workband *wb,
                                     const char *buf, size_t len) FYTIM_EXPORT;

/* Cap the rows of content the band may occupy (>= 1). */
enum fytim_result fytim_workband_set_max_rows(struct fytim_workband *wb,
                                              int rows) FYTIM_EXPORT;

/* Optional chrome framing the band's content; plain text draws dim, which is
 * right for a rule or a caption. Text that carries SGR styling of its own
 * (rendered markdown, under the same contract as fytim_workband_set) was
 * styled by whoever set it and is drawn on a plain base, so it keeps the
 * emphasis it was given. A slot draws one row for each of its lines, and a
 * region too short for the whole of it sheds its last row first. An empty
 * string draws a full-width separator rule; NULL removes the slot. These
 * frame the LIVE band only -- they are not committed. */
enum fytim_result fytim_workband_set_top(struct fytim_workband *wb,
                                         const char *text) FYTIM_EXPORT;
enum fytim_result fytim_workband_set_bottom(struct fytim_workband *wb,
                                            const char *text) FYTIM_EXPORT;

/* What the band commits can differ from what it shows live: an optional
 * commit payload replaces the live content in fytim_workband_commit --
 * e.g. the tool's output re-rendered as a fenced markdown block while the
 * band showed a live progressive view. Same rendered-text contract as
 * fytim_workband_set; on rejection the previous payload is retained.
 * NULL (or empty) clears it, falling back to committing the live content. */
enum fytim_result fytim_workband_set_commit(struct fytim_workband *wb,
                                            const char *buf, size_t len) FYTIM_EXPORT;

/* The columns the band was given at the last frame. A band of its own has
 * the width of the terminal; a tile of a work pane has a share of it, and a
 * host that hard-wraps its rows has to render them to this instead. 0 before
 * the first frame, and for a tile the grid could not place. */
enum fytim_result fytim_workband_granted_cols(const struct fytim_workband *wb,
                                              int *cols) FYTIM_EXPORT;

/*
 * What a band holds, for a host that draws the band itself. The live content,
 * or NULL for none; *@rows, when @rows is not NULL, receives the rows the band
 * counts for it, which a last row of styling alone is not. The top and the
 * bottom chrome as they were set, or NULL. The texts are the band's and are
 * valid until they are set again.
 */
const char *fytim_workband_content(const struct fytim_workband *wb, int *rows)
    FYTIM_EXPORT;
const char *fytim_workband_top(const struct fytim_workband *wb) FYTIM_EXPORT;
const char *fytim_workband_bottom(const struct fytim_workband *wb) FYTIM_EXPORT;
/* The cap on the content rows of @wb, or 0 for a NULL band. */
int fytim_workband_max_rows(const struct fytim_workband *wb) FYTIM_EXPORT;

/* Commit the band's content into the transcript (batched like
 * fytim_commit) and retire the band. The handle is invalid after. While
 * the transcript tail is streaming, the commit is DEFERRED so it cannot
 * split the streaming reply: the band's final render stays on screen and
 * flushes into the transcript -- in finish order -- once the stream ends
 * and the tail clears. */
enum fytim_result fytim_workband_commit(struct fytim_workband *wb) FYTIM_EXPORT;

/* Retire the band without committing anything. */
void fytim_workband_destroy(struct fytim_workband *wb) FYTIM_EXPORT;

/* ---- chrome ------------------------------------------------------------- *
 * Header and status text may carry SGR styling escapes (rendered markdown)
 * under the same contract as fytim_commit; disallowed sequences are
 * rejected with FYTIM_ERR_INVALID. Plain text draws in the default chrome
 * style (bold header, dim status). */
enum fytim_result fytim_set_header(struct fytim *ft, const char *text) FYTIM_EXPORT;
/* The rows of the header band, 1 by default. The header text goes on the last
 * row, so the rows above it stand blank between the transcript and the header.
 * rows must be 1 to 4. */
enum fytim_result fytim_set_header_rows(struct fytim *ft, int rows) FYTIM_EXPORT;

/* A clickable part of the right side of the header: @width cells from column
 * @col of its text. @id follows the rules of a page region id. */
struct fytim_header_act {
    const char *id;
    int col;
    int width;
};

/*
 * Draw @text, SGR-only, at the right edge of the header row, with the header
 * text cut short of it. A click on one of @acts, which are copied, is
 * FYTIM_EVENT_ACT with its id, and not a click off the tiles. NULL or an
 * empty text clears it. A page draws its own header: a host that sets a page
 * places this there itself.
 */
enum fytim_result fytim_set_header_right(struct fytim *ft, const char *text,
                                         const struct fytim_header_act *acts,
                                         size_t nacts) FYTIM_EXPORT;
/* The right part of the header, or NULL. Valid until it is set again. */
const char *fytim_header_right(const struct fytim *ft) FYTIM_EXPORT;
/* Status rows under the prompt; row is 0 or 1. */
enum fytim_result fytim_set_status_row(struct fytim *ft, int row, const char *text) FYTIM_EXPORT;
/* The prompt marker drawn ahead of the input ("> " by default). May
 * carry SGR styling (a colored activity dot) under the same contract as
 * fytim_set_header. */
enum fytim_result fytim_set_marker(struct fytim *ft, const char *marker) FYTIM_EXPORT;
/* The edge of the prompt, SGR-capable text drawn at the start of every prompt
 * row while the prompt holds the keys. Its columns stay blank while a surface
 * holds them, so the input does not move. NULL or empty draws none. */
enum fytim_result fytim_set_prompt_edge(struct fytim *ft, const char *edge)
    FYTIM_EXPORT;
/* Override the prompt editor and its two framing rows with an SGR style.
 * `sgr` must contain styling escapes only (no visible text); NULL restores
 * the theme's input style and separator rules. */
enum fytim_result fytim_set_prompt_style(struct fytim *ft,
                                         const char *sgr) FYTIM_EXPORT;
/*
 * The ground the prompt block stands on - the editor row and the two rows
 * that frame it - which is the ground of fytim_surface_set_bg() and follows
 * the same rules: FYTIM_COLOR_REVERSED for the one the terminal draws text
 * in, whatever the user made it, and 0xRRGGBB for one of the host's own. The
 * marker keeps what it says, as a tile's head does.
 *
 * The prompt is where the keys are when no tile holds them, so a host that
 * grounds its focused tile grounds this the same way and the two read alike.
 * FYTIM_COLOR_DEFAULT removes it, leaving the prompt style above.
 */
enum fytim_result fytim_set_prompt_bg(struct fytim *ft,
                                      uint32_t bg) FYTIM_EXPORT;
/*
 * Say whether there is a user at this keyboard. A host that nobody types
 * into - a program driven by another program - asks for no prompt, and the
 * rows the prompt and its empty chrome would take go to the content. The
 * default is a prompt.
 */
enum fytim_result fytim_set_prompt_enabled(struct fytim *ft,
                                           bool enabled) FYTIM_EXPORT;

enum fytim_chrome_style {
    FYTIM_CHROME_HEADER = 0,
    FYTIM_CHROME_STATUS,
    FYTIM_CHROME_WORKBAND,
    FYTIM_CHROME_MARKER,
    FYTIM_CHROME_CONTROL,    /* the marks, arrows and thumb of a tile */
    FYTIM_CHROME_POPUP,      /* the frame and the text of a popup */
    FYTIM_CHROME_POPUP_SELECTED,   /* the selected row of a popup */
    FYTIM_CHROME_POPUP_BORDER,     /* the frame of a popup */
    FYTIM_CHROME_POPUP_MATCH,      /* what a candidate shares with the line */
    FYTIM_CHROME_STYLE_COUNT
};
/* Override a chrome slot's base style with an SGR-only string. NULL restores
 * the built-in fallback (bold header/marker/control, dim status/workband). A
 * control stands on the chrome of its tile without its dim. */
enum fytim_result fytim_set_chrome_style(struct fytim *ft,
        enum fytim_chrome_style slot, const char *sgr) FYTIM_EXPORT;

/* ---- input -------------------------------------------------------------- */

/* Replace the edit buffer (programmatic recall; user editing is library-
 * owned). NULL clears. */
enum fytim_result fytim_set_input(struct fytim *ft, const char *text) FYTIM_EXPORT;
/* The current edit buffer; valid until the next fytim_pump. */
const char *fytim_input(const struct fytim *ft) FYTIM_EXPORT;
/*
 * Put @text into the input line at the cursor, after which the cursor follows
 * it, as a paste does. The host uses it for what arrives later, such as the
 * placeholder of an image that a terminal answered for. FYTIM_ERR_INVALID for
 * no text, FYTIM_ERR_NOMEM when the line has no room for all of it, and the
 * line is then as it was.
 */
enum fytim_result fytim_input_insert(struct fytim *ft, const char *text) FYTIM_EXPORT;

/*
 * Keys are bound in modes. A mode is a named table of keys and actions, and
 * a key that the table does not bind is looked up in the parent of the mode.
 * A key is named "Up", "Down", "Left", "Right", "Home", "End", "PageUp",
 * "PageDown", "Enter", "Escape", "Tab", "Backspace", "Delete", "Insert",
 * "F1" to "F12", "Space", or one printable character, each with any of the
 * prefixes "Ctrl-", "Alt-" and "Shift-". Ctrl-I, Ctrl-M and Ctrl-[ are Tab,
 * Enter and Escape: a terminal sends them as the same code.
 *
 * A binding is one key or a chord of up to FYTIM_CHORD_MAX keys named in
 * order and apart by blanks, such as "Ctrl-x Ctrl-e". "Escape Escape" is a
 * double tap: it is a chord of one key twice. The keys of a chord are taken
 * and the host is told by FYTIM_EVENT_CHORD, with the keys so far. A key that
 * the chord does not continue, or no key within the time that
 * fytim_set_chord_timeout() sets, ends the chord, and the keys it took are
 * dropped. A key that is a binding and also begins a longer one runs its
 * action at once and keeps the chord open, so a single press has no delay and
 * a second press inside the time runs the action of the chord too. A mode
 * that binds a sequence hides the same sequence of its parents, with the
 * chords that begin with it. The mode "surface" binds single keys only.
 *
 * An action is a built-in action of the library, whose name starts with
 * "fytim." (fytim_action_name() lists them), or a name of the host. The host
 * action of a key is reported as FYTIM_EVENT_KEY, and neither the editor nor
 * the other keys of the library see the key. An empty action unbinds the key
 * in this mode, and so hides the binding of a parent.
 *
 * The library has three modes, with the keys it had before they were data:
 *   "prompt"      the mode that is selected at the start;
 *   "completion"  selected while the popup is open, with "prompt" as parent;
 *   "surface"     selected while a surface holds the keys, which then gets
 *                 every key but the ones this mode binds.
 * A host makes other modes by binding keys in a new name, and selects one
 * with fytim_set_mode(). The "prompt" mode keeps an action that leaves the
 * program (fytim.interrupt, fytim.interrupt.tty or fytim.quit).
 */
#define FYTIM_KEY_NAME_MAX      31
#define FYTIM_CHORD_MAX         4
#define FYTIM_BINDING_NAME_MAX  127
#define FYTIM_CHORD_TIMEOUT_MS  1000
#define FYTIM_ACTION_NAME_MAX   47
#define FYTIM_MODE_NAME_MAX     31
#define FYTIM_MODES_MAX         16
#define FYTIM_MODE_KEYS_MAX     64

struct fytim_keymap_entry {
    const char *key;
    const char *action;      /* "" or NULL unbinds the key */
};

/* Whether @name is a key name or a chord that a mode can bind. */
enum fytim_result fytim_key_valid(const char *name) FYTIM_EXPORT;
/* The name of the built-in action at @index, or NULL past the last. */
const char *fytim_action_name(size_t index) FYTIM_EXPORT;
/*
 * Bind @count keys in @mode, which a first call makes. A key that is bound
 * already gets the new action. A name that is not a key, an action that is
 * not known, the same key twice, a table that outgrows FYTIM_MODE_KEYS_MAX,
 * or a "prompt" mode with no way out rejects the whole call and keeps the
 * mode as it was.
 */
enum fytim_result fytim_mode_bind(struct fytim *ft, const char *mode,
                                  const struct fytim_keymap_entry *entries,
                                  size_t count) FYTIM_EXPORT;
/*
 * Empty @mode, or give a built-in mode its keys and parent again when
 * @defaults is not 0. The "prompt" mode cannot be empty.
 */
enum fytim_result fytim_mode_reset(struct fytim *ft, const char *mode,
                                   int defaults) FYTIM_EXPORT;
/* Make @parent the mode that @mode inherits from; NULL for none. */
enum fytim_result fytim_mode_set_parent(struct fytim *ft, const char *mode,
                                        const char *parent) FYTIM_EXPORT;
/* Select the mode of the prompt; NULL selects "prompt". */
enum fytim_result fytim_set_mode(struct fytim *ft, const char *mode) FYTIM_EXPORT;
const char *fytim_mode(const struct fytim *ft) FYTIM_EXPORT;

/*
 * Whether the terminal can send @name, by the capabilities now known. A
 * terminal without the kitty keyboard protocol sends Ctrl-I as Tab, no
 * Ctrl-Tab, and no Shift with Enter. A host that finds a key missing binds
 * another one to the action.
 */
bool fytim_key_available(const struct fytim *ft, const char *name) FYTIM_EXPORT;

/* The time a chord waits for its next key, in ms; 0 waits for ever. */
enum fytim_result fytim_set_chord_timeout(struct fytim *ft,
                                          unsigned ms) FYTIM_EXPORT;
/* The keys of the chord that has begun, as bound, or "". */
const char *fytim_chord_pending(const struct fytim *ft) FYTIM_EXPORT;
/*
 * The ms before the chord ends, or -1 for none. fytim_poll_timeout_ms()
 * counts it, so a host that polls with that timeout pumps then, and the chord
 * ends in that pump.
 */
int fytim_chord_remaining_ms(const struct fytim *ft) FYTIM_EXPORT;
/* The clock of the chord timeout, in ms; NULL for the monotonic clock. A test
 * gives a clock it moves itself. */
typedef uint64_t (*fytim_clock_fn)(void *user);
enum fytim_result fytim_set_clock(struct fytim *ft, fytim_clock_fn fn,
                                  void *user) FYTIM_EXPORT;

/* ---- external editor ---------------------------------------------------- *
 * ^G emits FYTIM_EVENT_EDIT. The host then releases the terminal with
 * fytim_suspend (band erased, raw mode left), runs its editor over the
 * input text, takes the terminal back with fytim_resume (raw mode and a
 * full repaint), and loads the result with fytim_set_input. Pumps between
 * suspend and resume are inert and return FYTIM_OK. */
enum fytim_result fytim_suspend(struct fytim *ft) FYTIM_EXPORT;
enum fytim_result fytim_resume(struct fytim *ft) FYTIM_EXPORT;

/* ---- history ------------------------------------------------------------ *
 * The host records submitted lines it wants recallable (typically from its
 * FYTIM_EVENT_LINE handler); the library owns navigation: Up/Ctrl-P walk
 * older entries, Down/Ctrl-N walk back to the live draft, which is
 * preserved while browsing. Consecutive duplicates collapse; the oldest
 * entry is dropped when max_len is reached. */
enum fytim_result fytim_history_add(struct fytim *ft, const char *line) FYTIM_EXPORT;
enum fytim_result fytim_history_set_max_len(struct fytim *ft, int max_len) FYTIM_EXPORT;

/* ---- completion --------------------------------------------------------- *
 * On Tab the library calls the host back with the current input, and the
 * host adds candidates: each is the whole line that taking it gives. A single
 * candidate completes outright. Several first extend the line to their
 * longest common prefix, and then open a popup of them above the prompt.
 *
 * The popup is a layer: it is drawn over the screen and takes no rows, so
 * nothing under it moves. It shows at most fytim_set_completion_rows() rows,
 * each with its label and a one-line description; the start of a label that
 * repeats the word typed so far is drawn in FYTIM_CHROME_POPUP_MATCH. Down
 * and Tab select the next, wrapping at the end, Up and Shift-Tab the
 * previous, and PageDown and PageUp move a page. With one row, Tab takes it.
 * Enter puts the selection into the line without submitting it, and Enter on
 * a selection that changes nothing but trailing blanks submits the line.
 * Escape closes the popup. With the mouse grabbed, the wheel over the popup
 * moves the selection, a click on a row takes it, and a click elsewhere
 * closes it. Typing edits the line, and the library asks the host again for
 * the edited line; the popup closes when nothing but the line matches. */
struct fytim_completions;   /* valid only during the callback */

typedef void (*fytim_complete_fn)(void *user, const char *text,
                                  struct fytim_completions *c);

enum fytim_result fytim_set_complete_fn(struct fytim *ft,
                                        fytim_complete_fn fn, void *user) FYTIM_EXPORT;
/* A candidate that the popup shows as itself, with no description. */
enum fytim_result fytim_completion_add(struct fytim_completions *c,
                                       const char *candidate) FYTIM_EXPORT;
/* A candidate that the popup shows as @label, NULL for the candidate, with
 * @description, NULL for none, beside it. Both are plain text of one row. */
enum fytim_result fytim_completion_add_item(struct fytim_completions *c,
                                            const char *candidate,
                                            const char *label,
                                            const char *description) FYTIM_EXPORT;
/* The byte offset in the text where the completed word starts: the popup
 * stands with its labels at that column. Without it, the word starts after
 * the last blank. */
enum fytim_result fytim_completion_set_anchor(struct fytim_completions *c,
                                              size_t offset) FYTIM_EXPORT;
/* Ask the host again for the line as it stands, because it has candidates
 * that it did not have when it was asked last. Call it from the host's own
 * code, outside the callback, when an answer arrives that the callback could
 * not give at once. A popup that is open asks again and closes when nothing
 * is left. A Tab or an automatic popup that found nothing for this line is
 * served now, as it would have been then. A line that changed since, and a
 * popup that Escape closed, ask nothing. */
enum fytim_result fytim_completion_refresh(struct fytim *ft) FYTIM_EXPORT;
/* Rows of candidates the popup shows at most; it scrolls through the rest.
 * The default is FYTIM_COMPLETION_ROWS. */
#define FYTIM_COMPLETION_ROWS 8
enum fytim_result fytim_set_completion_rows(struct fytim *ft, int rows) FYTIM_EXPORT;
/* The mark drawn in the column before the label of the selected row, an
 * SGR-styled string of one column; NULL or "" draws none. */
enum fytim_result fytim_set_completion_mark(struct fytim *ft,
                                            const char *mark) FYTIM_EXPORT;
/* Open the popup as the line is typed, without a Tab: each edit of the line
 * asks the host, and any candidate opens the popup. A candidate is then
 * never taken or extended outright. Escape closes the popup until the line
 * changes again. A line loaded from the history or by the host does not ask. */
enum fytim_result fytim_set_completion_auto(struct fytim *ft,
                                            bool on) FYTIM_EXPORT;

#endif /* LIBFYTIMUI_BAND_H */
