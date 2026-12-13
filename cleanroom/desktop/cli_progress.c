#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

/* cleanroom/desktop/cli_progress.c - see cli_progress.h */

#include "cli_progress.h"
#include "cli_out.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#endif

#define PROGRESS_REDRAW_S 0.15  /* minimum time between redraws */
#define PROGRESS_RATE_TAU_S 3.0 /* smoothing time constant of the rate */
#define PROGRESS_MIN_ETA_S 1.0  /* no rate/ETA before this much data time */
#define PROGRESS_LINE_MAX 256
#define PROGRESS_BAR_MIN 10
#define PROGRESS_BAR_MAX 30
#define PROGRESS_LABEL_MAX 32

/* ---- Formatting -------------------------------------------------------- */

void cli_progress_format_bytes(char *out, size_t cap, uint64_t bytes) {
    double v;

    if (bytes < 1024U) {
        (void)snprintf(out, cap, "%u B", (unsigned int)bytes);
        return;
    }
    /* At most 7 characters. Units switch at 1000 so "1004 KB" never appears. */
    v = (double)bytes / 1024.0;
    if (v < 999.5) {
        (void)snprintf(out, cap, (v < 99.95) ? "%.1f KB" : "%.0f KB", v);
        return;
    }
    v /= 1024.0;
    if (v < 999.5) {
        (void)snprintf(out, cap, (v < 99.95) ? "%.1f MB" : "%.0f MB", v);
        return;
    }
    v /= 1024.0;
    (void)snprintf(out, cap, (v < 9.995) ? "%.2f GB" : ((v < 99.95) ? "%.1f GB" : "%.0f GB"), v);
}

void cli_progress_format_duration(char *out, size_t cap, double seconds) {
    unsigned long s = (seconds > 0.0) ? (unsigned long)(seconds + 0.5) : 0UL;

    if (s < 60UL) {
        (void)snprintf(out, cap, "%lu s", s);
    } else if (s < 3600UL) {
        (void)snprintf(out, cap, "%lu min %lu s", s / 60UL, s % 60UL);
    } else {
        (void)snprintf(out, cap, "%lu h %lu min", s / 3600UL, (s / 60UL) % 60UL);
    }
}

void cli_progress_format_result(char *out, size_t cap, uint64_t bytes, double seconds) {
    char size[32];
    char dur[48];
    char rate[48];

    if (bytes < 1024U) {
        (void)snprintf(size, sizeof(size), "%u byte%s", (unsigned int)bytes, (bytes == 1U) ? "" : "s");
    } else {
        cli_progress_format_bytes(size, sizeof(size), bytes);
    }
    if ((seconds < 1.0) || (bytes == 0U)) {
        (void)snprintf(out, cap, "%s", size);
        return;
    }
    cli_progress_format_duration(dur, sizeof(dur), seconds);
    cli_progress_format_bytes(rate, sizeof(rate), (uint64_t)((double)bytes / seconds));
    (void)snprintf(out, cap, "%s in %s, %s/s", size, dur, rate);
}

void cli_progress_format_time(char *out, size_t cap, double seconds) {
    unsigned long s;

    if ((seconds < 0.0) || (seconds >= 36000.0)) {
        (void)snprintf(out, cap, "--:--");
        return;
    }
    s = (unsigned long)(seconds + 0.5);
    if (s >= 3600UL) {
        (void)snprintf(out, cap, "%lu:%02lu:%02lu", s / 3600UL, (s / 60UL) % 60UL, s % 60UL);
    } else {
        (void)snprintf(out, cap, "%lu:%02lu", s / 60UL, s % 60UL);
    }
}

/* Copies `label` into dst, shortened to at most `maxlen` characters. A long
 * name keeps its start and its last 4 characters (the extension): "LONGNA...E.TXT". */
static void shorten_label(char *dst, size_t cap, const char *label, size_t maxlen) {
    size_t len = strlen(label);

    if (maxlen >= cap) {
        maxlen = cap - 1U;
    }
    if (len <= maxlen) {
        memcpy(dst, label, len + 1U);
    } else if (maxlen <= 8U) {
        memcpy(dst, label, maxlen);
        dst[maxlen] = '\0';
    } else {
        size_t head = maxlen - 7U;
        memcpy(dst, label, head);
        memcpy(dst + head, "...", 3U);
        memcpy(dst + head + 3U, label + len - 4U, 5U); /* last 4 chars + NUL */
    }
}

