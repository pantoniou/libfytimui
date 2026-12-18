# Vendored core deltas

`core/` is a vendored copy of the `timui.h` repo, and we still re-vendor from
it periodically. Core changes land **here** first; this file is what survives
a sync, so every local change must be listed. Upstreaming is optional and
shrinks the reconcile, but does not gate landing anything.

## Upstreamed

Already in `timui.h`, so a re-vendor carries them for free.

| Upstream commit | Change | Why it cannot be a wrapper |
|---|---|---|
| `6bf01f2` | `TIMUI_FLAG_EXTERNAL_POLL` + `timui_poll_fd`/`timui_poll_timeout_ms` | `timui_begin` performs a blocking wait internally (16ms tty poll, or a nanosleep throttle on a non-tty fd). No layer above it can un-block that. |
| `ecb759c` | Named test table; `--list` and single-case invocation | CTest must register each case individually; only the linked binary knows which cases are compiled in. |

## Local only

Not upstream. **A re-vendor overwrites these — reapply them.**

| Change | Detail |
|---|---|
| `timui_core.c`: discard `write` into an `ssize_t` | `(void)write(...)` does not satisfy gcc's `warn_unused_result`. Two sites: the debug logger and `timui_signal_write_`. |
| `timui_core.c`: one-per-line `if` guards in `timui_pad` | Four `if`s on one line tripped `-Wmisleading-indentation`. No behaviour change. |
| `CMakeLists.txt`: `-Wno-unused-function` on `fytimui-core` | Not a core edit, but paired with one. `stb_image.h` declares STBIDEF entry points it never defines; the diagnostic fires at end-of-TU, so the existing pragma push/pop around the `#include` in `timui_images.c` cannot reach it. |
| `TIMUI_FLAG_MOUSE_DRAG` (`timui.h`, `timui_term.c`) | Adds `?1002` button-event tracking so motion is reported while a button is held. Plain `TIMUI_FLAG_MOUSE` emits `?1000` only, which reports press/release but never motion, so a drag cannot be followed and in-app selection is impossible. |
| `timui_transport()` (`timui.h`, `timui_core.c`) | Exposes the transport a `Timui` already owns. `timui_clipboard_set` (OSC 52) takes a `TimuiTransport *` and there was no way to obtain one from a `Timui *`, so clipboard copy was unreachable. |
| `timui_mouse_click_count()` (`timui.h`, `timui_core.c`, `timui_int.h`) | The presses of the first button on the clicked cell that one frame read. `timui_mouse_clicked` is one edge a frame, so two presses that arrive together would be one click, and a double click would be lost. |
| `timui_mouse_state()` (`timui.h`, `timui_core.c`) | Exposes pointer cell + held-button state. `timui_mouse_clicked` reports only the press edge, and `timui_begin` drains every mouse event into its aggregators so `timui_poll_event` sees none — leaving no way to follow a drag. |
| `timui_textarea.c`: scroll back on viewport growth | `regression/textarea-scroll-on-grow`: `scroll_y` chased the cursor down but never returned when the rect grew, hiding the first lines forever. Test in `tests/test_local_core.c`. Worth upstreaming. |
| `timui_textarea.c`: fill the widget rect | The text area painted only glyph cells; empty cells kept the screen background, so the input never read as a box. Now fills the rect in the widget style first, like `input_field`. Test in `tests/test_local_core.c`. Worth upstreaming. |
| readline chords in the text area (`timui.h`, `timui_core.c`, `timui_textarea.c`) | Adds `TIMUI_KEYIN_WORD_LEFT/WORD_RIGHT/KILL_WORD_FWD/TRANSPOSE` (Alt-b/f, Alt-d, Ctrl-T; Alt chords were unmapped in `timui_begin`) and gives the text area the kill ops (Ctrl-K/U/W) it lacked -- they existed only in `input_field`. Ctrl-K at end of line joins lines. Tests in `tests/test_local_core.c`. Worth upstreaming. |
| `timui_slot_style()` (`timui.h`, `timui_core.c`) | Exposes the slot style from the theme the ui resolved at open, so application chrome can match widget styling without re-deriving the theme from the config. Test in `tests/test_local_core.c`. |
| `timui_key_codepoint()` (`timui.h`, `timui_core.c`) | Reports the frame's key-event codepoint. Control chords the key table cannot name arrive as `KEY_UNKNOWN + MOD_CTRL` with the letter only in the codepoint, which never reached the application -- Ctrl-L refresh was undetectable. Test in `tests/test_local_core.c`. |
| `TIMUI_FLAG_INLINE` + `cfg.inline_rows` + `timui_inline_paint/commit/commit_emit` (`timui.h`, `timui_core.c`, `timui_render.c`, `timui_term.c`) | Inline band mode: manage N rows at the cursor anchor on the normal screen instead of the alt screen; finished lines scroll into native scrollback via commit, so scrolling/selection/copy stay with the terminal. Cursor-anchor contract documented in `timui.h`. Commits queue and flush inside the next `timui_end` (erase + lines + repaint, one sync bracket); an unchanged band emits nothing; the style is closed before every row break (BCE terminals fill scroll-revealed lines with the current background), and a content-only change (a keystroke) takes `timui_inline_paint_diff`, which rewrites only the changed cell span of each touched row in place (relative moves, no EL) without erasing the band; the parked cursor is hidden across a repaint. The hardware cursor of a focused input is parked at its cell with relative moves and un-parked back to the anchor before any later band output (including the exit erase). Note: adds a field to `TimuiConfig` and `TIMUI_CONFIG_INIT` — a re-vendor must re-add both. Tests in `tests/test_inline.c`. |

