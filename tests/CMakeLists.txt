# ---------------------------------------------------------------------------
# Vendored timui core tests.
#
# These are the upstream timui.h unit tests, carried over verbatim so a core
# sync can be validated here rather than only in the upstream tree. They link
# the core directly (not libfytimui) because they exercise timui's own API,
# which is deliberately not part of this library's public surface.
#
# Each case is registered with CTest individually. The names come from the
# built runner's own --list output rather than from parsing a source file:
# test.h declares cases that live in other binaries (vterm round-trip, ConPTY,
# no-images), and test_main.c's table is partly guarded by preprocessor
# conditionals (TIMUI_WITH_VTERM_TESTS), so only the binary knows the true set.
# ---------------------------------------------------------------------------
if(BUILD_TIMUI_CORE_TESTS)
    set(TIMUI_CORE_TEST_SRCS
        test_main.c test_rect.c test_result.c test_arena.c test_strings.c
        test_id_stack.c test_msgq.c test_mpsc.c test_transport.c test_screen.c
        test_input.c test_mouse.c test_termios.c test_size.c test_caps.c
        test_kitty.c test_sync.c test_cells.c test_utf8.c test_draw.c
        test_render.c test_cursor.c test_frame.c test_interact.c test_theme.c
        test_stylesheet.c test_button.c test_widgets.c test_input_widget.c
        test_listbox.c test_grid_widget.c test_dialog.c test_fuzz.c
        test_clip.c test_menus.c test_modal.c test_hyperlink.c
        test_esc_timeout.c test_scroll.c test_v02_batch.c test_v02_widgets.c
        test_v02_more.c test_images_pty.c test_review_critical.c
        test_snapshot.c test_coverage_z7.c test_render_stream.c
        test_external_poll.c test_mouse_drag.c
        test_inline.c test_local_core.c)

    # Tier A visual tests: only when libfyvterm is available. The escapes are
    # replayed into a real VT emulator and the screen grid is compared, which
    # catches renderer bugs that byte-substring checks cannot.
    #
    # A parent project may already provide the target (its own find_package or
    # add_subdirectory, e.g. when libfytimui is pulled in via fyai); reuse that
    # rather than re-resolving the library.
    if(NOT TARGET libfyvterm::libfyvterm)
        find_package(libfyvterm CONFIG QUIET)
    endif()
    if(TARGET libfyvterm::libfyvterm)
        set(VTERM_FOUND TRUE)
    endif()
    if(VTERM_FOUND)
        list(APPEND TIMUI_CORE_TEST_SRCS test_vt_roundtrip.c)
    endif()

    add_executable(timui_core_tests ${TIMUI_CORE_TEST_SRCS}
                   $<TARGET_OBJECTS:fytimui-core>)
    target_include_directories(timui_core_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/core/include
        ${CMAKE_SOURCE_DIR})
    if(VTERM_FOUND)
        target_compile_definitions(timui_core_tests PRIVATE TIMUI_WITH_VTERM_TESTS)
        target_link_libraries(timui_core_tests PRIVATE libfyvterm::libfyvterm)
    endif()
    if(ASAN_C_FLAGS)
        target_compile_options(timui_core_tests PRIVATE ${ASAN_C_FLAGS})
        target_link_options(timui_core_tests PRIVATE ${ASAN_C_FLAGS})
    endif()

    # Several cases read fixtures (goldens, drive scripts) by relative path.
    set(TIMUI_TEST_WORKDIR ${CMAKE_CURRENT_SOURCE_DIR}/..)

    # After the runner links, ask it for its case list and generate the
    # add_test() calls; CTest reads them via TEST_INCLUDE_FILES at test time.
    set(_disc ${CMAKE_CURRENT_BINARY_DIR}/timui_core_tests_cases.cmake)
    add_custom_command(TARGET timui_core_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND}
                -D RUNNER=$<TARGET_FILE:timui_core_tests>
                -D OUTFILE=${_disc}
                -D WORKDIR=${TIMUI_TEST_WORKDIR}
                "-DTIMING_RE=^test_mpsc_|^test_termios_|^test_external_poll_|^test_pty_hello_|^test_signal_restore"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/DiscoverTests.cmake
        VERBATIM)
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES ${_disc})
endif()