size_t cli_progress_format(char *out, size_t cap, int width, const char *label,
                           uint64_t done, uint64_t total, double rate, double eta) {
    char sdone[32];
    char stotal[32];
    char srate[40];
    char seta[24];
    char tail[3][192];
    char lab[PROGRESS_LABEL_MAX + 1];
    size_t avail;
    size_t labmax;
    size_t ntail;
    size_t v;
    int pct;

    if ((out == NULL) || (cap == 0U)) {
        return 0U;
    }
    if (label == NULL) {
        label = "";
    }
    if (width < 20) {
        width = 20;
    }
    if (width > (PROGRESS_LINE_MAX - 16)) {
        width = PROGRESS_LINE_MAX - 16;
    }
    avail = (size_t)(width - 1); /* never write into the last column (autowrap) */
    if (avail >= cap) {
        avail = cap - 1U;
    }

    cli_progress_format_bytes(sdone, sizeof(sdone), done);
    if (rate > 0.0) {
        cli_progress_format_bytes(srate, sizeof(srate), (uint64_t)rate);
        (void)strncat(srate, "/s", sizeof(srate) - strlen(srate) - 1U);
    } else {
        (void)snprintf(srate, sizeof(srate), "--");
    }
    labmax = strlen(label);
    if (labmax > PROGRESS_LABEL_MAX) {
        labmax = PROGRESS_LABEL_MAX;
    }

    if (total == 0U) {
        /* Unknown total: bytes and rate, no bar. */
        (void)snprintf(tail[0], sizeof(tail[0]), "  %7s  %9s", sdone, srate);
        (void)snprintf(tail[1], sizeof(tail[1]), "  %7s", sdone);
        for (v = 0U; v < 2U; ++v) {
            if ((labmax + strlen(tail[v])) <= avail) {
                break;
            }
        }
        if (v == 2U) {
            v = 1U;
            labmax = (avail > strlen(tail[1])) ? (avail - strlen(tail[1])) : 1U;
        }
        shorten_label(lab, sizeof(lab), label, labmax);
        (void)snprintf(out, cap, "%s%s", lab, tail[v]);
        out[(strlen(out) > avail) ? avail : strlen(out)] = '\0';
        return strlen(out);
    }

    pct = (done >= total) ? 100 : (int)((double)done * 100.0 / (double)total);
    cli_progress_format_bytes(stotal, sizeof(stotal), total);
    cli_progress_format_time(seta, sizeof(seta), eta);
    (void)snprintf(tail[0], sizeof(tail[0]), "  %3d%%  %7s / %7s  %9s  %7s left", pct, sdone, stotal, srate, seta);
    (void)snprintf(tail[1], sizeof(tail[1]), "  %3d%%  %7s / %7s", pct, sdone, stotal);
    (void)snprintf(tail[2], sizeof(tail[2]), "  %3d%%", pct);

    /* Richest variant that still leaves room for a bar of at least PROGRESS_BAR_MIN. */
    for (v = 0U; v < 3U; ++v) {
        ntail = strlen(tail[v]);
        if ((labmax + 4U + ntail + (size_t)PROGRESS_BAR_MIN) <= avail) {
            size_t barw = avail - (labmax + 4U + ntail);
            size_t filled;
            size_t i;
            char bar[PROGRESS_BAR_MAX + 1];

            if (barw > (size_t)PROGRESS_BAR_MAX) {
                barw = (size_t)PROGRESS_BAR_MAX;
            }
            filled = (done >= total) ? barw : (size_t)((double)done / (double)total * (double)barw);
            for (i = 0U; i < barw; ++i) {
                bar[i] = (i < filled) ? '#' : '.';
            }
            bar[barw] = '\0';
            shorten_label(lab, sizeof(lab), label, labmax);
            (void)snprintf(out, cap, "%s  [%s]%s", lab, bar, tail[v]);
            return strlen(out);
        }
    }
    /* Very narrow terminal: no bar, shorten the name instead. */
    ntail = strlen(tail[2]);
    labmax = (avail > ntail) ? (avail - ntail) : 1U;
    if (labmax > PROGRESS_LABEL_MAX) {
        labmax = PROGRESS_LABEL_MAX;
    }
    shorten_label(lab, sizeof(lab), label, labmax);
    (void)snprintf(out, cap, "%s%s", lab, tail[2]);
    out[(strlen(out) > avail) ? avail : strlen(out)] = '\0';
    return strlen(out);
}

