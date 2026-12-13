/* cleanroom/desktop/client_view.c - see client_view.h */
#include "client_view.h"
#include "cli_progress.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- tiny string builder -------------------------------------------------- */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int oom;
} sb_t;

static void sb_printf(sb_t *sb, const char *fmt, ...) {
    va_list ap;
    int n;
    char *nb;

    if (sb->oom) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        sb->oom = 1;
        return;
    }
    if ((sb->len + (size_t)n + 1U) > sb->cap) {
        size_t ncap = (sb->cap == 0U) ? 256U : sb->cap;
        while (ncap < (sb->len + (size_t)n + 1U)) {
            ncap *= 2U;
        }
        nb = (char *)realloc(sb->buf, ncap);
        if (nb == NULL) {
            sb->oom = 1;
            return;
        }
        sb->buf = nb;
        sb->cap = ncap;
    }
    va_start(ap, fmt);
    (void)vsnprintf(&sb->buf[sb->len], sb->cap - sb->len, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
}

static char *sb_finish(sb_t *sb) {
    if (sb->oom) {
        free(sb->buf);
        return NULL;
    }
    if (sb->buf == NULL) {
        sb->buf = (char *)calloc(1U, 1U);
    }
    return sb->buf;
}

/* ---- list ------------------------------------------------------------------ */
void view_list_free(view_list_t *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0U;
    list->cap = 0U;
}

int view_list_add(view_list_t *list, const view_entry_t *e) {
    if (list->count == list->cap) {
        size_t ncap = (list->cap == 0U) ? 32U : (list->cap * 2U);
        view_entry_t *n = (view_entry_t *)realloc(list->items, ncap * sizeof(*n));
        if (n == NULL) {
            return -1;
        }
        list->items = n;
        list->cap = ncap;
    }
    list->items[list->count++] = *e;
    return 0;
}

static int cmp_entries(const void *pa, const void *pb) {
    const view_entry_t *a = (const view_entry_t *)pa;
    const view_entry_t *b = (const view_entry_t *)pb;
    if (a->is_dir != b->is_dir) {
        return a->is_dir ? -1 : 1;
    }
    return strcmp(a->name, b->name);
}

void view_list_sort(view_list_t *list) {
    if (list->count > 1U) {
        qsort(list->items, list->count, sizeof(list->items[0]), cmp_entries);
    }
}

void view_entry_set_dos_time(view_entry_t *e, uint16_t dos_date, uint16_t dos_time) {
    e->year = 1980U + (unsigned int)((dos_date >> 9U) & 0x7FU);
    e->month = (unsigned int)((dos_date >> 5U) & 0x0FU);
    e->day = (unsigned int)(dos_date & 0x1FU);
    e->hour = (unsigned int)((dos_time >> 11U) & 0x1FU);
    e->minute = (unsigned int)((dos_time >> 5U) & 0x3FU);
}

/* ---- small formatters -------------------------------------------------------- */
void view_format_size(char *out, size_t cap, uint64_t bytes, int exact) {
    if (exact) {
        (void)snprintf(out, cap, "%llu", (unsigned long long)bytes);
    } else {
        cli_progress_format_bytes(out, cap, bytes);
    }
}

void view_format_date(char *out, size_t cap, const view_entry_t *e) {
    if ((e->month < 1U) || (e->month > 12U) || (e->day < 1U) || (e->day > 31U) ||
        (e->hour > 23U) || (e->minute > 59U)) {
        (void)snprintf(out, cap, "-");
        return;
    }
    (void)snprintf(out, cap, "%04u-%02u-%02u %02u:%02u", e->year, e->month, e->day, e->hour, e->minute);
}

void view_format_attrs(char *out, size_t cap, unsigned int attr) {
    if (cap < 4U) {
        if (cap > 0U) {
            out[0] = '\0';
        }
        return;
    }
    out[0] = ((attr & VIEW_ATTR_READONLY) != 0U) ? 'R' : '-';
    out[1] = ((attr & VIEW_ATTR_HIDDEN) != 0U) ? 'H' : '-';
    out[2] = ((attr & VIEW_ATTR_SYSTEM) != 0U) ? 'S' : '-';
    out[3] = '\0';
}