# ---- libfytimui's own tests ------------------------------------------------
# These link the sources directly rather than the library, so internal units
# (the SGR parser) can be tested without exporting them.
add_executable(test_fytim_sgr test_fytim_sgr.c ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c)
target_include_directories(test_fytim_sgr PRIVATE ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_sgr PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_sgr PRIVATE ${ASAN_C_FLAGS})
endif()

add_executable(test_fytim_clip test_fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c)
target_include_directories(test_fytim_clip PRIVATE ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_clip PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_clip PRIVATE ${ASAN_C_FLAGS})
endif()
foreach(t request_bytes one_chunk split_inside_a_quad other_type_is_skipped
          no_data_is_empty errors limit broken_answers ignored)
    add_test(NAME fytim.clip.${t} COMMAND test_fytim_clip ${t})
endforeach()

add_executable(test_fytim_layout test_fytim_layout.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c)
target_include_directories(test_fytim_layout PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_layout PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_layout PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t full_size no_prompt_frees_its_rows no_prompt_degenerate_heights
          prompt_survives_when_asked_for only_transcript_grows width_propagates
          multirow_prompt_grows multirow_prompt_sheds_last header_rows_grow
          minimum_untruncated degrades_in_priority_order
          no_trailing_separator prompt_always_present degenerate_geometry_rejected
          null_out_safe extreme_dimensions_safe deterministic)
    add_test(NAME fytim.layout.${t} COMMAND test_fytim_layout ${t})
endforeach()

# The band tests exercise the PUBLIC surface, but still link the sources
# directly (with the core objects) like the other fytim.* suites, so they run
# without an installed library.
add_executable(test_fytim_band test_fytim_band.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_band PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_band PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_band PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t create_paints_inline commit_batches_into_pump
          commit_rejects_disallowed line_event_on_enter esc_emits_interrupt
          esc_holds_what_follows
          page_key_emits_scrollback wheel_emits_scrollback_with_its_direction history_recall completion
          completion_refresh_after_tab completion_refresh_unique
          completion_refresh_other_line completion_refresh_auto
          completion_refresh_open_popup completion_refresh_escape
          chrome_and_workband chrome_style_contract
          workband_lifecycle workband_caps_last_rows workband_top_bottom
          workband_trailing_newline_not_a_row
          workband_order_and_independence workband_rejects_disallowed
          workband_commit_defers_during_stream
          workband_defer_survives_empty_tail
          workband_commit_payload workband_commit_payload_defers
          large_commit_spills_intact sgr_carries_across_commits
          workband_shed_oldest ctrl_g_edit_and_suspend ctrl_t_focus_next
          ctrl_tab_focus_next
          regression_focus_keys_in_one_frame
          regression_focus_key_moves_the_rest
          ctrl_shift_t_cycles_zoom_rows bound_keys_leave_the_prompt
          key_bindings_are_checked a_surface_with_the_keys_ignores_bindings
          a_key_of_the_library_can_move a_mode_inherits_its_parent
          mode_tables_are_checked regression/empty_mode_bind
          chords_that_are_keys_are_those_keys
          shift_tells_chords_apart the_surface_mode_binds_a_host_key
          the_completion_mode_keys_move a_chord_runs_its_action
          a_broken_chord_drops_its_keys a_chord_ends_when_time_is_up
          a_double_tap_adds_an_action a_chord_belongs_to_its_mode
          chords_are_checked a_key_may_not_be_sendable
          the_poll_timeout_counts_a_chord
          regression_idle_band_keeps_status size_accessor sync_brackets_updates
          transcript_tail tail_apply null_safety)
    add_test(NAME fytim.band.${t} COMMAND test_fytim_band ${t})
endforeach()