| Overwrite-in-place inline painting + trust protocol (`timui_render.c`, `timui_core.c`, `timui_int.h`: `inline_trusted`, `inline_prev_rows`) | `timui_inline_paint` and `timui_inline_commit_emit` overwrite rows in place (EL per row, style closed) instead of erase-down + repaint, which flashed on every streaming commit. `timui_end` erases down once when the screen is untrusted (first paint, `timui_full_redraw`, resume). A shrink COMPACTS the band upward with a targeted erase after the repaint, sharing one synchronized frame so the chrome moves in a single atomic hop; mid-stream shrinks never occur because the library holds the frame height while the transcript streams. Tests in `tests/test_inline.c` (`test_inline_trust_protocol`, `test_inline_shrink_cleans_below`). |
| `timui_suspend` / `timui_resume` + `ui->suspended` (`timui.h`, `timui_core.c`, `timui_int.h`) | Release the terminal to a child process (external editor) and take it back: suspend closes the style, erases the band, un-parks the cursor and restores termios + input-fd flags; frames in between neither read input (the fd may be blocking again) nor write output; resume re-enters raw + screen modes and forces a full redraw. Tests in `tests/test_inline.c` (`test_inline_suspend_resume`). |

| `TIMUI_COLOR_ANSI` indexed colours (`timui.h`, `timui_render.c`: `emit_indexed`) | `TIMUI_COLOR_ANSI \| n` in a style colour selects palette entry n: 0..15 emit the classic 30-37/90-97 (40-47/100-107) codes and 16..255 emit `38;5;n`, so the terminal's own theme palette applies instead of a hard-coded RGB approximation. Used by the SGR run-to-cell conversion for indexed input colours. Test `fytim.vt.regression_indexed_colors_mapped`. |
| Buffered fd transport, one flush per frame (`timui_int.h`: `TimuiFdCtx.obuf`, `timui_core.c`: `fd_write`/`fd_flush`) | A frame emitted as dozens of small `write()`s renders partially on terminals without DEC 2026 (VTE): the chrome visibly shifts between the commit scroll and the repaint. Output is buffered (32 KiB, flush-then-spill for oversized writes, order preserved) and flushed once per frame in `timui_end`, plus at open/suspend/resume/close so nothing lingers. Note `timui_write_all_` returns bytes written, not 0. Test `fytim.band.large_commit_spills_intact` counts exact row occurrences across the boundary. |
| `tests/test_render_stream.c`: format the long reply whole, then cut it to the row, in `test_render_stream_chat_like` | The reply is meant to overrun the 64-byte row; a direct `snprintf` into it trips gcc's `-Wformat-truncation` at `-O0`/`-Os`. The row holds the same 63 bytes as before. |
| OSC 5522 to the host (`timui.h`, `timui_input.c`, `timui_core.c`, `timui_int.h`) | The input parser dropped every OSC string. It now keeps the string in `str_buf` (`TIMUI_INPUT_STRING_MAX`, 16 KiB, for OSC 5522 only; other strings keep the 4096-byte limit) and, at its end, passes the payload after `5522;` as `TIMUI_EVENT_OSC`. `ui_event_cb` hands it to the handler of `timui_set_osc_handler()` at once and does not queue it: a transfer is many strings, and the event queue is for one frame. Adds a field to `TimuiInputParser` and two to `Timui`. Tests: `fytim.clipboard.*`. |
| Paste filter (`timui.h`, `timui_input.c`, `timui_core.c`, `timui_int.h`) | The parser held no paste: it passed each feed's part as a chunk of 256 bytes at most. With `timui_set_paste_filter()` it keeps a bracketed paste (`hold_buf`, `TIMUI_PASTE_HOLD_MAX`, 8 KiB) and passes it as one `TIMUI_EVENT_PASTE` with `whole` set, an empty paste too. `ui_event_cb` gives it to the filter, which may replace it, and queues the result. A longer paste, or one that does not end in `TIMUI_PASTE_HOLD_MS`, goes on as chunks and is not filtered. `text_in`, `pending_in` and `paste_buf` grow to hold a whole paste. Adds fields to `TimuiInputParser` and `Timui`. Tests: `fytim.paste.*`. |