const char *view_plural(unsigned long n, const char *singular, const char *plural) {
    return (n == 1UL) ? singular : plural;
}

/* ---- ls ------------------------------------------------------------------------ */
char *view_listing(const view_list_t *list, const view_ls_opts_t *opts) {
    sb_t sb = { NULL, 0U, 0U, 0 };
    view_list_t sorted = { NULL, 0U, 0U };
    size_t i;
    size_t name_w = 4U;
    size_t size_w = 5U; /* "<DIR>" */
    unsigned long files = 0UL, folders = 0UL;
    uint64_t total = 0U;
    char tmp[48];
    char date[24];
    char flags[8];

    if (list->count > 0U) {
        sorted.items = (view_entry_t *)malloc(list->count * sizeof(view_entry_t));
        if (sorted.items == NULL) {
            return NULL;
        }
        memcpy(sorted.items, list->items, list->count * sizeof(view_entry_t));
        sorted.count = list->count;
        sorted.cap = list->count;
        view_list_sort(&sorted);
    }

    for (i = 0U; i < sorted.count; ++i) {
        const view_entry_t *e = &sorted.items[i];
        size_t l = strlen(e->name);
        if (l > name_w) {
            name_w = l;
        }
        if (e->is_dir) {
            folders++;
        } else {
            files++;
            total += e->size;
            view_format_size(tmp, sizeof(tmp), e->size, opts->exact_bytes);
            if (strlen(tmp) > size_w) {
                size_w = strlen(tmp);
            }
        }
    }

    sb_printf(&sb, "%s", opts->path);
    if ((opts->label != NULL) && (opts->label[0] != '\0')) {
        sb_printf(&sb, "  (label %s)", opts->label);
    }
    sb_printf(&sb, "\n\n");

    for (i = 0U; i < sorted.count; ++i) {
        const view_entry_t *e = &sorted.items[i];
        if (e->is_dir) {
            (void)snprintf(tmp, sizeof(tmp), "<DIR>");
        } else {
            view_format_size(tmp, sizeof(tmp), e->size, opts->exact_bytes);
        }
        view_format_date(date, sizeof(date), e);
        sb_printf(&sb, "  %-*s  %*s  ", (int)name_w, e->name, (int)size_w, tmp);
        if (opts->show_attrs) {
            view_format_attrs(flags, sizeof(flags), e->attr);
            if (strcmp(flags, "---") == 0) {
                sb_printf(&sb, "%s\n", date); /* nothing special: keep the line calm */
            } else {
                sb_printf(&sb, "%-16s  %s\n", date, flags);
            }
        } else {
            sb_printf(&sb, "%s\n", date);
        }
    }
    if (sorted.count > 0U) {
        sb_printf(&sb, "\n");
    }

    sb_printf(&sb, "%lu %s", files, view_plural(files, "file", "files"));
    if (files > 0UL) {
        if (opts->exact_bytes) {
            sb_printf(&sb, " (%llu %s)", (unsigned long long)total,
                      view_plural((unsigned long)total, "byte", "bytes"));
        } else {
            view_format_size(tmp, sizeof(tmp), total, 0);
            sb_printf(&sb, " (%s)", tmp);
        }
    }
    sb_printf(&sb, ", %lu %s\n", folders, view_plural(folders, "folder", "folders"));

    free(sorted.items);
    return sb_finish(&sb);
}