/* ---- Terminal and clock ------------------------------------------------ */

int cli_progress_file_is_tty(FILE *fp) {
#if defined(_WIN32)
    return _isatty(_fileno(fp)) != 0;
#else
    return isatty(fileno(fp)) != 0;
#endif
}

static int terminal_width(void) {
    int w = 0;
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if ((h != INVALID_HANDLE_VALUE) && GetConsoleScreenBufferInfo(h, &info)) {
        w = (int)(info.srWindow.Right - info.srWindow.Left + 1);
    }
#else
    struct winsize ws;
    if ((ioctl(fileno(stderr), TIOCGWINSZ, &ws) == 0) && (ws.ws_col > 0U)) {
        w = (int)ws.ws_col;
    }
#endif
    return (w > 0) ? w : 80; /* 80 only when the width is unknown */
}

static double now_seconds(void) {
#if defined(_WIN32)
    return (double)GetTickCount64() / 1000.0;
#else
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ((double)ts.tv_nsec / 1e9);
#endif
}

/* ---- Display state ----------------------------------------------------- */

static int g_active = 0;     /* display is on */
static int g_timing = 0;     /* begin() was called, end() not yet */
static int g_drawn = 0;      /* something is currently on screen */
static size_t g_drawn_len = 0U;
static char g_label[128];
static uint64_t g_total = 0U;
static uint64_t g_done = 0U;
static double g_start = 0.0;
static double g_last_draw = 0.0;
static double g_sample_t = 0.0;
static uint64_t g_sample_done = 0U;
static double g_rate = -1.0;

static int progress_enabled(void) {
    const char *env;

    if (cli_verbosity() == CLI_QUIET) {
        return 0;
    }
    env = getenv("OPENLNK_PROGRESS");
    if ((env != NULL) && (strcmp(env, "always") == 0)) {
        return 1;
    }
    return cli_progress_file_is_tty(stderr);
}

static void erase_line(void) {
    if (g_drawn) {
        char buf[PROGRESS_LINE_MAX + 4];
        size_t n = (g_drawn_len < PROGRESS_LINE_MAX) ? g_drawn_len : (size_t)PROGRESS_LINE_MAX;
        buf[0] = '\r';
        memset(buf + 1, ' ', n);
        buf[n + 1U] = '\r';
        (void)fwrite(buf, 1U, n + 2U, stderr);
        (void)fflush(stderr);
        g_drawn = 0;
        g_drawn_len = 0U;
    }
}

static void draw(double now) {
    char line[PROGRESS_LINE_MAX];
    char buf[PROGRESS_LINE_MAX + 8];
    double dt = now - g_sample_t;
    double eta = -1.0;
    size_t len;
    size_t pad = 0U;
    int width;

    if (dt > 0.0) {
        double inst = (double)(g_done - g_sample_done) / dt;
        double alpha = dt / (dt + PROGRESS_RATE_TAU_S);
        g_rate = (g_rate < 0.0) ? inst : (g_rate + (alpha * (inst - g_rate)));
        g_sample_t = now;
        g_sample_done = g_done;
    }
    if (((now - g_start) < PROGRESS_MIN_ETA_S) || (g_done == 0U) || (g_rate <= 0.0)) {
        eta = -1.0;
    } else if (g_total > g_done) {
        eta = (double)(g_total - g_done) / g_rate;
    } else {
        eta = 0.0;
    }
    width = terminal_width();
    g_last_draw = now;
    if (width < 20) {
        return; /* too narrow for a useful line: draw nothing */
    }
    len = cli_progress_format(line, sizeof(line), width, g_label, g_done, g_total,
                              ((now - g_start) >= PROGRESS_MIN_ETA_S) ? g_rate : -1.0, eta);
    if (g_drawn_len > len) {
        pad = g_drawn_len - len; /* wipe leftovers of a longer previous line */
    }
    buf[0] = '\r';
    memcpy(buf + 1, line, len);
    memset(buf + 1 + len, ' ', pad);
    if (pad > 0U) {
        buf[1 + len + pad] = '\r';
        memcpy(buf + 2 + len + pad, line, len);
        /* the second copy leaves the cursor right after the text */
        (void)fwrite(buf, 1U, 2U + len + pad + len, stderr);
    } else {
        (void)fwrite(buf, 1U, 1U + len, stderr);
    }
    (void)fflush(stderr);
    g_drawn = 1;
    g_drawn_len = len;
    g_last_draw = now;
}

