/* cleanroom/desktop/server_status.c - message helpers of opensvr (see server_status.h). */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "server_status.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SRVMSG_MAX_PATH_SHOWN 44U

static void put(char *out, size_t cap, const char *s) {
    if (cap == 0U) {
        return;
    }
    (void)snprintf(out, cap, "%s", s);
}

void srvmsg_short_path(const char *path, char *out, size_t cap) {
    const char *home;
    char tmp[1024];
    size_t len;

    if ((out == NULL) || (cap == 0U)) {
        return;
    }
    out[0] = '\0';
    if (path == NULL) {
        return;
    }
#if defined(_WIN32)
    home = getenv("USERPROFILE");
#else
    home = getenv("HOME");
#endif
    put(tmp, sizeof(tmp), path);
    if ((home != NULL) && (home[0] != '\0') && (strcmp(home, "/") != 0)) {
        size_t hl = strlen(home);
        while ((hl > 1U) && ((home[hl - 1U] == '/') || (home[hl - 1U] == '\\'))) {
            hl -= 1U;
        }
        if ((strncmp(path, home, hl) == 0) &&
            ((path[hl] == '/') || (path[hl] == '\\') || (path[hl] == '\0'))) {
            (void)snprintf(tmp, sizeof(tmp), "~%s", &path[hl]);
        }
    }
    len = strlen(tmp);
    if (len > SRVMSG_MAX_PATH_SHOWN) {
        /* Keep the tail, starting at a path separator when there is one. */
        const char *tail = &tmp[len - (SRVMSG_MAX_PATH_SHOWN - 4U)];
        const char *sep = tail;
        while ((*sep != '\0') && (*sep != '/') && (*sep != '\\')) {
            ++sep;
        }
        if (*sep != '\0') {
            tail = sep;
        }
        (void)snprintf(out, cap, "...%s", tail);
        return;
    }
    put(out, cap, tmp);
}

void srvmsg_format_size(uint64_t bytes, char *out, size_t cap) {
    if (bytes < 1024ULL) {
        (void)snprintf(out, cap, "%lu B", (unsigned long)bytes);
    } else if (((bytes + 512ULL) / 1024ULL) < 1024ULL) {
        (void)snprintf(out, cap, "%lu KB", (unsigned long)((bytes + 512ULL) / 1024ULL));
    } else if (bytes < (1024ULL * 1024ULL * 1024ULL)) {
        double mb = (double)bytes / (1024.0 * 1024.0);
        (void)snprintf(out, cap, "%.1f MB", mb);
    } else {
        double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
        (void)snprintf(out, cap, "%.1f GB", gb);
    }
}

void srvmsg_format_duration(uint64_t seconds, char *out, size_t cap) {
    unsigned long s = (unsigned long)seconds;
    if (s < 60UL) {
        (void)snprintf(out, cap, "%lu s", s);
    } else if (s < 3600UL) {
        if ((s % 60UL) == 0UL) {
            (void)snprintf(out, cap, "%lu min", s / 60UL);
        } else {
            (void)snprintf(out, cap, "%lu min %lu s", s / 60UL, s % 60UL);
        }
    } else {
        unsigned long mins = (s % 3600UL) / 60UL;
        if (mins == 0UL) {
            (void)snprintf(out, cap, "%lu h", s / 3600UL);
        } else {
            (void)snprintf(out, cap, "%lu h %lu min", s / 3600UL, mins);
        }
    }
}

void srvmsg_timestamp(char *out, size_t cap) {
    time_t now = time(NULL);
    struct tm tmv;
    int ok = 0;
    if ((out == NULL) || (cap == 0U)) {
        return;
    }
#if defined(_WIN32)
    ok = (localtime_s(&tmv, &now) == 0);
#else
    ok = (localtime_r(&now, &tmv) != NULL);
#endif
    if (!ok) {
        put(out, cap, "--:--:--");
        return;
    }
    (void)snprintf(out, cap, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

void srvmsg_format_stop_line(
    uint64_t seconds,
    unsigned long sessions,
    uint64_t bytes_read,
    uint64_t bytes_written,
    char *out,
    size_t cap
) {
    char dur[32];
    char rd[32];
    char wr[32];
    srvmsg_format_duration(seconds, dur, sizeof(dur));
    if (sessions == 0UL) {
        (void)snprintf(out, cap, "Stopped after %s - no DOS PC connected", dur);
        return;
    }
    srvmsg_format_size(bytes_read, rd, sizeof(rd));
    srvmsg_format_size(bytes_written, wr, sizeof(wr));
    (void)snprintf(out, cap, "Stopped after %s - %lu session%s, %s read, %s written",
                   dur, sessions, (sessions == 1UL) ? "" : "s", rd, wr);
}