/* ---- info ---------------------------------------------------------------------- */
char *view_info(const view_info_t *info, int details) {
    sb_t sb = { NULL, 0U, 0U, 0 };
    size_t i;
    char tmp[48];

    sb_printf(&sb, "Connected to the DOS PC on %s at %lu baud\n", info->link, info->baud);
    sb_printf(&sb, "Drives:\n");
    if (info->drive_count == 0U) {
        sb_printf(&sb, "  (none)\n");
    }
    for (i = 0U; i < info->drive_count; ++i) {
        const view_drive_t *d = &info->drives[i];
        sb_printf(&sb, "  %c:", d->letter);
        if (!d->ready) {
            if (d->problem[0] != '\0') {
                sb_printf(&sb, "  unreadable (%s)\n", d->problem);
            } else {
                sb_printf(&sb, "  not ready\n");
            }
            continue;
        }
        view_format_size(tmp, sizeof(tmp), d->total_bytes, 0);
        sb_printf(&sb, "  %s", tmp);
        if (d->fat_bits != 0) {
            sb_printf(&sb, "  FAT%d", d->fat_bits);
        }
        if (d->label[0] != '\0') {
            sb_printf(&sb, "  label %s", d->label);
        }
        if (d->read_only) {
            sb_printf(&sb, "  read-only");
        }
        if (d->free_bytes >= 0) {
            view_format_size(tmp, sizeof(tmp), (uint64_t)d->free_bytes, 0);
            sb_printf(&sb, "  (%s free)", tmp);
        }
        sb_printf(&sb, "\n");
    }

    if (details) {
        sb_printf(&sb, "\nDetails:\n");
        sb_printf(&sb, "  Server: DOS %u.%02u, protocol %u.%u, id 0x%08lX, largest block %u bytes\n",
                  info->dos_major, info->dos_minor, info->proto_major, info->proto_minor,
                  (unsigned long)info->server_id, info->max_block);
        for (i = 0U; i < info->drive_count; ++i) {
            const view_drive_t *d = &info->drives[i];
            sb_printf(&sb, "  %c: unit %u, slot %u, attributes 0x%04X\n", d->letter, d->unit, d->slot, d->attr);
            if (!d->ready) {
                continue;
            }
            sb_printf(&sb, "      sector size %u bytes, %u %s per cluster (%u bytes)\n",
                      d->sector_size, d->sectors_per_cluster,
                      view_plural(d->sectors_per_cluster, "sector", "sectors"),
                      d->sector_size * d->sectors_per_cluster);
            sb_printf(&sb, "      %u sectors in total, %u reserved, %u FATs of %u sectors, %u root entries\n",
                      (unsigned int)d->total_sectors, d->reserved_sectors, d->num_fats,
                      d->sectors_per_fat, d->root_entries);
            sb_printf(&sb, "      media ID 0x%02X", d->media_id);
            if (d->has_serial) {
                sb_printf(&sb, ", serial %08lX", (unsigned long)d->serial);
            }
            sb_printf(&sb, "\n");
        }
    }
    return sb_finish(&sb);
}

/* ---- FAT free space ---------------------------------------------------------------- */
int64_t view_fat_free_clusters(const uint8_t *fat, size_t fat_len, int is_fat12, uint32_t max_cluster) {
    uint32_t c;
    int64_t n = 0;

    for (c = 2U; c <= max_cluster; ++c) {
        uint32_t v;
        if (is_fat12) {
            size_t off = ((size_t)c * 3U) / 2U;
            if ((off + 1U) >= fat_len) {
                return -1;
            }
            v = (uint32_t)fat[off] | ((uint32_t)fat[off + 1U] << 8U);
            v = ((c & 1U) != 0U) ? (v >> 4U) : (v & 0x0FFFU);
        } else {
            size_t off = (size_t)c * 2U;
            if ((off + 1U) >= fat_len) {
                return -1;
            }
            v = (uint32_t)fat[off] | ((uint32_t)fat[off + 1U] << 8U);
        }
        if (v == 0U) {
            n++;
        }
    }
    return n;
}

/* ---- self-test ----------------------------------------------------------------------- */
static int vt_fail(const char *what, const char *got) {
    fprintf(stderr, "client_view self-test failed: %s\n--- got ---\n%s\n", what, (got != NULL) ? got : "(null)");
    return 1;
}

static view_entry_t vt_entry(const char *name, int is_dir, unsigned int attr, uint32_t size, unsigned int mo) {
    view_entry_t e;
    memset(&e, 0, sizeof(e));
    strncpy(e.name, name, sizeof(e.name) - 1U);
    e.is_dir = is_dir;
    e.attr = attr | (is_dir ? VIEW_ATTR_DIR : 0U);
    e.size = size;
    e.year = 2026U;
    e.month = mo;
    e.day = 3U;
    e.hour = 9U;
    e.minute = 5U;
    return e;
}