Tests for these live in `tests/test_mouse_drag.c` and `tests/test_inline.c`,
deliberately outside the
upstream test files (which a re-vendor overwrites). They are registered in
`tests/test.h` and `tests/test_main.c`, both of which **are** upstream files —
those two registrations must be reapplied after a sync.

Not a delta, but adjacent: the core samples the terminal size once in
`timui_open` and has no `SIGWINCH` handling. Resize reflow is therefore the
application's job; `fytim_pump` (src/libfytimui.c) runs the
`timui_term_size` → `timui_ui_resize` → `timui_full_redraw` sequence.

## Re-vendoring

```sh
cp -r ../timui.h/src/.            core/src/
cp    ../timui.h/include/timui.h  core/include/
cp -r ../timui.h/tools/vendor/*   core/tools/vendor/
cp -r ../timui.h/tests/.          tests/
cp    ../timui.h/examples/*.h     examples/
```

Then `ctest --test-dir build` — the vendored core tests are carried over
precisely so a sync is validated here.

## `TIMUI_TERMIOS_INTR_SIGNAL` / `TIMUI_FLAG_INTR_SIGNAL`

**Files:** `core/include/timui.h`, `core/src/timui_term.c`,
`core/src/timui_core.c`

`timui_termios_enter()` cleared `ISIG` unconditionally, so `^C` was always
delivered as a byte. A host that drives its own loop then has no way to be
interrupted when that loop is wedged — reading the `^C` requires the very loop
that is stuck, which is exactly the failure the key exists for.