# The cell surface: the public interface, driven through pipes like the band
# tests. What a cell looks like on a real terminal is test_fytim_surface_vt.
add_executable(test_fytim_surface test_fytim_surface.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_surface PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_surface PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_surface PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t open_reports_its_size put_row_paints put_row_after_a_frame_paints
          close_removes_content
          composes_with_workband two_surfaces_are_independent
          granted_rows_respects_cap resize_keeps_content
          clear_blanks_the_grid chrome_rows_paint commit_keeps_the_screen
          commit_keeps_the_chrome margin_takes_columns_from_the_grid
          commit_keeps_the_margin
          chrome_survives_a_short_region
          rejects_bad_geometry
          put_row_clips_to_width cursor_is_bounded null_safety
          destroy_with_open_surface links_table draw_text_links_cells
          frame_writes_links commit_keeps_links
          inline_follows_a_changed_link alt_follows_a_changed_link)
    add_test(NAME fytim.surface.${t} COMMAND test_fytim_surface ${t})
endforeach()

# One region that tiles the screens it holds: the grid, the chrome, and what
# each tile is told it was given.
add_executable(test_fytim_workpane test_fytim_workpane.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_workpane PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_workpane PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_workpane PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t two_tiles_share_the_width one_tile_takes_the_width
          the_grid_wraps a_narrow_region_stacks columns_are_settable
          zoom_takes_the_pane a_retired_zoom_is_dropped
          zoom_refuses_a_stranger
          a_margin_takes_columns_from_the_tile
          chrome_frames_the_pane_and_the_tiles
          a_separator_divides_the_columns the_cap_bounds_the_pane
          closing_tiles_empties_the_pane commit_retires_a_tile
          a_pane_composes_with_a_band a_tile_keeps_its_own_cap
          a_resized_tile_is_regranted requested_rows_survive_grid_resize
          wrapped_heads_keep_equal_screens
          scroll_extent_is_checked
          controls_are_off_by_default rejects_bad_geometry null_safety
          destroy_with_open_tiles
          controls_need_the_grab controls_take_a_column
          a_click_asks_to_close a_click_asks_to_zoom
          a_click_on_the_head_reports_its_cell
          the_wheel_belongs_to_the_tile the_wheel_stays_with_the_transcript
          the_bar_follows_the_extent
          the_wheel_scrolls_three_rows the_arrows_step_under_a_head
          a_bar_draws_into_cells
          a_collapsed_tile_is_its_head
          a_hidden_pane_takes_no_rows the_header_right_takes_a_click
          a_click_on_a_tile_asks_for_the_keys
          a_click_off_the_tiles_asks_for_the_prompt
          focus_clicks_need_the_grab
          clicks_reach_past_a_tile_with_the_keys
          a_hidden_tile_takes_no_click
          a_band_is_a_tile_too two_bands_tile a_band_tile_commits
          a_band_tile_keeps_its_cap
          an_explicit_grid_places_tiles a_tile_spans_columns
          a_fixed_track_keeps_its_size a_fixed_row_track_holds
          the_grid_is_cleared rejects_a_bad_cell
          unsized_rows_take_what_they_need unsized_rows_shrink_together
          a_fitted_track_keeps_its_content)
    add_test(NAME fytim.workpane.${t} COMMAND test_fytim_workpane ${t})
endforeach()

# A page of rows and slots that the host rendered: what is accepted, what a
# slot grants, and which event a click makes.
# Terminal replies in the input stream: the decoder of the core, directly.
add_executable(test_fytim_input test_fytim_input.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_input PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include)
target_link_libraries(test_fytim_input PRIVATE m util)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_input PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_input PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t regression_a_late_osc_reply_is_not_typed
          regression_a_split_osc_reply_is_not_typed
          regression_a_late_dcs_reply_is_not_typed
          regression_a_late_apc_reply_is_not_typed
          regression_a_late_kitty_flags_reply_is_not_a_key
          regression_a_late_mode_report_is_not_typed
          late_csi_replies_are_dropped alt_keys_stay_keys
          a_lone_alt_key_resolves an_unterminated_string_ends
          keys_still_decode)
    add_test(NAME fytim.input.${t} COMMAND test_fytim_input ${t})
endforeach()