void cli_progress_begin(const char *label, uint64_t total_bytes) {
    double now;

    if (g_timing) {
        (void)cli_progress_end(0);
    }
    now = now_seconds();
    g_timing = 1;
    g_start = now;
    g_active = 0;
    if (!progress_enabled()) {
        return;
    }
    (void)snprintf(g_label, sizeof(g_label), "%s", (label != NULL) ? label : "");
    g_total = total_bytes;
    g_done = 0U;
    g_last_draw = now;
    g_sample_t = now;
    g_sample_done = 0U;
    g_rate = -1.0;
    g_drawn = 0;
    g_drawn_len = 0U;
    g_active = 1;
}

void cli_progress_set_label(const char *label) {
    if (g_active) {
        (void)snprintf(g_label, sizeof(g_label), "%s", (label != NULL) ? label : "");
    }
}

void cli_progress_update(uint64_t done_bytes) {
    double now;

    if (!g_active) {
        return;
    }
    g_done = done_bytes;
    now = now_seconds();
    if ((now - g_last_draw) >= PROGRESS_REDRAW_S) {
        draw(now);
    }
}

double cli_progress_end(int ok) {
    double elapsed;

    if (!g_timing) {
        return 0.0;
    }
    elapsed = now_seconds() - g_start;
    if (g_active) {
        if (ok) {
            if (g_total > 0U) {
                g_done = g_total;
            }
            draw(now_seconds());
        }
        erase_line();
    }
    g_active = 0;
    g_timing = 0;
    return elapsed;
}

void cli_progress_clear_line(void) {
    if (g_active) {
        erase_line();
        /* Draw again at the next update, not immediately after the message. */
        g_last_draw = now_seconds();
    }
}

/* ---- Self-test --------------------------------------------------------- */

static int check_line(int width, const char *label, uint64_t done, uint64_t total, double rate,
                      double eta, const char *expect) {
    char line[PROGRESS_LINE_MAX];
    size_t n = cli_progress_format(line, sizeof(line), width, label, done, total, rate, eta);

    if ((n != strlen(line)) || (n > (size_t)(width - 1)) ||
        ((expect != NULL) && (strcmp(line, expect) != 0))) {
        fprintf(stderr, "progress self-test FAIL (width %d): got '%s'%s%s%s\n", width, line,
                (expect != NULL) ? ", expected '" : "", (expect != NULL) ? expect : "",
                (expect != NULL) ? "'" : "");
        return 1;
    }
    return 0;
}

static int check_text(const char *got, const char *want) {
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "progress self-test FAIL: got '%s', expected '%s'\n", got, want);
        return 1;
    }
    return 0;
}