Added `timui_termios_enter_flags()` with `TIMUI_TERMIOS_INTR_SIGNAL`, which
keeps `ISIG` set and disables `VQUIT`/`VSUSP` so precisely one key becomes a
signal and `^\` / `^Z` stay application keys. `timui_termios_enter()` is now a
wrapper passing zero, so existing callers and the ABI are unchanged. The core
selects it from the new `TIMUI_FLAG_INTR_SIGNAL` config flag at both
`timui_termios_enter` call sites (open, and the resume path).

Covered by `timui.core.test_termios_intr_signal`. Worth upstreaming: the
wedged-loop problem is general to any host-driven poll loop.

## `fd_read()` polls before reading

**File:** `core/src/timui_core.c`

`fd_read()` read the input fd directly, relying on the `O_NONBLOCK` that
`timui_open()` sets once. That flag lives on the *open file description*, which
`fork()` shares — so a child, or any grandchild it execs, that clears it on an
inherited terminal makes the parent's read block. The no-wait guarantee of
`TIMUI_FLAG_EXTERNAL_POLL` was therefore defeasible by an unrelated process.

Observed in fyai: a forked tool child's descendants cleared it on the shared
tty, and the host then blocked inside `read(0, …)` in a repaint reached from a
timer callback — the loop wedged with no way left to interrupt it.

`fd_read()` now does a zero-timeout `poll()` first and returns "nothing
pending" unless the fd is actually readable. One extra syscall per read, and
the guarantee stops depending on the rest of the process tree.

Covered by `timui.core.test_external_poll_survives_blocking_fd`, which clears
`O_NONBLOCK` and runs the frame under `alarm()` in a child, so a regression
fails instead of hanging. Worth upstreaming: any host embedding timui in its
own loop is exposed.

## A combining mark stays on the cell it modifies

**Files:** `core/include/timui.h`, `core/src/timui_render.c`

`timui_draw_text_linked()` decoded each code point and drew it only when
`timui_utf8_width()` reported a width above zero. A combining mark has no width
of its own, so every mark was dropped: text that arrives decomposed - `e` plus
U+0301 rather than `é` - lost its accent, silently, on every path that draws
text.

A grapheme is one cell, thus a mark belongs to the base character and not to a
cell of its own. `TimuiCell` now carries `combining[TIMUI_CELL_COMBINING_MAX]`,
a zero-width code point is attached to the glyph before it, the frame diff
compares the marks, and each of the three emit paths writes them after the base
character.

Observed with `fytim.surface.vt.combining_stays_one_cell`, which reads the
grid back out of libvterm: the mark was missing from the cell before the fix.
Worth upstreaming: the defect is in the general text path, not in anything this
library added.

## A frame keeps its input in the order it arrived

**Files:** `core/include/timui.h`, `core/src/timui_int.h`, `core/src/timui_core.c`

`timui_begin` drained the frame's events into aggregates: one `key_pressed`
field, which keeps the LAST key of the frame, and a text buffer collected apart
from it. That answers "was this key pressed", which is what a widget asks, and
it cannot answer "what was typed, in order". Two consequences, both visible to
a host that forwards input somewhere else:

- a chord and the key after it arrive as two facts with no order, so a host
  that reserves a key for itself and reads the key after it gets them the wrong
  way round - `^\ q` typed in one burst sent `q` to the program and kept the
  `^\`; and
- two presses of one key inside a frame became one.

`TimuiInputRecord input_log[256]` now records each key and typed character as
the drain sees it, pasted text included, and
`timui_input_log_count()` / `timui_input_log_at()` read it back. The aggregates
are untouched, so no widget behaviour changes. The log is bounded; input past
the bound is dropped rather than reordered.

Covered by `fytim.surface.keys.keys_keep_their_order` and
`fytim.surface.keys.repeated_keys_all_arrive`, which type into a surface
through the public interface. Worth upstreaming: any host embedding timui and
forwarding input - a terminal pane, a remote session - has the same need.

## Returned input is decoded by the next owner

**Files:** `core/include/timui.h`, `core/src/timui_int.h`, `core/src/timui_core.c`

A host-reserved key can change the owner of bytes later in the same terminal
read. `timui_input_push()` queues that suffix ahead of newly read input for the
next frame, so the new owner receives it in order.

## The host takes a key before the frame

**Files:** `core/include/timui.h`, `core/src/timui_int.h`, `core/src/timui_core.c`

A host that binds keys on its prompt must take a key before the text area edits
with it and before the key queries of the frame see it. Nothing above
`timui_begin()` can do that: the frame decodes the input and gives the keys to
the focused widget in the same pass.

`timui_set_key_filter()` installs a filter that sees each key and each typed
character before a widget, a key query or the input log does. A key for which
the filter returns nonzero is taken, and nothing of the frame sees it. A paste
does not pass through the filter. libfytimui installs it for
the keymap of its modes (`fytim_mode_bind()`), and passes every key while a
surface holds the keys, but for the keys of the `surface` mode.

Covered by `fytim.band.bound_keys_leave_the_prompt`,
`fytim.band.key_bindings_are_checked`, `fytim.band.a_mode_inherits_its_parent`
and `fytim.band.a_surface_with_the_keys_ignores_bindings`. Worth upstreaming: any
host that binds keys beside a text area has the need.

## A click is on the row of the screen the band is on

**Files:** `core/include/timui.h`, `core/src/timui_input.c`,
`core/src/timui_int.h`, `core/src/timui_core.c`

An inline band starts where the terminal put it, but the terminal reports a
click on the rows of the screen and the frame hit-tests the rows of the band.
The two agree only when the band starts at the top of the screen, so a click on
a page that stood under the transcript found nothing, or the wrong region.

The band now keeps the row of the screen its anchor is on. A full paint of a
band that takes clicks (`TIMUI_FLAG_MOUSE`) and does not know that row asks the
terminal for the cursor position, `CSI 6n`, with the cursor on the anchor. The
parser reports `CSI row;col R` as `TIMUI_EVENT_CURSOR_REPORT`, and the frame
takes it only while a question is out, so a key with the same bytes moves
nothing. Committed rows move the anchor down, and the height of the screen
stops it at the bottom. A resume forgets the row, a clear of the screen puts it
at the top, and `timui_inline_locate()` forgets it for a host that saw the
terminal resized. A click is reported on the rows of the band.

Covered by `fytim.page.regression_a_click_below_the_top_finds_its_act`,
`fytim.page.regression_a_commit_moves_the_band_down` and
`fytim.page.regression_a_stray_cursor_report_is_ignored`. Worth upstreaming:
any inline host that takes clicks has the defect.

## A late terminal reply is not input

**Files:** `core/include/timui.h`, `core/src/timui_input.c`

A host asks the terminal what it supports before it opens the UI. A reply
that arrived after the host stopped waiting went to the parser, which turned
it into keys: `ESC ] 11;rgb:… ST` became Alt+`]` and typed text, `CSI ? 1 u`
became a kitty key, and the `$` in `CSI ? 2026;2 $ y` reset the parser, which
then typed the `y`.

The parser now drops these replies. A CSI sequence with a private marker or
an intermediate byte is a reply and produces no key. Kitty key reports and
SGR mouse reports have neither, so they are not affected. After `ESC ]`,
`ESC P` or `ESC _`, the next byte decides: a digit (OSC), a digit or `>`
(DCS) or `G` (APC) starts a string, which is dropped up to BEL or ST. Any
other byte, or the Escape timeout, makes the pair an Alt key. A string that
does not end is given up after 4096 bytes or 500 ms. An ESC inside a string
that does not start ST ends the string (ECMA-48).

Covered by the `fytim.input.*` tests. Worth upstreaming: every host that
queries the terminal can hit this.

## The host sets the capabilities

**Files:** `core/include/timui.h`, `core/src/timui_core.c`

`timui_open()` guesses the capabilities from `TERM`, `TERM_PROGRAM` and
`COLORTERM`. With `timui_set_caps()`, a host that asked the terminal can
replace that guess on an open ui; it calls `timui_caps_apply_force()`.
libfytimui exposes it as `fytim_set_caps()`.

Covered by `fytim.page.probed_caps_replace_the_guess`.

## A hyperlink URI is stored whole

**Files:** `core/include/timui.h`, `core/src/timui_render.c`

`TimuiHyperlink` held its URI in a 256-byte field and cut a longer one, and a
cut URI names another resource. It now holds a heap string that the buffer
keeps from frame to frame. The renderer points at the open URI and does not
copy it.

Covered by `timui.core.test_hyperlink_set_edges`.

## Link ids are stable across frames

**Files:** `core/include/timui.h`, `core/src/timui_core.c`,
`core/src/timui_int.h`, `core/src/timui_render.c`

A link id was an index into the table of its own frame, so two equal cells
could link to different URIs, and the diff compared URI strings. The
`TimuiLinkTable` of a ui is shared by `curr` and `prev`: one id names one URI
in both. `timui_link_table_sweep()` frees an id after each swap when no cell
of the drawn frame uses it. A buffer without a shared table keeps the old
per-frame ids. The two inline paint paths write OSC 8 links too, and close
an open link at the end of each row.

Covered by `timui.core.test_hyperlink_set_edges` and the
`fytim.surface.*_follows_a_changed_link` tests.

## A clear goes before an OSC 52 copy

**Files:** `core/src/timui_clipboard.c`

kitty joins consecutive OSC 52 writes, so a second copy was added to the
first. `timui_clipboard_set()` writes an OSC 52 with the invalid payload `!`
before the text, which clears the clipboard. A terminal that does not join
writes takes it as an empty selection.

Covered by `fytim.page.copy_needs_the_clipboard` and
`fytim.page.copy_is_written_whole_under_backpressure`.

## CSI Z is Shift-Tab

**Files:** `core/src/timui_input.c`

A terminal sends `CSI Z` for Shift-Tab, and the decoder dropped it. It is now
`TIMUI_KEY_TAB` with `TIMUI_MOD_SHIFT`, so a list that Tab moves down can be
moved up. `test_input_invalid_safe` takes `CSI Y` as the unknown final.

Covered by `fytim.vt.completion_popup_keys`.
| `timui_poll_timeout_ms` returns the next real deadline (`timui_core.c`, `timui_input.c`: `timui_input_timeout_ms`) | The function returned a fixed 16 ms, so a host that polls with it woke and repainted an idle UI 60 times a second. It now returns 0 for input deferred to the next frame, the time left of a pending Escape or terminal string, and -1 when there is nothing to wait for. Tests `test_external_poll_exposes_fd_and_timeout`, `test_external_poll_timeout_follows_pending_escape`. |

## An output tap

**Files:** `core/include/timui.h`, `core/src/timui_core.c`,
`core/src/timui_int.h`

`timui_set_output_tap()` gives a host each run of bytes just before the core
writes it to the terminal, in the order of the writes: the flush of the frame
buffer and the direct write of a run that is larger than the buffer. A host
that records a session needs the bytes that the terminal got. No layer above
the core sees them, because the core owns the descriptor.

Covered by `fytim.resize.output_tap_sees_the_bytes`.
| `TIMUI_EVENT_SCHEME` + `TIMUI_FLAG_SCHEME_EVENTS` (`timui.h`, `timui_input.c`, `timui_term.c`, `timui_core.c`) | Parses `CSI ? 997 ; 1\|2 n` (the reply to `?996 n` and the report of mode 2031) into an event, and enables `?2031` on screen enter, disables it on exit and in the signal-safe restore. The report rides the frame event list with focus reports. Tests `test_scheme_reports` and `fytim.scheme.*`. |

## Every Mn and Me mark has no width and stays with its base

**Files:** `core/src/timui_render.c`, `core/src/timui_grapheme.c`,
`core/src/timui_wcwidth_mark.h`

`timui_utf8_width()` and the cluster rule knew only the Combining Diacritical
Marks block and a few others. A mark outside them, such as U+0483 or U+05AF,
took a column of its own and began a cluster. The column diacritics of a kitty
graphics placeholder come from the whole Mn/Me range, so from column 30 of an
image on, each cell was split in two and the row grew. The table of Mn and Me
ranges is generated from Unicode 15.0.

Covered by `test_other_marks_combine`.

## A paste is one record of the input log

**Files:** `core/include/timui.h`, `core/src/timui_int.h`, `core/src/timui_core.c`

The input log took a paste as one record for each character, and holds 256
records. A paste that the parser held for the paste filter, up to 8 KiB, comes
in one frame, so a surface that holds the keys got its first 256 characters
and nothing else. A paste is now one record: `TimuiInputRecord.paste` points
to its bytes in `paste_buf`, valid until the next `timui_begin`. `paste_buf`,
`text_in` and `pending_in` hold `TIMUI_FRAME_INPUT_MAX` bytes: a held paste
and the new input of the frame, so the frame that lets go of a held paste
does not drop the bytes that came with it.

Covered by `fytim.surface.keys.regression_held_paste_reaches_a_surface` and
`fytim.surface.keys.regression_long_paste_reaches_a_surface`.

## The input log marks the end of a paste

**Files:** `core/include/timui.h`, `core/src/timui_input.c`, `core/src/timui_core.c`

A paste that the parser does not hold, because no paste filter is set or
because it is longer than the hold, goes in slices, and nothing said which
slice was the last. A host that wraps a paste in the markers of bracketed
paste for a program could not tell where to put the end marker. The
`TIMUI_EVENT_PASTE` event gets `end`, set on a whole paste and on the slice
that the terminator follows in the same feed. When the terminator comes in a
later feed, the parser sends an empty event with `end` set; `paste_open` in
the parser tells that a slice went without it. The input log gives the record
of each slice but the last `paste_more`, and logs the empty end too.
`test_paste_cross_feed_terminator` now expects the empty end.

Covered by `fytim.surface.keys.split_terminator_ends_the_paste` and
`fytim.surface.keys.unheld_paste_reaches_a_surface`.