add_executable(test_fytim_page test_fytim_page.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_page PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_page PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_page PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t a_page_is_set_and_cleared a_page_replaces_the_band_stack
          a_region_extends_the_page a_slot_grants_its_region
          an_unbound_band_is_not_drawn a_bound_band_draws_in_its_slot
          the_prompt_slot_edits no_prompt_slot_makes_no_line
          a_click_on_an_act_reports_its_id a_bind_takes_the_id
          rejects_disallowed_rows rejects_bad_regions regions_are_copied
          no_act_without_the_grab rejects_bad_binds null_safety
          a_retired_component_leaves_its_slot
          the_tail_reports_its_rows the_tail_reports_its_content
          the_prompt_reports_its_rows
          completion_reports_its_state the_pane_reports_its_rows
          sizes_are_null_safe
          a_tile_page_takes_its_rows a_tile_act_names_its_tile
          rejects_bad_tile_pages the_prompt_reports_its_card
          a_page_view_keeps_the_grant a_committed_tile_page_keeps_its_head
          bound_tiles_take_their_slots a_tile_reports_its_rows
          an_unplaced_tile_is_granted_nothing text_draws_into_cells
          text_carries_its_style text_is_cut_to_its_box
          text_expands_tabs text_erases_to_its_edge text_measures_glyphs
          text_rejects_bad_input
          cells_take_a_ground cells_take_a_wash a_surface_reads_back
          a_band_reads_back probed_caps_replace_the_guess
          regression_a_click_below_the_top_finds_its_act
          regression_a_commit_moves_the_band_down
          regression_a_stray_cursor_report_is_ignored
          the_alt_screen_takes_the_terminal a_drag_selects_text a_drag_selects_in_the_top_slot
          a_click_or_a_drag_outside_selects_nothing
          copy_needs_the_clipboard copy_is_written_whole_under_backpressure
          emit_sends_the_bytes emit_is_written_whole_under_backpressure
          a_text_region_is_accepted
          the_alt_screen_is_left_and_taken_again
          a_redraw_writes_the_page_again
          a_wheel_names_the_region_under_it)
    add_test(NAME fytim.page.${t} COMMAND test_fytim_page ${t})
endforeach()

# The cost of a page against the band stack. Not a test: the table it prints
# is the measurement of decision 0006. The smoke run keeps it building and
# working.
find_package(libfymd4c CONFIG QUIET)
find_package(Threads)
if(libfymd4c_FOUND AND Threads_FOUND)
    add_executable(bench_fytim_page bench_fytim_page.c
                   ${CMAKE_SOURCE_DIR}/src/libfytimui.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
                   $<TARGET_OBJECTS:fytimui-core>)
    target_include_directories(bench_fytim_page PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(bench_fytim_page PRIVATE
        libfymd4c::fymd4c Threads::Threads util)
    if(ASAN_C_FLAGS)
        target_compile_options(bench_fytim_page PRIVATE ${ASAN_C_FLAGS})
        target_link_options(bench_fytim_page PRIVATE ${ASAN_C_FLAGS})
    endif()
    add_test(NAME fytim.bench.page.smoke COMMAND bench_fytim_page smoke)
endif()

# Keys handed to a surface: the encoding, and the prompt standing aside.
add_executable(test_fytim_surface_keys test_fytim_surface_keys.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_surface_keys PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_surface_keys PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_surface_keys PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t typed_text_reaches_the_surface enter_is_a_return
          control_chord_is_a_control_byte shift_tab_is_csi_z
          ctrl_c_key_report_is_sigint ctrl_c_key_report_is_an_event
          every_control_byte_arrives
          arrow_is_a_csi_sequence
          editing_keys_keep_their_codes keys_keep_their_order
          repeated_keys_all_arrive prompt_does_not_see_the_keys
          keys_return_to_the_prompt close_returns_the_keys
          only_one_surface_holds_the_keys content_paints_while_holding_keys
          regression_held_paste_reaches_a_surface
          regression_long_paste_reaches_a_surface
          unheld_paste_reaches_a_surface empty_paste_gives_nothing
          split_terminator_ends_the_paste typed_keys_are_no_paste
          null_safety)
    add_test(NAME fytim.surface.keys.${t}
             COMMAND test_fytim_surface_keys ${t})
endforeach()

# The terminal changed size: needs a real pty, because a pipe has no size.
add_executable(test_fytim_resize test_fytim_resize.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_resize PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR})
find_package(Threads REQUIRED)
target_link_libraries(test_fytim_resize PRIVATE Threads::Threads)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_resize PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_resize PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t resize_is_seen resize_is_seen_with_keys
          granted_rows_follow_the_window
          clear_screen_erases_the_screen ctrl_l_is_reported
          output_tap_sees_the_bytes)
    add_test(NAME fytim.resize.${t} COMMAND test_fytim_resize ${t})
