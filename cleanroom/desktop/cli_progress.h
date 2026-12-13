/* cleanroom/desktop/cli_progress.h
 *
 * Shared progress display for openlnk and opensvr: one line on stderr, redrawn
 * in place with '\r':
 *
 *   HELLO.TXT  [#########.........]  45%  136 KB / 300 KB  11.3 KB/s  0:14 left
 *
 * Drawn only when stderr is a terminal and the verbosity is not quiet.
 * Developer/test override (deliberately not in --help): the environment
 * variable OPENLNK_PROGRESS=always draws even when stderr is not a terminal
 * (still suppressed by -q).
 *
 * Usage: begin(), then update() after every chunk (cheap; the line is redrawn
 * at most about every 150 ms), then end(). All calls are no-ops when the
 * display is off, so callers need no checks of their own.
 */
#ifndef OPENLNK_DESKTOP_CLI_PROGRESS_H
#define OPENLNK_DESKTOP_CLI_PROGRESS_H

#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

/* Starts a progress line. total_bytes == 0 means "total unknown": bytes and
 * rate are shown without a bar. Ends a previous display that is still active. */
void cli_progress_begin(const char *label, uint64_t total_bytes);
/* Changes the label of the running display (drawn with the next update); for
 * one bar that covers several files. No-op when no display is active. */
void cli_progress_set_label(const char *label);
/* Reports the bytes processed so far (absolute, not a delta). */
void cli_progress_update(uint64_t done_bytes);
/* Finishes the display and clears the line so that following text starts
 * cleanly. ok != 0 draws a final 100% first (when the total is known).
 * Returns the seconds since begin(), also when no bar is shown (0 if there
 * was no begin()), so terminal and pipe output can report the same duration. */
double cli_progress_end(int ok);
/* Erases the line while a display is active (called before any error, warning
 * or status text); the next update redraws it. Safe to call at any time. */
void cli_progress_clear_line(void);

/* 1 if the stream is a terminal. Commands that write data to a terminal show
 * no progress, because it would mix with the data on the same screen. */
int cli_progress_file_is_tty(FILE *fp);

/* "26 s", "2 min 5 s", "1 h 2 min". */
void cli_progress_format_duration(char *out, size_t cap, double seconds);
/* Size for a result line, with duration and average speed once the transfer
 * took at least 1 s: "300 KB" or "300 KB in 26 s, 11.5 KB/s". */
void cli_progress_format_result(char *out, size_t cap, uint64_t bytes, double seconds);

/* Pure formatting (also used by the self-test). Writes the line for a
 * terminal `width` columns wide (at most width-1 characters, no newline) and
 * returns its length. rate is in bytes/s and eta in seconds; negative means
 * unknown. total == 0 means unknown total. */
size_t cli_progress_format(char *out, size_t cap, int width, const char *label,
                           uint64_t done, uint64_t total, double rate, double eta);
/* Compact sizes and times used by the line (the one size format of the tools): "512 B", "136 KB", "1.5 MB"; "0:14", "1:02:03", "--:--". */
void cli_progress_format_bytes(char *out, size_t cap, uint64_t bytes);
void cli_progress_format_time(char *out, size_t cap, double seconds);

/* Self-test of the formatting at fixed widths: 0 = pass, otherwise prints the failure to stderr. */
int cli_progress_self_test(void);

#endif /* OPENLNK_DESKTOP_CLI_PROGRESS_H */