int view_self_test(void) {
    char buf[64];
    char *s;
    view_list_t l = { NULL, 0U, 0U };
    view_entry_t e;
    view_ls_opts_t o;
    uint8_t fat[16];
    view_drive_t d;
    view_info_t inf;
    int rc = 0;

    /* sizes, plural */
    view_format_size(buf, sizeof(buf), 0U, 0);
    if (strcmp(buf, "0 B") != 0) { return vt_fail("size 0", buf); }
    view_format_size(buf, sizeof(buf), 1234U, 0);
    if (strcmp(buf, "1.2 KB") != 0) { return vt_fail("size 1234", buf); }
    view_format_size(buf, sizeof(buf), 31565209U, 0);
    if (strcmp(buf, "30.1 MB") != 0) { return vt_fail("size 30.1 MB", buf); }
    view_format_size(buf, sizeof(buf), 1234U, 1);
    if (strcmp(buf, "1234") != 0) { return vt_fail("exact size", buf); }
    if ((strcmp(view_plural(1UL, "file", "files"), "file") != 0) ||
        (strcmp(view_plural(0UL, "file", "files"), "files") != 0)) {
        return vt_fail("plural", "");
    }

    /* date and attributes */
    e = vt_entry("A.TXT", 0, 0U, 1U, 12U);
    view_format_date(buf, sizeof(buf), &e);
    if (strcmp(buf, "2026-12-03 09:05") != 0) { return vt_fail("date", buf); }
    view_entry_set_dos_time(&e, (uint16_t)(((2026U - 1980U) << 9U) | (12U << 5U) | 13U), (uint16_t)((11U << 11U) | (25U << 5U)));
    view_format_date(buf, sizeof(buf), &e);
    if (strcmp(buf, "2026-12-13 11:25") != 0) { return vt_fail("dos date", buf); }
    e.month = 0U;
    view_format_date(buf, sizeof(buf), &e);
    if (strcmp(buf, "-") != 0) { return vt_fail("empty date", buf); }
    e.month = 5U; e.hour = 24U;
    view_format_date(buf, sizeof(buf), &e);
    if (strcmp(buf, "-") != 0) { return vt_fail("bad hour", buf); }
    e.hour = 1U; e.minute = 60U;
    view_format_date(buf, sizeof(buf), &e);
    if (strcmp(buf, "-") != 0) { return vt_fail("bad minute", buf); }
    view_format_attrs(buf, sizeof(buf), VIEW_ATTR_HIDDEN | VIEW_ATTR_READONLY);
    if (strcmp(buf, "RH-") != 0) { return vt_fail("attrs", buf); }

    /* listing: folders first, sorted, aligned, long name widens the column */
    o.path = "C:\\GAMES";
    o.label = "MYSHARE";
    o.exact_bytes = 0;
    o.show_attrs = 0;
    e = vt_entry("ZETA.TXT", 0, 0U, 12700U, 1U);
    (void)view_list_add(&l, &e);
    e = vt_entry("BETA", 1, 0U, 0U, 2U);
    (void)view_list_add(&l, &e);
    e = vt_entry("ALPHA.DAT", 0, VIEW_ATTR_HIDDEN, 5U, 3U);
    (void)view_list_add(&l, &e);
    e = vt_entry("LONGNAME.EXT", 0, 0U, 1048576U, 4U);
    (void)view_list_add(&l, &e);
    s = view_listing(&l, &o);
    if (s == NULL) { view_list_free(&l); return vt_fail("listing null", NULL); }
    if (strstr(s, "C:\\GAMES  (label MYSHARE)\n\n  BETA            <DIR>  2026-02-03 09:05\n  ALPHA.DAT         5 B  2026-03-03 09:05\n") == NULL) {
        rc = vt_fail("listing folder first/alignment", s);
    } else if (strstr(s, "  LONGNAME.EXT   1.0 MB  2026-04-03 09:05\n  ZETA.TXT      12.4 KB  2026-01-03 09:05\n") == NULL) {
        rc = vt_fail("listing sorted files and sizes", s);
    } else if (strstr(s, "\n\n3 files (1.0 MB), 1 folder\n") == NULL) {
        rc = vt_fail("listing footer", s);
    }
    free(s);
    if (rc != 0) { view_list_free(&l); return rc; }

    /* exact bytes and attribute column */
    o.exact_bytes = 1;
    o.show_attrs = 1;
    s = view_listing(&l, &o);
    if ((s == NULL) || (strstr(s, "  ALPHA.DAT           5  2026-03-03 09:05  -H-\n") == NULL) ||
        (strstr(s, "3 files (1061281 bytes), 1 folder\n") == NULL)) {
        rc = vt_fail("listing exact bytes", s);
    }
    free(s);
    view_list_free(&l);
    if (rc != 0) { return rc; }

    /* singular / empty */
    e = vt_entry("ONE.TXT", 0, 0U, 1U, 5U);
    (void)view_list_add(&l, &e);
    o.exact_bytes = 1;
    o.show_attrs = 0;
    o.label = NULL;
    s = view_listing(&l, &o);
    if ((s == NULL) || (strstr(s, "1 file (1 byte), 0 folders\n") == NULL)) {
        rc = vt_fail("singular footer", s);
    }
    free(s);
    view_list_free(&l);
    if (rc != 0) { return rc; }
    s = view_listing(&l, &o);
    if ((s == NULL) || (strcmp(s, "C:\\GAMES\n\n0 files, 0 folders\n") != 0)) {
        rc = vt_fail("empty folder", s);
    }
    free(s);
    if (rc != 0) { return rc; }

    /* free clusters: FAT16 and FAT12 */
    memset(fat, 0, sizeof(fat));
    fat[4] = 0xFFU; fat[5] = 0xFFU;          /* cluster 2 used */
    if (view_fat_free_clusters(fat, sizeof(fat), 0, 5U) != 3) { return vt_fail("fat16 free", ""); }
    if (view_fat_free_clusters(fat, sizeof(fat), 0, 9U) != -1) { return vt_fail("fat16 short", ""); }
    memset(fat, 0, sizeof(fat));
    fat[3] = 0xFFU; fat[4] = 0x0FU;          /* clusters 2 (0xFFF) and 3 high nibble... cluster 2 at off 3: low 12 bits */
    if (view_fat_free_clusters(fat, sizeof(fat), 1, 4U) != 2) { return vt_fail("fat12 free", ""); }

    /* info */
    memset(&d, 0, sizeof(d));
    d.letter = 'C'; d.ready = 1; d.total_bytes = 33554432U; d.fat_bits = 16;
    strcpy(d.label, "MYSHARE"); d.free_bytes = 12897484; d.sector_size = 512U;
    d.sectors_per_cluster = 8U; d.media_id = 0xF8U;
    memset(&inf, 0, sizeof(inf));
    inf.link = "/dev/ttyUSB0"; inf.baud = 115200UL; inf.drives = &d; inf.drive_count = 1U;
    s = view_info(&inf, 0);
    if ((s == NULL) || (strstr(s, "Connected to the DOS PC on /dev/ttyUSB0 at 115200 baud\nDrives:\n  C:  32.0 MB  FAT16  label MYSHARE  (12.3 MB free)\n") == NULL) ||
        (strstr(s, "BPB") != NULL) || (strstr(s, "Details") != NULL)) {
        rc = vt_fail("info summary", s);
    }
    free(s);
    s = view_info(&inf, 1);
    if ((s == NULL) || (strstr(s, "\nDetails:\n") == NULL) || (strstr(s, "media ID 0xF8") == NULL)) {
        rc = vt_fail("info details", s);
    }
    free(s);
    d.ready = 0;
    s = view_info(&inf, 0);
    if ((s == NULL) || (strstr(s, "  C:  not ready\n") == NULL)) {
        rc = vt_fail("info not ready", s);
    }
    free(s);
    strcpy(d.problem, "unsupported format");
    s = view_info(&inf, 0);
    if ((s == NULL) || (strstr(s, "  C:  unreadable (unsupported format)\n") == NULL)) {
        rc = vt_fail("info unreadable", s);
    }
    free(s);
    return rc;
}