endforeach()

# Colour-scheme reports (mode 2031): need a real pty.
add_executable(test_fytim_scheme test_fytim_scheme.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_scheme PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_fytim_scheme PRIVATE Threads::Threads)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_scheme PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_scheme PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t reports_become_events two_reports_keep_order
          mode_is_enabled_and_restored mode_is_off_by_default)
    add_test(NAME fytim.scheme.${t} COMMAND test_fytim_scheme ${t})
endforeach()

# Clipboard reads (OSC 5522): need a real pty.
add_executable(test_fytim_clipboard test_fytim_clipboard.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_clipboard PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_fytim_clipboard PRIVATE Threads::Threads)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_clipboard PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_clipboard PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t request_is_written off_by_default answer_is_one_event many_chunks
          failures_are_events unasked_answer_is_silent)
    add_test(NAME fytim.clipboard.${t} COMMAND test_fytim_clipboard ${t})
endforeach()

# The paste filter: needs a real pty.
add_executable(test_fytim_paste test_fytim_paste.c
               ${CMAKE_SOURCE_DIR}/src/libfytimui.c
               ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
               ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
               ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
               $<TARGET_OBJECTS:fytimui-core>)
target_include_directories(test_fytim_paste PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_fytim_paste PRIVATE Threads::Threads)
if(ASAN_C_FLAGS)
    target_compile_options(test_fytim_paste PRIVATE ${ASAN_C_FLAGS})
    target_link_options(test_fytim_paste PRIVATE ${ASAN_C_FLAGS})
endif()

foreach(t no_filter_leaves_the_paste filter_replaces filter_keeps_the_paste
          paste_arrives_whole empty_paste_is_seen empty_answer_drops
          replacement_goes_at_the_cursor long_paste_is_not_filtered
          filter_can_be_removed mode_is_enabled_and_restored insert_at_the_cursor insert_that_does_not_fit
          long_text_is_kept long_paste_reaches_the_input_whole)
    add_test(NAME fytim.paste.${t} COMMAND test_fytim_paste ${t})
endforeach()

