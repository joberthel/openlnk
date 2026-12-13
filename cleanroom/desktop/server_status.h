/* cleanroom/desktop/server_status.h
 *
 * Small formatting helpers for the messages opensvr prints while it runs:
 * short paths, sizes, durations, clock times and the final "Stopped" line.
 */
#ifndef OPENLNK_DESKTOP_SERVER_STATUS_H
#define OPENLNK_DESKTOP_SERVER_STATUS_H

#include <stddef.h>
#include <stdint.h>

/* Shortens a path for display: the home folder becomes "~" and a very long path
 * keeps only its last part behind "...". Always NUL-terminates. */
void srvmsg_short_path(const char *path, char *out, size_t cap);

/* "512 B", "340 KB", "2.1 MB", "31.3 MB", "1.2 GB" (powers of 1024). */
void srvmsg_format_size(uint64_t bytes, char *out, size_t cap);

/* "12 s", "4 min 10 s", "1 h 12 min". */
void srvmsg_format_duration(uint64_t seconds, char *out, size_t cap);

/* Local time of day as "HH:MM:SS" (cap >= 9). */
void srvmsg_timestamp(char *out, size_t cap);

/* "Stopped after 1 h 12 min - 3 sessions, 2.1 MB read, 340 KB written"
 * or "Stopped after 12 s - no DOS PC connected". */
void srvmsg_format_stop_line(
    uint64_t seconds,
    unsigned long sessions,
    uint64_t bytes_read,
    uint64_t bytes_written,
    char *out,
    size_t cap
);

#endif /* OPENLNK_DESKTOP_SERVER_STATUS_H */
