/* cleanroom/desktop/client_view.h
 *
 * Human-readable text for openlnk's `ls` and `info` (one-shot and shell).
 * Everything here is pure formatting: no I/O, no protocol. main_client.c
 * collects the data and hands it over; the functions return malloc'd
 * strings (free() them), which makes them easy to unit-test.
 *
 * ls layout (names left, sizes right-aligned, folders first):
 *
 *   C:\GAMES  (label MYSHARE)
 *
 *     DOOM        <DIR>  1993-12-10 09:30
 *     README.TXT  1.2 KB  1993-12-10 09:31
 *
 *   1 file (1.2 KB), 1 folder
 *
 * "." and ".." are never listed (in the shell as well).
 */
#ifndef OPENLNK_DESKTOP_CLIENT_VIEW_H
#define OPENLNK_DESKTOP_CLIENT_VIEW_H

#include <stddef.h>
#include <stdint.h>

#define VIEW_ATTR_READONLY 0x01U
#define VIEW_ATTR_HIDDEN   0x02U
#define VIEW_ATTR_SYSTEM   0x04U
#define VIEW_ATTR_DIR      0x10U

typedef struct {
    char name[16];
    int is_dir;
    unsigned int attr;
    uint32_t size;
    unsigned int year, month, day, hour, minute; /* month == 0: no date stored */
    /* As stored on the drive; the name above is for display only (OEM bytes show as '?'). */
    uint8_t raw83[11];
    uint16_t cluster;
    uint16_t dos_date, dos_time;
    uint32_t entry_lba;     /* where the entry is stored */
    uint16_t entry_off;
} view_entry_t;

typedef struct {
    view_entry_t *items;
    size_t count;
    size_t cap;
} view_list_t;

void view_list_free(view_list_t *list);
/* Appends a copy of e. Returns 0 on success, -1 if out of memory. */
int view_list_add(view_list_t *list, const view_entry_t *e);
/* Folders first, then files; each group sorted by name. */
void view_list_sort(view_list_t *list);
/* Fills the date fields from the FAT 16-bit date and time words. */
void view_entry_set_dos_time(view_entry_t *e, uint16_t dos_date, uint16_t dos_time);

/* "512 B", "1.2 KB", "30.1 MB" (exact != 0: plain digits, "12700"). */
void view_format_size(char *out, size_t cap, uint64_t bytes, int exact);
/* "2026-12-13 11:25", or "-" when the entry has no date. */
void view_format_date(char *out, size_t cap, const view_entry_t *e);
/* "RHS" with '-' for unset flags, e.g. "-H-". */
void view_format_attrs(char *out, size_t cap, unsigned int attr);
/* "1 file", "3 files". */
const char *view_plural(unsigned long n, const char *singular, const char *plural);

typedef struct {
    const char *path;   /* "C:\GAMES" */
    const char *label;  /* volume label or NULL/"" */
    int exact_bytes;    /* sizes in plain bytes */
    int show_attrs;     /* read-only/hidden/system column */
} view_ls_opts_t;

/* Complete listing text (header, rows, footer), sorting a copy of the list. NULL if out of memory. */
char *view_listing(const view_list_t *list, const view_ls_opts_t *opts);

typedef struct {
    char letter;             /* 'A' + server unit */
    int ready;               /* 0: no medium / cannot be read */
    char problem[32];        /* ready == 0 and set: drive is there but unreadable (reason) */
    int read_only;
    uint64_t total_bytes;
    int fat_bits;            /* 12, 16 or 0 when unknown */
    char label[16];
    int64_t free_bytes;      /* -1: unknown */
    /* details (shown with -v only) */
    unsigned int unit, slot, attr;
    unsigned int sector_size, sectors_per_cluster, reserved_sectors, num_fats, root_entries;
    unsigned int sectors_per_fat, media_id;
    uint32_t total_sectors;
    int has_serial;
    uint32_t serial;
} view_drive_t;

typedef struct {
    const char *link;        /* "/dev/ttyUSB0" or "pipe /tmp/x" */
    unsigned long baud;
    uint32_t server_id;
    unsigned int max_block;
    unsigned int dos_major, dos_minor, proto_major, proto_minor;
    const view_drive_t *drives;
    size_t drive_count;
} view_info_t;

/* Summary text; with details != 0 a labelled "Details" block is appended. */
char *view_info(const view_info_t *info, int details);

/* Counts free clusters (entries equal to 0) among clusters 2..max_cluster of a FAT
 * held in memory. Returns the count, or -1 if the FAT is too short. */
int64_t view_fat_free_clusters(const uint8_t *fat, size_t fat_len, int is_fat12, uint32_t max_cluster);

int view_self_test(void);

#endif /* OPENLNK_DESKTOP_CLIENT_VIEW_H */