# What a published cell looks like on a REAL terminal: only with libvterm.
if(VTERM_FOUND)
    add_executable(test_fytim_surface_vt test_fytim_surface_vt.c
                   ${CMAKE_SOURCE_DIR}/src/libfytimui.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
                   $<TARGET_OBJECTS:fytimui-core>)
    target_include_directories(test_fytim_surface_vt PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(test_fytim_surface_vt PRIVATE libfyvterm::libfyvterm)
    if(ASAN_C_FLAGS)
        target_compile_options(test_fytim_surface_vt PRIVATE ${ASAN_C_FLAGS})
        target_link_options(test_fytim_surface_vt PRIVATE ${ASAN_C_FLAGS})
    endif()
    foreach(t colour_reaches_the_cell prompt_stays_while_a_surface_holds_keys
              prompt_leaves_when_it_is_not_wanted
              empty_chrome_gives_its_rows_back margin_shifts_the_grid
              wide_glyph_keeps_the_row
              combining_stays_one_cell cursor_is_a_reverse_cell
              short_region_keeps_the_last_rows two_surfaces_stack_in_order
              the_prompt_edge_follows_the_keys
              the_prompt_edge_covers_the_card)
        add_test(NAME fytim.surface.vt.${t}
                 COMMAND test_fytim_surface_vt ${t})
    endforeach()

    # The same reading for a tiled pane: two screens on one row, in columns
    # that do not overlap. Only a terminal can say that.
    add_executable(test_fytim_workpane_vt test_fytim_workpane_vt.c
                   ${CMAKE_SOURCE_DIR}/src/libfytimui.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
                   $<TARGET_OBJECTS:fytimui-core>)
    target_include_directories(test_fytim_workpane_vt PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(test_fytim_workpane_vt PRIVATE libfyvterm::libfyvterm)
    if(ASAN_C_FLAGS)
        target_compile_options(test_fytim_workpane_vt PRIVATE ${ASAN_C_FLAGS})
        target_link_options(test_fytim_workpane_vt PRIVATE ${ASAN_C_FLAGS})
    endif()

    foreach(t two_tiles_stand_side_by_side the_tiles_share_every_row
              a_wide_screen_is_clipped_to_its_tile
              the_rule_sits_between_the_tiles
              a_span_covers_the_rule
              a_colour_stops_at_the_tile_edge
              the_grid_puts_the_third_below a_zoomed_tile_owns_the_rows
              a_title_stays_over_its_tile
              a_head_of_two_rows_draws_both
              a_short_tile_sheds_the_last_head_row
              a_head_with_no_content_takes_no_row
              a_styled_head_is_not_dimmed
              a_margin_is_drawn_inside_the_tile
              regression_margin_spans_surface_chrome
              two_band_tiles_stand_side_by_side
              a_wide_row_is_clipped_to_its_tile
              the_pane_stands_above_the_prompt
              the_pane_stands_below_the_prompt
              a_pane_below_keeps_its_rows
              a_wash_grounds_the_tile a_program_colour_is_mixed
              a_zero_mix_keeps_the_colour a_full_mix_replaces_the_colour
              an_indexed_colour_is_left_alone the_cursor_stays_visible
              a_reversed_cell_is_washed a_head_takes_the_ground
              a_ground_is_not_dimmed a_colour_ground_is_not_dimmed
              a_reversed_head_takes_the_ground
              a_reversed_head_takes_a_named_ground
              a_head_bg_takes_a_named_ground
              a_dim_run_keeps_the_ground
              the_prompt_stays_when_a_tile_has_the_keys
              the_prompt_is_lit_when_the_keys_return
              the_keys_do_not_move_anything
              a_reversed_ground_grounds_the_tile
              a_reversed_ground_keeps_a_colour
              a_reversed_ground_leaves_a_bg
              a_reversed_ground_takes_the_head
              a_reversed_ground_shows_the_cursor
              a_wash_is_removed)
        add_test(NAME fytim.workpane.vt.${t}
                 COMMAND test_fytim_workpane_vt ${t})
    endforeach()

    add_executable(test_fytim_page_vt test_fytim_page_vt.c
                   ${CMAKE_SOURCE_DIR}/src/libfytimui.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
                   $<TARGET_OBJECTS:fytimui-core>)
    target_include_directories(test_fytim_page_vt PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(test_fytim_page_vt PRIVATE libfyvterm::libfyvterm)
    if(ASAN_C_FLAGS)
        target_compile_options(test_fytim_page_vt PRIVATE ${ASAN_C_FLAGS})
        target_link_options(test_fytim_page_vt PRIVATE ${ASAN_C_FLAGS})
    endif()

    foreach(t a_selection_is_drawn_in_reverse a_scroll_clears_the_selection
              a_scroll_elsewhere_keeps_the_selection
              the_rows_stand_in_order a_surface_stays_in_its_slot
              the_tail_shows_its_last_rows a_pane_tiles_inside_its_slot
              an_unbound_slot_is_blank a_cleared_page_restores_the_stack
              a_tile_page_frames_its_screen a_prompt_card_frames_the_editor
              a_tile_page_frames_its_screen_in_a_grid
              a_page_view_draws_its_part bound_tiles_stand_in_their_slots
              tiles_of_a_row_share_their_head
              an_emoji_selector_is_measured_narrow
              an_emoji_selector_is_measured_wide)
        add_test(NAME fytim.page.vt.${t} COMMAND test_fytim_page_vt ${t})
    endforeach()
endif()

# The bubble invariant against the REAL renderer: only when libfymd4c is
# ALSO installed. Streams actual markdown through fymd_render_push into
# fytim_tail_apply and asserts the chrome row after every pump.
if(VTERM_FOUND)
    find_package(libfymd4c CONFIG QUIET)
    if(libfymd4c_FOUND)
        add_executable(test_fytim_md_vt test_fytim_md_vt.c
                       ${CMAKE_SOURCE_DIR}/src/libfytimui.c
                       ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
                       ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
                       ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
                       $<TARGET_OBJECTS:fytimui-core>)
        target_include_directories(test_fytim_md_vt PRIVATE
            ${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/core/include)
        target_link_libraries(test_fytim_md_vt PRIVATE
            libfymd4c::fymd4c libfyvterm::libfyvterm util)
        if(ASAN_C_FLAGS)
            target_compile_options(test_fytim_md_vt PRIVATE ${ASAN_C_FLAGS})
            target_link_options(test_fytim_md_vt PRIVATE ${ASAN_C_FLAGS})
        endif()
        foreach(t reverse_commit_matches_direct
                  fenced_stream_matches_direct
                  emoji_table_matches_direct
                  bubble_pinned_bytes bubble_pinned_lines bubble_pinned_single)
            add_test(NAME fytim.mdvt.${t} COMMAND test_fytim_md_vt ${t})
        endforeach()
    endif()
endif()

# Visual tests over libvterm: the public surface replayed into a real VT
# emulator, asserting on the screen grid. Only when libvterm is available;
# uses the pkg-config probe from the core-test section above.
if(VTERM_FOUND)
    add_executable(test_fytim_vt test_fytim_vt.c
                   ${CMAKE_SOURCE_DIR}/src/libfytimui.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_sgr.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_clip.c
                   ${CMAKE_SOURCE_DIR}/src/fytim_layout.c
                   $<TARGET_OBJECTS:fytimui-core>)
    target_include_directories(test_fytim_vt PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/core/include
        )
    target_link_libraries(test_fytim_vt PRIVATE libfyvterm::libfyvterm util)
    if(ASAN_C_FLAGS)
        target_compile_options(test_fytim_vt PRIVATE ${ASAN_C_FLAGS})
        target_link_options(test_fytim_vt PRIVATE ${ASAN_C_FLAGS})
    endif()
    foreach(t prompt_style_fills_card prompt_ground_named
              prompt_ground_colour prompt_ground_removed
              prompt_wraps_and_grows
              prompt_reflows_after_resize
              regression_workband_cap_keeps_chrome
              regression_resize_repaints_width
              regression_bubble_pinned_while_streaming
              regression_indexed_colors_mapped
              regression_marker_sgr
              regression_unmatched_shrink_held
              regression_settle_compacts
              regression_sgr_carries_across_rows
              regression_sgr_survives_freeze_cut
              completion_popup_shows_items completion_popup_is_a_layer
              completion_popup_keys completion_popup_narrows
              completion_popup_scrolls completion_popup_rejects
              completion_popup_inline_fits completion_popup_tab_single
              completion_popup_tab_after_text
              completion_popup_mouse completion_popup_clips
              completion_popup_styles completion_popup_enter_submits
              completion_popup_auto)
        add_test(NAME fytim.vt.${t} COMMAND test_fytim_vt ${t})
    endforeach()
endif()

foreach(t plain_text bold_run combined_params truecolor indexed_color
          style_persists_across_feeds escape_split_across_feeds
          disallowed_sequences_flagged osc8_hyperlink_allowed
          osc8_long_url_allowed
          other_osc_still_disallowed osc8_link_kept
          osc8_link_split_and_reset osc8_link_long
          osc8_link_malformed_and_opt_in malformed_input_safe
          overlong_escape_safe null_and_empty_safe
          style_emit_roundtrip style_emit_default_and_tiny
          legible_fg legible_setting legible_filter
          runs_never_split_utf8 text_run_is_not_cut)
    add_test(NAME fytim.sgr.${t} COMMAND test_fytim_sgr ${t})
endforeach()

# Tests that depend on real time: a child process, a pseudo-terminal read with
# a deadline, a thread that sleeps, or a poll loop. A loaded runner delays them
# past the deadline, so the CI run leaves them out (ctest -LE timing). They
# stay in a local run.
set(FYTIM_TIMING_TESTS
    "^fytim\\.resize\\."
    "^fytim\\.page\\.(copy_is_written_whole_under_backpressure|emit_is_written_whole_under_backpressure|the_alt_screen_is_left_and_taken_again)$")
get_directory_property(_all_tests TESTS)
foreach(_t IN LISTS _all_tests)
    foreach(_re IN LISTS FYTIM_TIMING_TESTS)
        if(_t MATCHES "${_re}")
            set_property(TEST ${_t} APPEND PROPERTY LABELS timing)
        endif()
    endforeach()
endforeach()