int cli_progress_self_test(void) {
    char s[256];
    int bad = 0;
    int w;

    cli_progress_format_bytes(s, sizeof(s), 0U);
    bad |= check_text(s, "0 B");
    cli_progress_format_bytes(s, sizeof(s), 1023U);
    bad |= check_text(s, "1023 B");
    cli_progress_format_bytes(s, sizeof(s), 1536U);
    bad |= check_text(s, "1.5 KB");
    cli_progress_format_bytes(s, sizeof(s), 136U * 1024U);
    bad |= check_text(s, "136 KB");
    cli_progress_format_bytes(s, sizeof(s), (uint64_t)3 * 1024U * 1024U + 524288U);
    bad |= check_text(s, "3.5 MB");
    cli_progress_format_time(s, sizeof(s), 14.0);
    bad |= check_text(s, "0:14");
    cli_progress_format_time(s, sizeof(s), 754.0);
    bad |= check_text(s, "12:34");
    cli_progress_format_time(s, sizeof(s), 3723.0);
    bad |= check_text(s, "1:02:03");
    cli_progress_format_time(s, sizeof(s), -1.0);
    bad |= check_text(s, "--:--");

    bad |= check_line(80, "HELLO.TXT", 136U * 1024U, 300U * 1024U, 11.3 * 1024.0, 14.0,
                      "HELLO.TXT  [#######.........]   45%   136 KB /  300 KB  11.3 KB/s     0:14 left");
    /* Unknown rate: no number, "--:--" instead of a time. */
    bad |= check_line(80, "A.BIN", 0U, 1000U, -1.0, -1.0,
                      "A.BIN  [....................]    0%      0 B /  1000 B         --    --:-- left");
    bad |= check_line(80, "A.BIN", 1000U, 1000U, 500.0, 0.0,
                      "A.BIN  [####################]  100%   1000 B /  1000 B    500 B/s     0:00 left");
    /* Narrower terminals drop details, never exceed width-1, always keep the percentage. */
    bad |= check_line(60, "HELLO.TXT", 150U, 300U, 100.0, 1.0,
                      "HELLO.TXT  [##########...........]   50%    150 B /   300 B");
    bad |= check_line(40, "HELLO.TXT", 150U, 300U, 100.0, 1.0, "HELLO.TXT  [##########..........]   50%");
    bad |= check_line(24, "HELLO.TXT", 150U, 300U, 100.0, 1.0, "HELLO.TXT   50%");
    bad |= check_line(20, "VERYLONGFILENAME.TXT", 150U, 300U, 100.0, 1.0, "VERYLO....TXT   50%");
    /* Bar and the text after it keep their position whatever percentage, rate or time is shown. */
    {
        static const struct { uint64_t done; double rate; double eta; } f[] = {
            { 0U, -1.0, -1.0 }, { 650U, 20.0, 99.0 }, { 680U, 99999.0, 5.0 }, { 960U, 1500000.0, 3700.0 },
            { 999U, 1.0, 0.0 }, { 1000U, 12.5, 359000.0 }
        };
        char ref[PROGRESS_LINE_MAX];
        size_t k;
        int widths[4] = { 80, 60, 40, 120 };
        size_t wi;

        for (wi = 0U; wi < 4U; ++wi) {
            (void)cli_progress_format(ref, sizeof(ref), widths[wi], "HELLO.TXT", f[0].done, 1000U, f[0].rate, f[0].eta);
            for (k = 1U; k < (sizeof(f) / sizeof(f[0])); ++k) {
                char cur[PROGRESS_LINE_MAX];
                (void)cli_progress_format(cur, sizeof(cur), widths[wi], "HELLO.TXT", f[k].done, 1000U, f[k].rate, f[k].eta);
                if ((strchr(cur, ']') == NULL) || ((strchr(cur, ']') - cur) != (strchr(ref, ']') - ref)) ||
                    (strchr(cur, '[') - cur != strchr(ref, '[') - ref) ||
                    ((widths[wi] >= 60) && (strlen(cur) != strlen(ref)))) {
                    fprintf(stderr, "progress self-test FAIL: bar moves at width %d: '%s' vs '%s'\n",
                            widths[wi], ref, cur);
                    bad = 1;
                }
            }
        }
    }
    /* Result line text. */
    cli_progress_format_result(s, sizeof(s), 307200U, 0.4);
    bad |= check_text(s, "300 KB");
    cli_progress_format_result(s, sizeof(s), 307200U, 26.0);
    bad |= check_text(s, "300 KB in 26 s, 11.5 KB/s");
    cli_progress_format_duration(s, sizeof(s), 125.0);
    bad |= check_text(s, "2 min 5 s");
    cli_progress_format_bytes(s, sizeof(s), 1004U * 1024U);
    bad |= check_text(s, "1.0 MB");
    cli_progress_format_bytes(s, sizeof(s), 999U * 1024U);
    bad |= check_text(s, "999 KB");
    /* Unknown total: bytes and rate, no bar. */
    bad |= check_line(80, "STREAM.BIN", 2048U, 0U, 1024.0, -1.0, "STREAM.BIN   2.0 KB   1.0 KB/s");
    bad |= check_line(16 + 4, "STREAM.BIN", 2048U, 0U, 1024.0, -1.0, NULL);
    /* Every width from tiny to huge stays within width-1 characters. */
    for (w = 20; w <= 300; ++w) {
        bad |= check_line(w, "AVERYLONGREMOTEFILENAME-WITH-EXTENSION.DAT", 12345U, 99999U, 321.0, 270.0, NULL);
        bad |= check_line(w, "X", 7U, 0U, -1.0, -1.0, NULL);
    }
    return bad;
}
