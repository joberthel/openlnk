/* cleanroom/desktop/vfat_dir.c
 *
 * Clean-room Desktop Virtual FAT16 (Read-Write & Read-Only) Directory Backend.
 * Strictly ISO C99 + POSIX.1-2008 / Win32 (MSVC /W4 /WX clean).
 */

#if !defined(_WIN32)
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#endif

#include "vfat_dir.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#else /* POSIX (macOS / Linux) */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#define VFAT_BPS            512U
#define VFAT_ROOT_ENTRIES   512U
#define VFAT_ROOT_SECTORS   ((VFAT_ROOT_ENTRIES * 32U) / VFAT_BPS) /* 32 sectors */
#define VFAT_RESERVED_SECS  1U
#define VFAT_NUM_FATS       2U
#define VFAT_MAX_PATH       1024U
#define VFAT_MAX_DEPTH      16U
#define VFAT_RESCAN_MIN_MS  150ULL

typedef enum {
    VFAT_BACKING_FREE = 0,
    VFAT_BACKING_FILE,
    VFAT_BACKING_DIR
} vfat_backing_kind_t;

typedef struct {
    uint8_t kind;
    uint32_t file_index;     /* Index into drv->backing_files if VFAT_BACKING_FILE */
    uint32_t file_offset;    /* Byte offset within host file */
    uint8_t *dir_bytes;      /* This cluster's slice of the synthesized subdir buffer (VFAT_BACKING_DIR) */
    uint8_t dir_owner;       /* Non-zero on the first cluster of a chain: owns the whole buffer */
} vfat_cluster_backing_t;

typedef struct {
    char host_path[VFAT_MAX_PATH];
    uint32_t size;
} vfat_backing_file_t;

typedef struct {
    uint16_t cluster;
    uint8_t *data;           /* cluster_bytes */
    uint64_t dirty_gen;      /* Monotonic write sequence number */
} vfat_dirty_cluster_t;

/* Identity of a host file as we last saw/wrote it: detects edits behind our back. */
typedef struct {
    bool valid;
    uint64_t size;
    int64_t mtime_s;
    int64_t mtime_ns;
    uint64_t ino;
    uint64_t dev;
} vfat_file_id_t;

typedef struct {
    char dos_path[VFAT_MAX_PATH];   /* Uppercase DOS-relative path, e.g. "SUB/FILE.TXT" */
    char host_path[VFAT_MAX_PATH];  /* Real host path under root_path */
    bool is_dir;
    uint16_t first_cluster;
    uint32_t file_size;
    uint64_t synced_gen;            /* Max dirty_gen at last host write */
    vfat_file_id_t host_id;         /* Host file as of the last sync (regular files only) */
    bool seen_in_walk;
} vfat_tracked_node_t;

struct vfat_dir_drive {
    char root_path[VFAT_MAX_PATH];
    char volume_label[12];
    bool read_only;
    uint32_t volume_serial;

    /* FAT16 Geometry */
    uint8_t spc;
    uint32_t cluster_bytes;
    uint16_t num_clusters;      /* Valid data clusters: 2 .. num_clusters + 1 */
    uint16_t sectors_per_fat;
    uint32_t fat1_lba;
    uint32_t fat2_lba;
    uint32_t root_lba;
    uint32_t data_lba;
    uint32_t total_sectors;
    olnk_drive_info_t info;

    /* Virtual FAT16 Metadata Buffers */
    uint8_t vbr[VFAT_BPS];
    uint8_t *fat1;
    uint8_t *fat2;
    uint8_t root_dir[VFAT_ROOT_SECTORS * VFAT_BPS];

    /* Clean Cluster Backing Map (indexed by cluster 0 .. num_clusters + 1) */
    vfat_cluster_backing_t *backing;
    uint16_t next_alloc_cluster;
    size_t skipped_entries;     /* Host entries that did not fit the data area (this rebuild) */
    uint64_t skipped_bytes;

    vfat_backing_file_t *backing_files;
    size_t backing_file_count;
    size_t backing_file_cap;

    /* Copy-on-Write Dirty Cluster Overlay */
    vfat_dirty_cluster_t *dirty;
    size_t dirty_count;
    size_t dirty_cap;
    uint16_t *sync_owner;       /* cluster -> first cluster of the file it was last synced to */
    uint32_t *sync_pos1;        /* cluster -> 1 + its index in that file's chain (0 = never synced) */
    uint32_t *dirty_idx;        /* cluster -> 1 + index into dirty[] (0 = clean), num_clusters + 2 entries */
    uint64_t write_gen;

    /* Backing file opened for reads; only kept open within one request. */
    FILE *rd_fp;
    uint32_t rd_index;

    /* Tracked Host <-> DOS Mapping for Read-Write Reconciliation */
    vfat_tracked_node_t *tracked;
    size_t tracked_count;
    size_t tracked_cap;
    uint32_t *tracked_hash;     /* open addressing: 1 + index into tracked[], rebuilt lazily */
    size_t tracked_hash_cap;    /* power of two, or 0 when invalid */

    /* Live Host Change Detection */
    uint64_t host_fingerprint;
    uint64_t last_scan_ms;
    bool media_changed_pending;
    bool has_in_flight_writes;
    bool fp_dirty;              /* Sync changed the host since host_fingerprint was taken */
    unsigned long warned_hidden;  /* last "entries hidden" count reported (warn again only on change) */
    unsigned long warned_skipped; /* same for entries that do not fit */
    bool sync_collision;        /* DOS entry skipped this sync: host path occupied/unusable */
};

/* =========================================================================
 * Utility Helpers
 * ========================================================================= */

static uint64_t vfat_now_ms(void) {
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timeval tv;
    (void)gettimeofday(&tv, NULL);
    return ((uint64_t)tv.tv_sec * 1000ULL) + ((uint64_t)tv.tv_usec / 1000ULL);
#endif
}

static bool vfat_join_path(char *dst, size_t dst_cap, const char *dir, const char *name) {
    size_t dlen;
    int n;
    if ((dst == NULL) || (dst_cap == 0U) || (dir == NULL) || (name == NULL)) {
        return false;
    }
    dlen = strlen(dir);
    if ((dlen > 0U) && ((dir[dlen - 1U] == '/') || (dir[dlen - 1U] == '\\'))) {
        n = snprintf(dst, dst_cap, "%s%s", dir, name);
    } else {
        n = snprintf(dst, dst_cap, "%s/%s", dir, name);
    }
    return (n > 0) && ((size_t)n < dst_cap);
}

static bool vfat_path_is_dir(const char *path) {
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if ((path == NULL) || (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad))) {
        return false;
    }
    return (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0UL;
#else
    struct stat st;
    return (path != NULL) && (stat(path, &st) == 0) && S_ISDIR(st.st_mode);
#endif
}

static void vfat_host_mkdir(const char *path) {
#if defined(_WIN32)
    (void)_mkdir(path);
#else
    (void)mkdir(path, 0755);
#endif
}

/* Host path classification that never follows symlinks / reparse points. */
enum {
    VFAT_HOST_NONE = 0,   /* Nothing there */
    VFAT_HOST_DIR = 1,    /* Real directory */
    VFAT_HOST_FILE = 2,   /* Regular file */
    VFAT_HOST_OTHER = 3   /* Symlink, reparse point, device, unknown error */
};

static int vfat_host_kind(const char *path) {
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        DWORD e = GetLastError();
        return ((e == ERROR_FILE_NOT_FOUND) || (e == ERROR_PATH_NOT_FOUND)) ? VFAT_HOST_NONE : VFAT_HOST_OTHER;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0UL) {
        return VFAT_HOST_OTHER;
    }
    return ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0UL) ? VFAT_HOST_DIR : VFAT_HOST_FILE;
#else
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (errno == ENOENT) ? VFAT_HOST_NONE : VFAT_HOST_OTHER;
    }
    if (S_ISDIR(st.st_mode)) {
        return VFAT_HOST_DIR;
    }
    return S_ISREG(st.st_mode) ? VFAT_HOST_FILE : VFAT_HOST_OTHER;
#endif
}

/* Warnings go to the handler installed with vfat_dir_set_warn_handler(), or to stderr. */
static vfat_dir_warn_fn g_warn_handler = NULL;

void vfat_dir_set_warn_handler(vfat_dir_warn_fn fn) {
    g_warn_handler = fn;
}

static void vfat_warn(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (g_warn_handler != NULL) {
        g_warn_handler(msg);
    } else {
        fprintf(stderr, "opensvr: warning: %s\n", msg);
    }
}

/* Warn (stderr) once per path about a DOS entry that cannot be synced because the host
 * path is occupied (symlink, untracked entry) or unusable. Bounded: after 16 distinct paths
 * a single "suppressed" notice is printed and further warnings are dropped. */
static void vfat_warn_collision(const char *host_path) {
    static char seen[16][VFAT_MAX_PATH];
    static unsigned int seen_count = 0U;
    static bool suppressed_notice = false;
    unsigned int i;
    for (i = 0U; i < seen_count; ++i) {
        if (strcmp(seen[i], host_path) == 0) {
            return;
        }
    }
    if (seen_count >= 16U) {
        if (!suppressed_notice) {
            suppressed_notice = true;
            vfat_warn("more files from the DOS PC were not saved because of name clashes in the shared folder; not listing the rest");
        }
        return;
    }
    snprintf(seen[seen_count], VFAT_MAX_PATH, "%s", host_path);
    seen_count += 1U;
    vfat_warn("'%s' from the DOS PC was not saved: a file or link with that name already exists "
              "in the shared folder (the folder's version is shown again)",
              host_path);
}

/* Bounded warning (16 distinct paths, then one notice) for a DOS file that could not be written to the host. */
static void vfat_warn_write_failed(const char *host_path) {
    static char seen[16][VFAT_MAX_PATH];
    static unsigned int seen_count = 0U;
    static bool suppressed_notice = false;
    unsigned int i;
    for (i = 0U; i < seen_count; ++i) {
        if (strcmp(seen[i], host_path) == 0) {
            return;
        }
    }
    if (seen_count >= 16U) {
        if (!suppressed_notice) {
            suppressed_notice = true;
            vfat_warn("more files from the DOS PC could not be saved to the shared folder; not listing the rest");
        }
        return;
    }
    snprintf(seen[seen_count], VFAT_MAX_PATH, "%s", host_path);
    seen_count += 1U;
    vfat_warn("could not save '%s' from the DOS PC to the shared folder", host_path);
}

static FILE *vfat_open_new_tmp(const char *tmp_path) {
#if defined(_WIN32)
    int kind = vfat_host_kind(tmp_path);
    if (kind != VFAT_HOST_NONE) {
        if (kind != VFAT_HOST_FILE) {
            return NULL;
        }
        (void)DeleteFileA(tmp_path);
    }
    return fopen(tmp_path, "wb");
#else
    int fd;
    (void)unlink(tmp_path); /* removes a stale file or a planted symlink itself */
    fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0666);
    if (fd < 0) {
        return NULL;
    }
    {
        FILE *fp = fdopen(fd, "wb");
        if (fp == NULL) {
            close(fd);
        }
        return fp;
    }
#endif
}

static void vfat_host_unlink(const char *path) {
#if defined(_WIN32)
    (void)DeleteFileA(path);
#else
    (void)unlink(path);
#endif
}

static void vfat_host_rmdir(const char *path) {
#if defined(_WIN32)
    (void)_rmdir(path);
#else
    (void)rmdir(path);
#endif
}

static bool vfat_host_rename_replace(const char *tmp_path, const char *host_path) {
#if defined(_WIN32)
    return MoveFileExA(tmp_path, host_path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(tmp_path, host_path) == 0;
#endif
}

static bool vfat_fseek64(FILE *fp, uint64_t offset) {
#if defined(_WIN32)
    return _fseeki64(fp, (__int64)offset, SEEK_SET) == 0;
#else
    return fseeko(fp, (off_t)offset, SEEK_SET) == 0;
#endif
}

#if !defined(_WIN32)
static void vfat_id_from_stat(const struct stat *st, vfat_file_id_t *id) {
    id->valid = true;
    id->size = (uint64_t)st->st_size;
    id->ino = (uint64_t)st->st_ino;
    id->dev = (uint64_t)st->st_dev;
    id->mtime_s = (int64_t)st->st_mtime;
#if defined(__APPLE__)
    id->mtime_ns = (int64_t)st->st_mtimespec.tv_nsec;
#elif defined(_POSIX_C_SOURCE) && (_POSIX_C_SOURCE >= 200809L)
    id->mtime_ns = (int64_t)st->st_mtim.tv_nsec;
#else
    id->mtime_ns = 0;
#endif
}
#endif

static void vfat_file_id_from_path(const char *path, vfat_file_id_t *id) {
    memset(id, 0, sizeof(*id));
#if defined(_WIN32)
    {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
            id->valid = true;
            id->size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
            id->mtime_s = (int64_t)fad.ftLastWriteTime.dwHighDateTime;
            id->mtime_ns = (int64_t)fad.ftLastWriteTime.dwLowDateTime;
        }
    }
#else
    {
        struct stat st;
        if ((lstat(path, &st) == 0) && S_ISREG(st.st_mode)) {
            vfat_id_from_stat(&st, id);
        }
    }
#endif
}

static bool vfat_file_id_equal(const vfat_file_id_t *a, const vfat_file_id_t *b) {
    return a->valid && b->valid && (a->size == b->size) && (a->mtime_s == b->mtime_s) &&
           (a->mtime_ns == b->mtime_ns) && (a->ino == b->ino) && (a->dev == b->dev);
}

static void vfat_copy_str(char *dst, size_t dst_cap, const char *src) {
    size_t len;
    if ((dst == NULL) || (dst_cap == 0U)) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    len = strlen(src);
    if (len >= dst_cap) {
        len = dst_cap - 1U;
    }
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    for (i = 0U; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static bool vfat_is_ignored_host_name(const char *name) {
    size_t len;
    if ((name == NULL) || (name[0] == '\0') || (name[0] == '.')) {
        return true;
    }
    len = strlen(name);
    if ((len > 12U) && (strcmp(&name[len - 12U], ".openlnk.tmp") == 0)) {
        return true;
    }
    return false;
}

static bool vfat_is_valid_dos_char(char c) {
    unsigned char u = (unsigned char)c;
    if (isalnum(u)) {
        return true;
    }
    switch (c) {
        case '_': case '-': case '$': case '!': case '#':
        case '%': case '&': case '(': case ')': case '@':
        case '^': case '{': case '}': case '~':
            return true;
        default:
            return false;
    }
}

static void vfat_time_to_dos(time_t t, uint16_t *out_time, uint16_t *out_date) {
    struct tm *lt = localtime(&t);
    int yr;
    if (lt == NULL) {
        *out_time = 0U;
        *out_date = (uint16_t)((1994U - 1980U) << 9U) | (5U << 5U) | 31U;
        return;
    }
    yr = lt->tm_year + 1900;
    if (yr < 1980) {
        yr = 1980;
    } else if (yr > 2107) {
        yr = 2107;
    }
    *out_date = (uint16_t)(((unsigned int)(yr - 1980) << 9U) |
                           ((unsigned int)(lt->tm_mon + 1) << 5U) |
                           (unsigned int)lt->tm_mday);
    *out_time = (uint16_t)(((unsigned int)lt->tm_hour << 11U) |
                           ((unsigned int)lt->tm_min << 5U) |
                           ((unsigned int)lt->tm_sec >> 1U));
}

static void vfat_format_83_str(const uint8_t name83[11], char out[16]) {
    size_t pos = 0U;
    size_t i;
    size_t base_end = 8U;
    size_t ext_end = 11U;

    while ((base_end > 0U) && (name83[base_end - 1U] == ' ')) {
        base_end -= 1U;
    }
    while ((ext_end > 8U) && (name83[ext_end - 1U] == ' ')) {
        ext_end -= 1U;
    }
    for (i = 0U; i < base_end; ++i) {
        out[pos++] = (char)name83[i];
    }
    if (ext_end > 8U) {
        out[pos++] = '.';
        for (i = 8U; i < ext_end; ++i) {
            out[pos++] = (char)name83[i];
        }
    }
    out[pos] = '\0';
}

static void vfat_make_unique_83(
    const char *host_name,
    uint8_t used_names[][11],
    size_t used_count,
    uint8_t out83[11]
) {
    const char *dot = strrchr(host_name, '.');
    char base[64];
    char ext[16];
    size_t blen = 0U;
    size_t elen = 0U;
    bool lossy = false;
    const char *p;
    size_t i;
    unsigned int suffix;

    if ((dot == host_name) || (dot == NULL)) {
        dot = NULL;
    }

    for (p = host_name; (*p != '\0') && (p != dot); ++p) {
        if (*p == '.') {
            lossy = true;
            continue;
        }
        if (vfat_is_valid_dos_char(*p)) {
            if (blen < sizeof(base) - 1U) {
                base[blen++] = (char)toupper((unsigned char)*p);
            }
        } else {
            lossy = true;
        }
    }
    base[blen] = '\0';
    if (blen == 0U) {
        strcpy(base, "FILE");
        blen = 4U;
        lossy = true;
    }
    if (blen > 8U) {
        lossy = true;
    }

    if (dot != NULL) {
        for (p = dot + 1; *p != '\0'; ++p) {
            if (vfat_is_valid_dos_char(*p)) {
                if (elen < sizeof(ext) - 1U) {
                    ext[elen++] = (char)toupper((unsigned char)*p);
                }
            } else {
                lossy = true;
            }
        }
        if (elen > 3U) {
            lossy = true;
        }
    }
    ext[elen] = '\0';

    /* Try clean 8.3 first if not lossy */
    if (!lossy) {
        bool collision = false;
        memset(out83, ' ', 11U);
        memcpy(&out83[0], base, blen);
        if (elen > 0U) {
            memcpy(&out83[8], ext, elen);
        }
        for (i = 0U; i < used_count; ++i) {
            if (memcmp(used_names[i], out83, 11U) == 0) {
                collision = true;
                break;
            }
        }
        if (!collision) {
            return;
        }
    }

    /* Fallback: BASENA~1.EXT .. ~999 */
    for (suffix = 1U; suffix <= 999U; ++suffix) {
        char tag[8];
        size_t tag_len;
        size_t prefix_len;
        bool collision = false;

        snprintf(tag, sizeof(tag), "~%u", suffix);
        tag_len = strlen(tag);
        prefix_len = (blen > (8U - tag_len)) ? (8U - tag_len) : blen;

        memset(out83, ' ', 11U);
        memcpy(&out83[0], base, prefix_len);
        memcpy(&out83[prefix_len], tag, tag_len);
        if (elen > 0U) {
            memcpy(&out83[8], ext, (elen > 3U) ? 3U : elen);
        }

        for (i = 0U; i < used_count; ++i) {
            if (memcmp(used_names[i], out83, 11U) == 0) {
                collision = true;
                break;
            }
        }
        if (!collision) {
            return;
        }
    }
}

static bool vfat_ieq_n(const char *a, const char *b, size_t n) {
    size_t i;
    for (i = 0U; i < n; ++i) {
        if (toupper((unsigned char)a[i]) != (int)(unsigned char)b[i]) {
            return false;
        }
    }
    return true;
}

/* DOS 8.3 names carry raw OEM bytes. They are mapped to a host name only if they are
 * portable: no control characters, no `" * / : < > ? \\ |`, no leading '.', no Windows
 * device base name (CON, PRN, AUX, NUL, COM1-9, LPT1-9). Bytes >= 0x80 are read as
 * CP437 (US default) and stored as UTF-8 on POSIX hosts; Windows hosts use ANSI APIs, so
 * such names are skipped there. DOS names are assumed to be CP437 (other
 * code pages map the high bytes differently). Host names with non-ASCII characters are not mapped back
 * to OEM bytes: after a rebuild DOS sees an ASCII ~N name (stable, host file untouched). */
#if !defined(_WIN32)
static const uint16_t vfat_cp437_high[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
    0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
    0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
    0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};
#endif

static bool vfat_is_device_name(const char *name) {
    static const char *const fixed[] = {"CON", "PRN", "AUX", "NUL"};
    size_t n = 0U;
    size_t i;
    while ((name[n] != '\0') && (name[n] != '.')) {
        n += 1U;
    }
    for (i = 0U; i < 4U; ++i) {
        if ((n == 3U) && (vfat_ieq_n(name, fixed[i], 3U))) {
            return true;
        }
    }
    if ((n == 4U) && (name[3] >= '1') && (name[3] <= '9') &&
        (vfat_ieq_n(name, "COM", 3U) || vfat_ieq_n(name, "LPT", 3U))) {
        return true;
    }
    return false;
}

/* Convert a formatted 8.3 name to a host file name; false if it must not be synced. */
static bool vfat_dos_to_host_name(const char *dos, char *out, size_t cap) {
    size_t pos = 0U;
    const unsigned char *p;
    if ((dos[0] == '.') || vfat_is_device_name(dos)) {
        return false;
    }
    for (p = (const unsigned char *)dos; *p != '\0'; ++p) {
        unsigned char c = *p;
        if ((c < 0x20U) || (c == 0x7FU) || (strchr("\"*/:<>?\\|", (int)c) != NULL)) {
            return false;
        }
        if (c < 0x80U) {
            if (pos + 1U >= cap) {
                return false;
            }
            out[pos++] = (char)c;
        } else {
#if defined(_WIN32)
            return false;
#else
            uint16_t u = vfat_cp437_high[c - 0x80U];
            if (u < 0x800U) {
                if (pos + 2U >= cap) {
                    return false;
                }
                out[pos++] = (char)(0xC0U | (u >> 6U));
                out[pos++] = (char)(0x80U | (u & 0x3FU));
            } else {
                if (pos + 3U >= cap) {
                    return false;
                }
                out[pos++] = (char)(0xE0U | (u >> 12U));
                out[pos++] = (char)(0x80U | ((u >> 6U) & 0x3FU));
                out[pos++] = (char)(0x80U | (u & 0x3FU));
            }
#endif
        }
    }
    out[pos] = '\0';
    return pos > 0U;
}

/* Bounded warning (like vfat_warn_collision) for a DOS name that is not synced. */
static void vfat_warn_bad_name(const char *dos) {
    static char seen[16][16];
    static unsigned int seen_count = 0U;
    static bool suppressed_notice = false;
    char shown[16];
    unsigned int i;
    size_t k;
    for (k = 0U; (k < 15U) && (dos[k] != '\0'); ++k) {
        unsigned char c = (unsigned char)dos[k];
        shown[k] = ((c >= 0x20U) && (c < 0x7FU)) ? (char)c : '?';
    }
    shown[k] = '\0';
    for (i = 0U; i < seen_count; ++i) {
        if (strcmp(seen[i], shown) == 0) {
            return;
        }
    }
    if (seen_count >= 16U) {
        if (!suppressed_notice) {
            suppressed_notice = true;
            vfat_warn("more DOS file names cannot be saved to the shared folder; not listing the rest");
        }
        return;
    }
    memcpy(seen[seen_count], shown, k + 1U);
    seen_count += 1U;
    vfat_warn("'%s' from the DOS PC was not saved: the name cannot be used on this computer "
              "(reserved name or special character)", shown);
}

static bool vfat_safe_dos_component(const char *comp) {
    if ((comp == NULL) || (comp[0] == '\0')) {
        return false;
    }
    if ((strcmp(comp, ".") == 0) || (strcmp(comp, "..") == 0)) {
        return false;
    }
    if ((strchr(comp, '/') != NULL) || (strchr(comp, '\\') != NULL)) {
        return false;
    }
    return true;
}

/* =========================================================================
 * Host Directory Scan & Fingerprint (Deterministic Sort)
 * ========================================================================= */

typedef struct {
    char name[256];
    char full_path[VFAT_MAX_PATH];
    bool is_dir;
    bool oversize;   /* >= 4 GiB: not representable in FAT16, never exposed or tracked */
    uint32_t size;
    uint64_t real_size; /* only set for oversize entries */
    time_t mtime;
} host_entry_t;

static int cmp_host_entry(const void *a, const void *b) {
    const host_entry_t *ea = (const host_entry_t *)a;
    const host_entry_t *eb = (const host_entry_t *)b;
    return strcmp(ea->name, eb->name);
}

static size_t list_host_dir(const char *dir_path, host_entry_t **out_list) {
    host_entry_t *list = NULL;
    size_t count = 0U;
    size_t cap = 0U;
#if defined(_WIN32)
    char pattern[VFAT_MAX_PATH];
    WIN32_FIND_DATAA wfd;
    HANDLE hfind;

    *out_list = NULL;
    if (!vfat_join_path(pattern, sizeof(pattern), dir_path, "*")) {
        return 0U;
    }
    hfind = FindFirstFileA(pattern, &wfd);
    if (hfind == INVALID_HANDLE_VALUE) {
        return 0U;
    }

    do {
        char child[VFAT_MAX_PATH];
        struct _stat st;
        bool is_dir;

        if (vfat_is_ignored_host_name(wfd.cFileName)) {
            continue;
        }
        if ((wfd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0UL) {
            continue; /* Skip reparse points / symlinks */
        }
        if (!vfat_join_path(child, sizeof(child), dir_path, wfd.cFileName)) {
            continue;
        }
        is_dir = (wfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0UL;
        if (count >= cap) {
            size_t new_cap = (cap == 0U) ? 32U : (cap * 2U);
            host_entry_t *nl = (host_entry_t *)realloc(list, new_cap * sizeof(host_entry_t));
            if (nl == NULL) {
                break;
            }
            list = nl;
            cap = new_cap;
        }

        memset(&list[count], 0, sizeof(host_entry_t));
        vfat_copy_str(list[count].name, sizeof(list[count].name), wfd.cFileName);
        vfat_copy_str(list[count].full_path, sizeof(list[count].full_path), child);
        list[count].is_dir = is_dir;
        if ((!is_dir) && (wfd.nFileSizeHigh != 0UL)) {
            list[count].oversize = true; /* FAT16 does not support >= 4 GiB files */
            list[count].real_size = ((uint64_t)wfd.nFileSizeHigh << 32) | (uint64_t)wfd.nFileSizeLow;
        } else {
            list[count].size = is_dir ? 0UL : (uint32_t)wfd.nFileSizeLow;
        }
        list[count].mtime = (_stat(child, &st) == 0) ? st.st_mtime : (time_t)0;
        count += 1U;
    } while (FindNextFileA(hfind, &wfd) != 0);

    FindClose(hfind);
#else
    DIR *dp;
    struct dirent *de;

    *out_list = NULL;
    dp = opendir(dir_path);
    if (dp == NULL) {
        return 0U;
    }

    while ((de = readdir(dp)) != NULL) {
        char child[VFAT_MAX_PATH];
        struct stat st;

        if (vfat_is_ignored_host_name(de->d_name)) {
            continue;
        }
        if (!vfat_join_path(child, sizeof(child), dir_path, de->d_name)) {
            continue;
        }
        if (lstat(child, &st) != 0) {
            continue;
        }
        if ((!S_ISREG(st.st_mode)) && (!S_ISDIR(st.st_mode))) {
            continue; /* Skip symlinks, FIFOs, sockets, devices */
        }

        if (count >= cap) {
            size_t new_cap = (cap == 0U) ? 32U : (cap * 2U);
            host_entry_t *nl = (host_entry_t *)realloc(list, new_cap * sizeof(host_entry_t));
            if (nl == NULL) {
                break;
            }
            list = nl;
            cap = new_cap;
        }

        memset(&list[count], 0, sizeof(host_entry_t));
        vfat_copy_str(list[count].name, sizeof(list[count].name), de->d_name);
        vfat_copy_str(list[count].full_path, sizeof(list[count].full_path), child);
        list[count].is_dir = S_ISDIR(st.st_mode);
        if ((!list[count].is_dir) && ((uint64_t)st.st_size > 0xFFFFFFFFULL)) {
            list[count].oversize = true; /* FAT16 does not support >= 4 GiB files */
            list[count].real_size = (uint64_t)st.st_size;
        } else {
            list[count].size = (st.st_size > 0) ? (uint32_t)st.st_size : 0UL;
        }
        list[count].mtime = st.st_mtime;
        count += 1U;
    }

    closedir(dp);
#endif
    if (count > 1U) {
        qsort(list, count, sizeof(host_entry_t), cmp_host_entry);
    }
    *out_list = list;
    return count;
}

static void compute_tree_stats_and_fp(
    const char *dir_path,
    unsigned int depth,
    uint64_t *fp,
    uint64_t *total_bytes
) {
    host_entry_t *entries = NULL;
    size_t count;
    size_t i;

    if (depth >= VFAT_MAX_DEPTH) {
        return;
    }

    count = list_host_dir(dir_path, &entries);
    for (i = 0U; i < count; ++i) {
        uint8_t kind = entries[i].is_dir ? 1U : 0U;
        if (entries[i].oversize) {
            continue; /* invisible to DOS: does not contribute to size or fingerprint */
        }
        uint64_t sz = (uint64_t)entries[i].size;
        uint64_t mt = (uint64_t)entries[i].mtime;
        *fp = fnv1a_update(*fp, entries[i].name, strlen(entries[i].name));
        *fp = fnv1a_update(*fp, &kind, 1U);
        if (!entries[i].is_dir) {
            *fp = fnv1a_update(*fp, &sz, sizeof(sz));
            *fp = fnv1a_update(*fp, &mt, sizeof(mt));
            *total_bytes += sz + 4096ULL;
        } else {
            *total_bytes += 4096ULL;
            compute_tree_stats_and_fp(entries[i].full_path, depth + 1U, fp, total_bytes);
        }
    }
    free(entries);
}

static uint64_t compute_host_fingerprint(const char *root_path, uint64_t *out_bytes) {
    uint64_t fp = 14695981039346656037ULL;
    uint64_t bytes = 0ULL;
    compute_tree_stats_and_fp(root_path, 0U, &fp, &bytes);
    if (out_bytes != NULL) {
        *out_bytes = bytes;
    }
    return fp;
}

/* =========================================================================
 * Virtual FAT16 Builder & Tracked Node Management
 * ========================================================================= */

static void vfat_rd_close(vfat_dir_drive_t *drv) {
    if (drv->rd_fp != NULL) {
        fclose(drv->rd_fp);
        drv->rd_fp = NULL;
    }
    drv->rd_index = 0xFFFFFFFFUL;
}

static void vfat_clear_image_state(vfat_dir_drive_t *drv) {
    size_t i;
    vfat_rd_close(drv);
    if (drv->backing != NULL) {
        for (i = 0U; i < (size_t)drv->num_clusters + 2U; ++i) {
            if (drv->backing[i].dir_owner != 0U) {
                free(drv->backing[i].dir_bytes);
            }
        }
        free(drv->backing);
        drv->backing = NULL;
    }
    free(drv->fat1);
    drv->fat1 = NULL;
    free(drv->fat2);
    drv->fat2 = NULL;

    free(drv->backing_files);
    drv->backing_files = NULL;
    drv->backing_file_count = 0U;
    drv->backing_file_cap = 0U;

    if (drv->dirty != NULL) {
        for (i = 0U; i < drv->dirty_count; ++i) {
            free(drv->dirty[i].data);
        }
        free(drv->dirty);
        drv->dirty = NULL;
        drv->dirty_count = 0U;
        drv->dirty_cap = 0U;
    }
    free(drv->dirty_idx);
    drv->dirty_idx = NULL;
    free(drv->sync_owner);
    drv->sync_owner = NULL;
    free(drv->sync_pos1);
    drv->sync_pos1 = NULL;

    free(drv->tracked_hash);
    drv->tracked_hash = NULL;
    drv->tracked_hash_cap = 0U;
    free(drv->tracked);
    drv->tracked = NULL;
    drv->tracked_count = 0U;
    drv->tracked_cap = 0U;
}

static uint16_t vfat_fat16_get(const vfat_dir_drive_t *drv, uint16_t cluster) {
    if ((drv->fat1 == NULL) || (cluster >= (uint16_t)(drv->num_clusters + 2U))) {
        return 0xFFFFU;
    }
    return olnk_read_u16_le(&drv->fat1[(size_t)cluster * 2U]);
}

static void vfat_fat16_set(vfat_dir_drive_t *drv, uint16_t cluster, uint16_t val) {
    if (cluster >= (uint16_t)(drv->num_clusters + 2U)) {
        return;
    }
    olnk_write_u16_le(&drv->fat1[(size_t)cluster * 2U], val);
    olnk_write_u16_le(&drv->fat2[(size_t)cluster * 2U], val);
}

static uint16_t vfat_alloc_cluster(vfat_dir_drive_t *drv) {
    if (drv->next_alloc_cluster >= (uint16_t)(drv->num_clusters + 2U)) {
        return 0U;
    }
    return drv->next_alloc_cluster++;
}

/* Release clusters [first, next_alloc_cluster) again (bump allocator rollback). */
static void vfat_rollback_alloc(vfat_dir_drive_t *drv, uint16_t first) {
    uint16_t c;
    for (c = first; c < drv->next_alloc_cluster; ++c) {
        vfat_fat16_set(drv, c, 0U);
        drv->sync_owner[c] = 0U;
        drv->sync_pos1[c] = 0U;
        memset(&drv->backing[c], 0, sizeof(drv->backing[c]));
    }
    drv->next_alloc_cluster = first;
}

static uint32_t vfat_add_backing_file(vfat_dir_drive_t *drv, const char *path, uint32_t size) {
    if (drv->backing_file_count >= drv->backing_file_cap) {
        size_t new_cap = (drv->backing_file_cap == 0U) ? 64U : (drv->backing_file_cap * 2U);
        vfat_backing_file_t *nf = (vfat_backing_file_t *)realloc(
            drv->backing_files, new_cap * sizeof(vfat_backing_file_t)
        );
        if (nf == NULL) {
            return 0xFFFFFFFFUL;
        }
        drv->backing_files = nf;
        drv->backing_file_cap = new_cap;
    }
    vfat_copy_str(
        drv->backing_files[drv->backing_file_count].host_path,
        sizeof(drv->backing_files[drv->backing_file_count].host_path),
        path
    );
    drv->backing_files[drv->backing_file_count].size = size;
    return (uint32_t)(drv->backing_file_count++);
}

static size_t vfat_path_hash(const char *s) {
    return (size_t)fnv1a_update(14695981039346656037ULL, s, strlen(s));
}

/* Insert tracked[idx] into the hash (capacity is always larger than the node count). */
static void vfat_tracked_hash_insert(vfat_dir_drive_t *drv, size_t idx) {
    size_t mask = drv->tracked_hash_cap - 1U;
    size_t h = vfat_path_hash(drv->tracked[idx].dos_path) & mask;
    while (drv->tracked_hash[h] != 0U) {
        h = (h + 1U) & mask;
    }
    drv->tracked_hash[h] = (uint32_t)(idx + 1U);
}

static void vfat_tracked_hash_rebuild(vfat_dir_drive_t *drv) {
    size_t cap = 64U;
    size_t i;
    while (cap < (drv->tracked_count * 2U) + 2U) {
        cap *= 2U;
    }
    free(drv->tracked_hash);
    drv->tracked_hash = (uint32_t *)calloc(cap, sizeof(uint32_t));
    drv->tracked_hash_cap = (drv->tracked_hash != NULL) ? cap : 0U;
    for (i = 0U; (drv->tracked_hash != NULL) && (i < drv->tracked_count); ++i) {
        vfat_tracked_hash_insert(drv, i);
    }
}

static vfat_tracked_node_t *vfat_add_tracked(
    vfat_dir_drive_t *drv,
    const char *dos_path,
    const char *host_path,
    bool is_dir,
    uint16_t first_cluster,
    uint32_t file_size,
    uint64_t synced_gen
) {
    vfat_tracked_node_t *node;
    if (drv->tracked_count >= drv->tracked_cap) {
        size_t new_cap = (drv->tracked_cap == 0U) ? 64U : (drv->tracked_cap * 2U);
        vfat_tracked_node_t *nt = (vfat_tracked_node_t *)realloc(
            drv->tracked, new_cap * sizeof(vfat_tracked_node_t)
        );
        if (nt == NULL) {
            return NULL;
        }
        drv->tracked = nt;
        drv->tracked_cap = new_cap;
    }
    node = &drv->tracked[drv->tracked_count++];
    if (drv->tracked_count * 2U >= drv->tracked_hash_cap) {
        drv->tracked_hash_cap = 0U; /* too full: lazily rebuilt (larger) on next lookup */
    }
    memset(node, 0, sizeof(*node));
    vfat_copy_str(node->dos_path, sizeof(node->dos_path), dos_path);
    vfat_copy_str(node->host_path, sizeof(node->host_path), host_path);
    node->is_dir = is_dir;
    node->first_cluster = first_cluster;
    node->file_size = file_size;
    node->synced_gen = synced_gen;
    node->seen_in_walk = true;
    if (!is_dir) {
        vfat_file_id_from_path(host_path, &node->host_id);
    }
    if (drv->tracked_hash_cap != 0U) {
        vfat_tracked_hash_insert(drv, drv->tracked_count - 1U);
    }
    return node;
}

static vfat_tracked_node_t *vfat_find_tracked(vfat_dir_drive_t *drv, const char *dos_path) {
    size_t mask;
    size_t h;
    if (drv->tracked_count == 0U) {
        return NULL;
    }
    if (drv->tracked_hash_cap == 0U) {
        vfat_tracked_hash_rebuild(drv);
        if (drv->tracked_hash_cap == 0U) {
            return NULL;
        }
    }
    mask = drv->tracked_hash_cap - 1U;
    h = vfat_path_hash(dos_path) & mask;
    while (drv->tracked_hash[h] != 0U) {
        vfat_tracked_node_t *n = &drv->tracked[drv->tracked_hash[h] - 1U];
        if (strcmp(n->dos_path, dos_path) == 0) {
            return n;
        }
        h = (h + 1U) & mask;
    }
    return NULL;
}

static uint16_t vfat_populate_dir(
    vfat_dir_drive_t *drv,
    const char *host_dir,
    const char *dos_prefix,
    uint16_t parent_cluster,
    bool is_root,
    unsigned int depth
) {
    host_entry_t *entries = NULL;
    size_t count;
    uint8_t (*used_83)[11] = NULL;
    size_t used_count = 0U;
    size_t max_entries;
    uint8_t *dir_buf = NULL;
    uint16_t alloc_mark = 0U;
    uint16_t dir_cluster = 0U;
    size_t dir_slot = 0U;
    size_t i;

    if (depth >= VFAT_MAX_DEPTH) {
        return 0U;
    }

    count = list_host_dir(host_dir, &entries);
    if (is_root) {
        dir_buf = drv->root_dir;
        max_entries = VFAT_ROOT_ENTRIES;
        if (count > (VFAT_ROOT_ENTRIES - 1U)) {
            /* Repeat only when the number of hidden entries changes (the folder is rescanned often). */
            unsigned long hidden = (unsigned long)(count - (VFAT_ROOT_ENTRIES - 1U));
            if (hidden != drv->warned_hidden) {
                vfat_warn("'%s': DOS can list at most 511 entries in the top folder; "
                          "%lu entries are hidden from the DOS PC",
                          drv->root_path, hidden);
            }
            drv->warned_hidden = hidden;
        }
        /* Slot 0: Volume Label entry */
        memset(&dir_buf[0], 0, 32U);
        olnk_label_pad_copy(&dir_buf[0], 11U, drv->volume_label);
        dir_buf[11] = 0x08U; /* Volume ID attribute */
        dir_slot = 1U;
    } else {
        /* One chain of clusters holds all entries (plus '.' and '..'). */
        size_t need = ((count + 2U) * 32U + drv->cluster_bytes - 1U) / drv->cluster_bytes;
        size_t k;
        alloc_mark = drv->next_alloc_cluster;
        dir_buf = (uint8_t *)calloc(need, drv->cluster_bytes);
        if (dir_buf == NULL) {
            free(entries);
            return 0U;
        }
        for (k = 0U; k < need; ++k) {
            uint16_t c = vfat_alloc_cluster(drv);
            if (c == 0U) {
                vfat_rollback_alloc(drv, alloc_mark);
                free(dir_buf);
                free(entries);
                drv->skipped_entries += 1U;
                return 0U;
            }
            if (k == 0U) {
                dir_cluster = c;
            } else {
                vfat_fat16_set(drv, (uint16_t)(c - 1U), c);
            }
            vfat_fat16_set(drv, c, 0xFFFFU);
            drv->backing[c].kind = (uint8_t)VFAT_BACKING_DIR;
            drv->backing[c].dir_bytes = &dir_buf[k * drv->cluster_bytes];
            drv->backing[c].dir_owner = (k == 0U) ? 1U : 0U;
        }
        max_entries = (need * drv->cluster_bytes) / 32U;

        /* '.' and '..' entries */
        memset(&dir_buf[0], ' ', 11U);
        dir_buf[0] = '.';
        dir_buf[11] = 0x10U;
        olnk_write_u16_le(&dir_buf[26], dir_cluster);

        memset(&dir_buf[32], ' ', 11U);
        dir_buf[32] = '.';
        dir_buf[33] = '.';
        dir_buf[32 + 11] = 0x10U;
        olnk_write_u16_le(&dir_buf[32 + 26], parent_cluster);
        dir_slot = 2U;
    }

    if (count > 0U) {
        used_83 = (uint8_t (*)[11])calloc(count, 11U);
    }

    for (i = 0U; (i < count) && (dir_slot < max_entries); ++i) {
        uint8_t name83[11];
        char dos_comp[16];
        char dos_rel[VFAT_MAX_PATH];
        uint8_t *slot = &dir_buf[dir_slot * 32U];
        uint16_t dtime = 0U;
        uint16_t ddate = 0U;
        uint16_t start_cluster = 0U;

        if (entries[i].oversize) {
            /* Untracked: the host file stays untouched by sync (collision logic keeps it). */
            drv->skipped_entries += 1U;
            drv->skipped_bytes += entries[i].real_size;
            continue;
        }
        vfat_make_unique_83(entries[i].name, used_83, used_count, name83);
        if (used_83 != NULL) {
            memcpy(used_83[used_count++], name83, 11U);
        }
        vfat_format_83_str(name83, dos_comp);
        if (dos_prefix[0] == '\0') {
            snprintf(dos_rel, sizeof(dos_rel), "%s", dos_comp);
        } else {
            snprintf(dos_rel, sizeof(dos_rel), "%s/%s", dos_prefix, dos_comp);
        }
        vfat_time_to_dos(entries[i].mtime, &dtime, &ddate);

        if (entries[i].is_dir) {
            start_cluster = vfat_populate_dir(
                drv, entries[i].full_path, dos_rel, dir_cluster, false, depth + 1U
            );
            if (start_cluster == 0U) {
                continue; /* counted in vfat_populate_dir when out of clusters */
            }
            memset(slot, 0, 32U);
            memcpy(slot, name83, 11U);
            slot[11] = 0x10U;
            olnk_write_u16_le(&slot[22], dtime);
            olnk_write_u16_le(&slot[24], ddate);
            olnk_write_u16_le(&slot[26], start_cluster);
            olnk_write_u32_le(&slot[28], 0UL);
            (void)vfat_add_tracked(drv, dos_rel, entries[i].full_path, true, start_cluster, 0UL, 0ULL);
            dir_slot += 1U;
        } else {
            uint32_t fsize = entries[i].size;
            uint32_t need_clusters = (fsize > 0UL)
                                         ? ((uint32_t)(((uint64_t)fsize + drv->cluster_bytes - 1U) / drv->cluster_bytes))
                                         : 0UL;
            uint32_t fidx = 0xFFFFFFFFUL;
            uint16_t prev_c = 0U;
            uint16_t file_mark = drv->next_alloc_cluster;
            uint32_t ci;
            bool ok = true;

            if (need_clusters > 0UL) {
                fidx = vfat_add_backing_file(drv, entries[i].full_path, fsize);
                if (fidx == 0xFFFFFFFFUL) {
                    continue;
                }
                for (ci = 0UL; ci < need_clusters; ++ci) {
                    uint16_t c = vfat_alloc_cluster(drv);
                    if (c == 0U) {
                        ok = false;
                        break;
                    }
                    if (ci == 0UL) {
                        start_cluster = c;
                    } else {
                        vfat_fat16_set(drv, prev_c, c);
                    }
                    vfat_fat16_set(drv, c, 0xFFFFU);
                    drv->backing[c].kind = (uint8_t)VFAT_BACKING_FILE;
                    drv->backing[c].file_index = fidx;
                    drv->backing[c].file_offset = ci * drv->cluster_bytes;
                    drv->sync_owner[c] = start_cluster; /* in place in its host file */
                    drv->sync_pos1[c] = ci + 1UL;
                    prev_c = c;
                }
            }
            if (!ok) {
                vfat_rollback_alloc(drv, file_mark);
                drv->skipped_entries += 1U;
                drv->skipped_bytes += fsize;
                continue;
            }

            memset(slot, 0, 32U);
            memcpy(slot, name83, 11U);
            slot[11] = 0x20U; /* Archive */
            olnk_write_u16_le(&slot[22], dtime);
            olnk_write_u16_le(&slot[24], ddate);
            olnk_write_u16_le(&slot[26], start_cluster);
            olnk_write_u32_le(&slot[28], fsize);
            (void)vfat_add_tracked(drv, dos_rel, entries[i].full_path, false, start_cluster, fsize, 0ULL);
            dir_slot += 1U;
        }
    }

    free(used_83);
    free(entries);
    return dir_cluster;
}

static bool vfat_rebuild_from_host(vfat_dir_drive_t *drv) {
    uint64_t host_bytes = 0ULL;
    uint64_t fp;
    uint8_t spc = 8U;         /* 4 KiB clusters -> ~31.25 MiB default */
    uint16_t num_clusters = 8000U;
    uint32_t fat_bytes;

    vfat_clear_image_state(drv);

    fp = compute_host_fingerprint(drv->root_path, &host_bytes);
    /* Scale cluster size cleanly if host folder is large (up to ~500 MiB) */
    if (host_bytes > 24ULL * 1024ULL * 1024ULL) {
        spc = 16U; /* 8 KiB clusters -> ~62.5 MiB */
    }
    if (host_bytes > 52ULL * 1024ULL * 1024ULL) {
        spc = 32U; /* 16 KiB clusters -> ~125 MiB */
    }
    if (host_bytes > 108ULL * 1024ULL * 1024ULL) {
        spc = 64U; /* 32 KiB clusters -> ~250 MiB */
    }
    if (host_bytes > 220ULL * 1024ULL * 1024ULL) {
        num_clusters = 16000U; /* ~500 MiB */
    }

    drv->spc = spc;
    drv->cluster_bytes = (uint32_t)spc * VFAT_BPS;
    drv->num_clusters = num_clusters;
    drv->sectors_per_fat = (uint16_t)((((uint32_t)num_clusters + 2UL) * 2UL + (VFAT_BPS - 1UL)) / VFAT_BPS);
    drv->fat1_lba = VFAT_RESERVED_SECS;
    drv->fat2_lba = drv->fat1_lba + (uint32_t)drv->sectors_per_fat;
    drv->root_lba = drv->fat2_lba + (uint32_t)drv->sectors_per_fat;
    drv->data_lba = drv->root_lba + VFAT_ROOT_SECTORS;
    drv->total_sectors = drv->data_lba + ((uint32_t)num_clusters * (uint32_t)spc);

    fat_bytes = (uint32_t)drv->sectors_per_fat * VFAT_BPS;
    drv->fat1 = (uint8_t *)calloc(1U, fat_bytes);
    drv->fat2 = (uint8_t *)calloc(1U, fat_bytes);
    drv->backing = (vfat_cluster_backing_t *)calloc((size_t)num_clusters + 2U, sizeof(vfat_cluster_backing_t));
    drv->dirty_idx = (uint32_t *)calloc((size_t)num_clusters + 2U, sizeof(uint32_t));
    drv->sync_owner = (uint16_t *)calloc((size_t)num_clusters + 2U, sizeof(uint16_t));
    drv->sync_pos1 = (uint32_t *)calloc((size_t)num_clusters + 2U, sizeof(uint32_t));
    if ((drv->fat1 == NULL) || (drv->fat2 == NULL) || (drv->backing == NULL) || (drv->dirty_idx == NULL) ||
        (drv->sync_owner == NULL) || (drv->sync_pos1 == NULL)) {
        vfat_clear_image_state(drv);
        return false;
    }

    memset(drv->root_dir, 0, sizeof(drv->root_dir));
    drv->next_alloc_cluster = 2U;
    drv->write_gen = 0ULL;
    drv->skipped_entries = 0U;
    drv->skipped_bytes = 0ULL;

    /* Standard FAT16 media descriptor in entries 0 & 1 */
    vfat_fat16_set(drv, 0U, 0xFFF8U);
    vfat_fat16_set(drv, 1U, 0xFFFFU);

    /* Populate directory tree & file cluster chains */
    (void)vfat_populate_dir(drv, drv->root_path, "", 0U, true, 0U);
    if (drv->skipped_entries > 0U) {
        /* Repeat only when the amount changes (the folder is rescanned often). */
        unsigned long skipped = (unsigned long)drv->skipped_entries;
        if (skipped != drv->warned_skipped) {
            vfat_warn("'%s': %lu entries (%lu MB) do not fit on the shared drive "
                      "and are hidden from the DOS PC",
                      drv->root_path, skipped, (unsigned long)(drv->skipped_bytes >> 20));
        }
        drv->warned_skipped = skipped;
    }

    /* Build authentic MS-DOS 6.22 FAT16 VBR at sector 0 */
    {
        olnk_dos_bpb_t bpb;
        memset(drv->vbr, 0, sizeof(drv->vbr));
        memset(&bpb, 0, sizeof(bpb));
        drv->vbr[0] = 0xEBU;
        drv->vbr[1] = 0x3CU;
        drv->vbr[2] = 0x90U;
        memcpy(&drv->vbr[3], "OPENLNK ", 8U);

        bpb.bytes_per_sector = VFAT_BPS;
        bpb.sectors_per_cluster = drv->spc;
        bpb.reserved_sectors = VFAT_RESERVED_SECS;
        bpb.num_fats = VFAT_NUM_FATS;
        bpb.root_entries = VFAT_ROOT_ENTRIES;
        if (drv->total_sectors <= 65535UL) {
            bpb.total_sectors_16 = (uint16_t)drv->total_sectors;
            bpb.total_sectors_32 = 0UL;
        } else {
            bpb.total_sectors_16 = 0U;
            bpb.total_sectors_32 = drv->total_sectors;
        }
        bpb.media_descriptor = 0xF8U;
        bpb.sectors_per_fat = drv->sectors_per_fat;
        bpb.sectors_per_track = 63U;
        bpb.num_heads = 16U;
        bpb.hidden_sectors = 0UL;

        (void)olnk_encode_dos_bpb(&bpb, &drv->vbr[11], OLNK_LEN_DOS_BPB);
        drv->vbr[36] = 0x80U;
        drv->vbr[37] = 0x00U;
        drv->vbr[38] = 0x29U;
        olnk_write_u32_le(&drv->vbr[39], drv->volume_serial);
        olnk_label_pad_copy(&drv->vbr[43], 11U, drv->volume_label);
        olnk_label_pad_copy(&drv->vbr[54], 8U, "FAT16");
        drv->vbr[510] = 0x55U;
        drv->vbr[511] = 0xAAU;

        (void)olnk_fat_parse_vbr(drv->vbr, &drv->info);
        drv->info.write_protected = drv->read_only;
        drv->info.removable = true; /* Allows MS-DOS MEDIA_CHECK live refresh! */
    }

    drv->host_fingerprint = fp;
    drv->fp_dirty = false;
    drv->last_scan_ms = vfat_now_ms();
    return true;
}

/* =========================================================================
 * Cluster I/O with Copy-on-Write Dirty Cache
 * ========================================================================= */

static vfat_dirty_cluster_t *vfat_find_dirty(vfat_dir_drive_t *drv, uint16_t cluster) {
    if ((drv->dirty_idx == NULL) || (cluster >= (uint16_t)(drv->num_clusters + 2U)) ||
        (drv->dirty_idx[cluster] == 0U)) {
        return NULL;
    }
    return &drv->dirty[drv->dirty_idx[cluster] - 1U];
}

/* Read len bytes (len <= cluster_bytes) at byte offset `skip` of a clean cluster. Missing data
 * (short or unreadable host file) reads as zeros. The backing file stays open (rd_fp) until
 * vfat_rd_close(), which every request and every host modification calls. */
static void vfat_read_clean_part(
    vfat_dir_drive_t *drv,
    uint16_t cluster,
    uint32_t skip,
    uint32_t len,
    uint8_t *out_buf
) {
    vfat_cluster_backing_t *bk;
    memset(out_buf, 0, len);
    if ((cluster < 2U) || (cluster >= (uint16_t)(drv->num_clusters + 2U))) {
        return;
    }
    bk = &drv->backing[cluster];
    if (bk->kind == (uint8_t)VFAT_BACKING_DIR) {
        if (bk->dir_bytes != NULL) {
            memcpy(out_buf, bk->dir_bytes + skip, len);
        }
    } else if (bk->kind == (uint8_t)VFAT_BACKING_FILE) {
        if (bk->file_index < drv->backing_file_count) {
            if ((drv->rd_fp != NULL) && (drv->rd_index != bk->file_index)) {
                vfat_rd_close(drv);
            }
            if (drv->rd_fp == NULL) {
                drv->rd_fp = fopen(drv->backing_files[bk->file_index].host_path, "rb");
                drv->rd_index = bk->file_index;
            }
            if (drv->rd_fp != NULL) {
                if (vfat_fseek64(drv->rd_fp, (uint64_t)bk->file_offset + (uint64_t)skip)) {
                    if ((fread(out_buf, 1U, len, drv->rd_fp) == 0U) && ferror(drv->rd_fp)) {
                        memset(out_buf, 0, len);
                    }
                }
            }
        }
    }
}

static void vfat_read_clean_cluster(vfat_dir_drive_t *drv, uint16_t cluster, uint8_t *out_buf) {
    vfat_read_clean_part(drv, cluster, 0U, drv->cluster_bytes, out_buf);
}

static void vfat_read_cluster(vfat_dir_drive_t *drv, uint16_t cluster, uint8_t *out_buf) {
    vfat_dirty_cluster_t *dc = vfat_find_dirty(drv, cluster);
    if (dc != NULL) {
        memcpy(out_buf, dc->data, drv->cluster_bytes);
        return;
    }
    vfat_read_clean_cluster(drv, cluster, out_buf);
}

static vfat_dirty_cluster_t *vfat_get_or_create_dirty(vfat_dir_drive_t *drv, uint16_t cluster) {
    vfat_dirty_cluster_t *dc = vfat_find_dirty(drv, cluster);
    if (dc != NULL) {
        return dc;
    }
    if (drv->dirty_count >= drv->dirty_cap) {
        size_t new_cap = (drv->dirty_cap == 0U) ? 64U : (drv->dirty_cap * 2U);
        vfat_dirty_cluster_t *nd = (vfat_dirty_cluster_t *)realloc(
            drv->dirty, new_cap * sizeof(vfat_dirty_cluster_t)
        );
        if (nd == NULL) {
            return NULL;
        }
        drv->dirty = nd;
        drv->dirty_cap = new_cap;
    }
    dc = &drv->dirty[drv->dirty_count];
    dc->data = (uint8_t *)malloc(drv->cluster_bytes);
    if (dc->data == NULL) {
        return NULL;
    }
    dc->cluster = cluster;
    vfat_read_clean_cluster(drv, cluster, dc->data);
    dc->dirty_gen = 0ULL;
    drv->dirty_count += 1U;
    if (cluster < (uint16_t)(drv->num_clusters + 2U)) {
        drv->dirty_idx[cluster] = (uint32_t)drv->dirty_count;
    }
    return dc;
}

/* =========================================================================
 * Read-Write Reconciliation: Virtual FAT16 Tree -> Host Directory
 * ========================================================================= */

static bool vfat_chain_valid_and_max_gen(
    vfat_dir_drive_t *drv,
    uint16_t start_cluster,
    uint32_t file_size,
    uint64_t *out_max_gen
) {
    uint32_t need = (file_size > 0UL)
                        ? ((uint32_t)(((uint64_t)file_size + drv->cluster_bytes - 1U) / drv->cluster_bytes))
                        : 0UL;
    uint16_t cur = start_cluster;
    uint32_t steps = 0UL;
    uint64_t max_gen = 0ULL;

    *out_max_gen = 0ULL;
    if (need == 0UL) {
        return true;
    }
    if ((start_cluster < 2U) || (start_cluster >= (uint16_t)(drv->num_clusters + 2U))) {
        return false;
    }

    while (steps < need) {
        vfat_dirty_cluster_t *dc;
        uint16_t next;

        if ((cur < 2U) || (cur >= (uint16_t)(drv->num_clusters + 2U))) {
            return false;
        }
        dc = vfat_find_dirty(drv, cur);
        if ((dc != NULL) && (dc->dirty_gen > max_gen)) {
            max_gen = dc->dirty_gen;
        }
        next = vfat_fat16_get(drv, cur);
        if (next == 0x0000U) {
            /* FAT not flushed yet for this cluster */
            return false;
        }
        steps += 1UL;
        if (steps == need) {
            break;
        }
        if (next >= 0xFFF8U) {
            /* Premature EOF: FAT chain shorter than file_size (in-flight write) */
            return false;
        }
        cur = next;
    }

    *out_max_gen = max_gen;
    return true;
}

/* Remember, for every cluster of the chain, where it now lives in the host file. */
static void vfat_mark_chain_synced(vfat_dir_drive_t *drv, uint16_t start_cluster, uint32_t file_size) {
    uint32_t need = (uint32_t)(((uint64_t)file_size + drv->cluster_bytes - 1U) / drv->cluster_bytes);
    uint16_t cur = start_cluster;
    uint32_t k;
    for (k = 0U; k < need; ++k) {
        if ((cur < 2U) || (cur >= (uint16_t)(drv->num_clusters + 2U))) {
            return;
        }
        drv->sync_owner[cur] = start_cluster;
        drv->sync_pos1[cur] = k + 1U;
        cur = vfat_fat16_get(drv, cur);
    }
}

/* A cluster must be (re)written when DOS wrote it since the last sync or when it lies (even
 * partly) beyond the old end of the host file. */
static bool vfat_cluster_needs_write(
    vfat_dir_drive_t *drv,
    const vfat_tracked_node_t *tn,
    uint16_t cluster,
    uint32_t index
) {
    const vfat_dirty_cluster_t *dc = vfat_find_dirty(drv, cluster);
    if ((dc != NULL) && (dc->dirty_gen > tn->synced_gen)) {
        return true;
    }
    return (((uint64_t)index + 1U) * drv->cluster_bytes) > tn->file_size;
}

/* Update an existing host file in place: write only the clusters that changed since the last
 * sync (or that lie beyond the old end of the host file), then truncate/extend to file_size.
 * Returns 1 = done, 0 = failed, -1 = not applicable (caller falls back to tmp + rename):
 * different first cluster, host path no longer a plain file, or a cluster that is neither
 * freshly written nor known to sit at its place in the host file. */
static int vfat_update_host_file_in_place(
    vfat_dir_drive_t *drv,
    const vfat_tracked_node_t *tn,
    uint16_t start_cluster,
    uint32_t file_size
) {
    uint32_t need = (uint32_t)(((uint64_t)file_size + drv->cluster_bytes - 1U) / drv->cluster_bytes);
    uint32_t k;
    uint16_t cur;
    FILE *fp;
    uint8_t *cbuf;
    bool ok = true;

    if ((tn->first_cluster != start_cluster) || (start_cluster < 2U) || (file_size == 0UL) ||
        (vfat_host_kind(tn->host_path) != VFAT_HOST_FILE)) {
        return -1;
    }

    /* Pass 1: every cluster must be rewritten now or already be in place. */
    cur = start_cluster;
    for (k = 0U; k < need; ++k) {
        if ((cur < 2U) || (cur >= (uint16_t)(drv->num_clusters + 2U))) {
            return -1;
        }
        if (!vfat_cluster_needs_write(drv, tn, cur, k)) {
            if ((drv->sync_owner[cur] != start_cluster) || (drv->sync_pos1[cur] != k + 1U)) {
                return -1;
            }
        } else if (vfat_find_dirty(drv, cur) == NULL) {
            /* Clean data would be read from the host file while it is being written. */
            const vfat_cluster_backing_t *bk = &drv->backing[cur];
            if ((bk->kind == (uint8_t)VFAT_BACKING_FILE) && (bk->file_index < drv->backing_file_count) &&
                (strcmp(drv->backing_files[bk->file_index].host_path, tn->host_path) == 0) &&
                ((uint64_t)bk->file_offset != (uint64_t)k * drv->cluster_bytes)) {
                return -1;
            }
        }
        cur = vfat_fat16_get(drv, cur);
    }

    cbuf = (uint8_t *)malloc(drv->cluster_bytes);
    if (cbuf == NULL) {
        return -1;
    }
    drv->fp_dirty = true;
    {
#if defined(_WIN32)
        fp = fopen(tn->host_path, "r+b");
#else
        /* Never open through a symlink: O_NOFOLLOW + regular-file check on the descriptor. */
        struct stat st;
        int fd = open(tn->host_path, O_RDWR | O_NOFOLLOW);
        fp = NULL;
        if (fd >= 0) {
            if ((fstat(fd, &st) == 0) && S_ISREG(st.st_mode)) {
                fp = fdopen(fd, "r+b");
            }
            if (fp == NULL) {
                close(fd);
            }
        }
#endif
    }
    if (fp == NULL) {
        free(cbuf);
        return -1;
    }
    {
        /* The host file must still be the one we wrote/read last (also catches a shrunk file). */
        vfat_file_id_t now_id;
#if defined(_WIN32)
        vfat_file_id_from_path(tn->host_path, &now_id);
#else
        struct stat fst;
        memset(&now_id, 0, sizeof(now_id));
        if (fstat(fileno(fp), &fst) == 0) {
            vfat_id_from_stat(&fst, &now_id);
        }
#endif
        if (!vfat_file_id_equal(&now_id, &tn->host_id)) {
            fclose(fp);
            free(cbuf);
            return -1;
        }
    }

    /* A failed write leaves the host file partly updated; it is warned about by the caller
     * and the whole update is retried on the next sync (tn->synced_gen is not advanced). */
    cur = start_cluster;
    for (k = 0U; ok && (k < need); ++k) {
        uint64_t off = (uint64_t)k * drv->cluster_bytes;
        if (vfat_cluster_needs_write(drv, tn, cur, k)) {
            uint32_t chunk = (uint32_t)(((uint64_t)file_size - off) > drv->cluster_bytes
                                            ? drv->cluster_bytes : ((uint64_t)file_size - off));
            vfat_read_cluster(drv, cur, cbuf);
            ok = vfat_fseek64(fp, off) && (fwrite(cbuf, 1U, (size_t)chunk, fp) == (size_t)chunk);
        }
        cur = vfat_fat16_get(drv, cur);
    }
    free(cbuf);
    vfat_rd_close(drv);
    if (ok) {
        ok = (fflush(fp) == 0);
    }
    if (ok) {
#if defined(_WIN32)
        ok = (_chsize_s(_fileno(fp), (__int64)file_size) == 0);
#else
        ok = (ftruncate(fileno(fp), (off_t)file_size) == 0);
#endif
    }
    if (fclose(fp) != 0) {
        ok = false;
    }
    if (ok) {
        vfat_mark_chain_synced(drv, start_cluster, file_size);
    }
    return ok ? 1 : 0;
}

static bool vfat_write_chain_to_host_file(
    vfat_dir_drive_t *drv,
    uint16_t start_cluster,
    uint32_t file_size,
    const char *host_path
) {
    char tmp_path[VFAT_MAX_PATH];
    uint8_t *cbuf;
    FILE *fp;
    uint16_t cur = start_cluster;
    uint32_t rem = file_size;
    int n;

    n = snprintf(tmp_path, sizeof(tmp_path), "%s.openlnk.tmp", host_path);
    if ((n <= 0) || ((size_t)n >= sizeof(tmp_path))) {
        return false;
    }

    {
        /* Never replace a symlink (or directory) at the destination. */
        int kind = vfat_host_kind(host_path);
        if ((kind != VFAT_HOST_NONE) && (kind != VFAT_HOST_FILE)) {
            return false;
        }
    }

    drv->fp_dirty = true;
    fp = vfat_open_new_tmp(tmp_path);
    if (fp == NULL) {
        return false;
    }

    cbuf = (uint8_t *)malloc(drv->cluster_bytes);
    if (cbuf == NULL) {
        fclose(fp);
        vfat_host_unlink(tmp_path);
        return false;
    }

    while (rem > 0UL) {
        uint32_t chunk = (rem > drv->cluster_bytes) ? drv->cluster_bytes : rem;
        if ((cur < 2U) || (cur >= (uint16_t)(drv->num_clusters + 2U))) {
            free(cbuf);
            fclose(fp);
            vfat_host_unlink(tmp_path);
            return false;
        }
        vfat_read_cluster(drv, cur, cbuf);
        if (fwrite(cbuf, 1U, (size_t)chunk, fp) != (size_t)chunk) {
            free(cbuf);
            fclose(fp);
            vfat_host_unlink(tmp_path);
            return false;
        }
        rem -= chunk;
        if (rem > 0UL) {
            cur = vfat_fat16_get(drv, cur);
        }
    }

    free(cbuf);
    vfat_rd_close(drv); /* the old host file is about to be replaced */
    if (fclose(fp) != 0) {
        vfat_host_unlink(tmp_path);
        return false;
    }
    if (!vfat_host_rename_replace(tmp_path, host_path)) {
        vfat_host_unlink(tmp_path);
        return false;
    }
    vfat_mark_chain_synced(drv, start_cluster, file_size);
    return true;
}

/* Keep a tracked node and all its tracked descendants alive for this sync. */
static void vfat_mark_subtree_seen(vfat_dir_drive_t *drv, const char *dos_rel) {
    size_t len = strlen(dos_rel);
    size_t i;
    for (i = 0U; i < drv->tracked_count; ++i) {
        const char *p = drv->tracked[i].dos_path;
        if ((strcmp(p, dos_rel) == 0) ||
            ((strncmp(p, dos_rel, len) == 0) && (p[len] == '/'))) {
            drv->tracked[i].seen_in_walk = true;
        }
    }
}

/* DOS entry that cannot be synced (rejected name or occupied host path). If it is a rename
 * of a tracked entry (same first cluster), keep the old host file/subtree alive instead of
 * letting the deletion pass remove it, and force a rebuild from the host (host wins, DOS sees
 * the original name again). Zero-length files (cluster 0) cannot be matched this way. */
static void vfat_keep_renamed_source(vfat_dir_drive_t *drv, uint16_t fclus) {
    size_t i;
    drv->sync_collision = true;
    if (fclus < 2U) {
        return;
    }
    for (i = 0U; i < drv->tracked_count; ++i) {
        if (drv->tracked[i].first_cluster == fclus) {
            char path[VFAT_MAX_PATH];
            vfat_copy_str(path, sizeof(path), drv->tracked[i].dos_path);
            vfat_mark_subtree_seen(drv, path);
            return;
        }
    }
}

static void vfat_sync_walk_dir(
    vfat_dir_drive_t *drv,
    uint16_t dir_cluster, /* 0 = root */
    const char *dos_prefix,
    const char *host_dir,
    unsigned int depth,
    bool *any_in_flight
) {
    uint8_t *cbuf = NULL;
    uint16_t cur_c = dir_cluster;
    uint32_t guard = 0UL;

    if (depth >= VFAT_MAX_DEPTH) {
        return;
    }

    if (dir_cluster != 0U) {
        cbuf = (uint8_t *)malloc(drv->cluster_bytes);
        if (cbuf == NULL) {
            return;
        }
    }

    for (;;) {
        const uint8_t *buf;
        size_t buf_len;
        size_t off;

        if (dir_cluster == 0U) {
            buf = drv->root_dir;
            buf_len = sizeof(drv->root_dir);
        } else {
            if ((cur_c < 2U) || (cur_c >= (uint16_t)(drv->num_clusters + 2U)) || (guard >= (uint32_t)drv->num_clusters)) {
                break;
            }
            vfat_read_cluster(drv, cur_c, cbuf);
            buf = cbuf;
            buf_len = drv->cluster_bytes;
            guard += 1UL;
        }

        for (off = 0U; (off + 32U) <= buf_len; off += 32U) {
            const uint8_t *ent = &buf[off];
            uint8_t attr = ent[11];
            char dos_comp[16];
            char host_comp[64];
            char dos_rel[VFAT_MAX_PATH];
            char host_child[VFAT_MAX_PATH];
            uint16_t fclus;
            uint32_t fsize;
            vfat_tracked_node_t *tn;

            if (ent[0] == 0x00U) {
                goto done_dir;
            }
            if ((ent[0] == 0xE5U) || (attr == 0x0FU) || ((attr & 0x08U) != 0U)) {
                continue;
            }

            vfat_format_83_str(ent, dos_comp);
            if (!vfat_safe_dos_component(dos_comp)) {
                continue;
            }

            if (dos_prefix[0] == '\0') {
                snprintf(dos_rel, sizeof(dos_rel), "%s", dos_comp);
            } else {
                snprintf(dos_rel, sizeof(dos_rel), "%s/%s", dos_prefix, dos_comp);
            }

            fclus = olnk_read_u16_le(&ent[26]);
            fsize = olnk_read_u32_le(&ent[28]);
            tn = vfat_find_tracked(drv, dos_rel);

            if (tn != NULL) {
                /* Already tracked (host-created, e.g. CON.TXT): keep syncing it, never drop it. */
                vfat_copy_str(host_child, sizeof(host_child), tn->host_path);
            } else {
                if (!vfat_dos_to_host_name(dos_comp, host_comp, sizeof(host_comp))) {
                    vfat_warn_bad_name(dos_comp);
                    vfat_keep_renamed_source(drv, fclus);
                    continue;
                }
                if (!vfat_join_path(host_child, sizeof(host_child), host_dir, host_comp)) {
                    continue;
                }
            }

            if ((attr & 0x10U) != 0U) {
                /* Subdirectory */
                if ((fclus < 2U) || (fclus >= (uint16_t)(drv->num_clusters + 2U)) ||
                    (vfat_fat16_get(drv, fclus) == 0x0000U)) {
                    /* In flight: the subtree cannot be walked, so never let the
                     * deletion pass treat it as removed by DOS. Protection is limited
                     * to this subtree so unrelated DOS deletions still propagate. */
                    *any_in_flight = true;
                    vfat_mark_subtree_seen(drv, dos_rel);
                    continue;
                }
                if (tn == NULL) {
                    /* Adopt only a real directory; never follow a symlink or reuse a file. */
                    int kind = vfat_host_kind(host_child);
                    if (kind == VFAT_HOST_NONE) {
                        drv->fp_dirty = true;
                        vfat_host_mkdir(host_child);
                        kind = vfat_host_kind(host_child);
                    }
                    if (kind != VFAT_HOST_DIR) {
                        vfat_warn_collision(host_child);
                        vfat_keep_renamed_source(drv, fclus);
                        continue;
                    }
                    tn = vfat_add_tracked(drv, dos_rel, host_child, true, fclus, 0UL, drv->write_gen);
                } else {
                    tn->seen_in_walk = true;
                    tn->first_cluster = fclus;
                }
                vfat_sync_walk_dir(drv, fclus, dos_rel, host_child, depth + 1U, any_in_flight);
            } else {
                /* Regular file */
                uint64_t max_gen = 0ULL;
                if (!vfat_chain_valid_and_max_gen(drv, fclus, fsize, &max_gen)) {
                    *any_in_flight = true;
                    if (tn != NULL) {
                        tn->seen_in_walk = true;
                    }
                    continue;
                }

                if (tn == NULL) {
                    /* An untracked host entry of the same name is never overwritten. */
                    if (vfat_host_kind(host_child) != VFAT_HOST_NONE) {
                        vfat_warn_collision(host_child);
                        vfat_keep_renamed_source(drv, fclus);
                        continue;
                    }
                    if (vfat_write_chain_to_host_file(drv, fclus, fsize, host_child)) {
                        (void)vfat_add_tracked(drv, dos_rel, host_child, false, fclus, fsize, max_gen);
                    } else {
                        vfat_warn_write_failed(host_child);
                    }
                } else {
                    bool changed = (tn->file_size != fsize) ||
                                   (tn->first_cluster != fclus) ||
                                   (max_gen > tn->synced_gen);
                    tn->seen_in_walk = true;
                    if (changed) {
                        int upd = vfat_update_host_file_in_place(drv, tn, fclus, fsize);
                        if (upd < 0) {
                            upd = vfat_write_chain_to_host_file(drv, fclus, fsize, tn->host_path) ? 1 : 0;
                        }
                        if (upd == 1) {
                            vfat_file_id_from_path(tn->host_path, &tn->host_id);
                            tn->file_size = fsize;
                            tn->first_cluster = fclus;
                            tn->synced_gen = max_gen;
                        } else {
                            vfat_warn_write_failed(tn->host_path);
                        }
                    }
                }
            }
        }

        if (dir_cluster == 0U) {
            break;
        }
        cur_c = vfat_fat16_get(drv, cur_c);
        if (cur_c >= 0xFFF8U) {
            break;
        }
    }

done_dir:
    free(cbuf);
}

static void vfat_sync_to_host(vfat_dir_drive_t *drv) {
    bool any_in_flight = false;
    size_t i;

    if (drv->read_only) {
        return;
    }
    drv->sync_collision = false;

    for (i = 0U; i < drv->tracked_count; ++i) {
        drv->tracked[i].seen_in_walk = false;
    }

    vfat_sync_walk_dir(drv, 0U, "", drv->root_path, 0U, &any_in_flight);

    /* Remove files deleted by DOS (two-pass: files first, then dirs deepest-first).
     * Preserve any still-allocated backing clusters (e.g. DOS REN) in dirty cache before unlink. */
    for (i = 0U; i < drv->tracked_count; ++i) {
        if ((!drv->tracked[i].seen_in_walk) && (!drv->tracked[i].is_dir)) {
            uint16_t c;
            for (c = 2U; c < (uint16_t)(drv->num_clusters + 2U); ++c) {
                if ((drv->backing[c].kind == (uint8_t)VFAT_BACKING_FILE) &&
                    (drv->backing[c].file_index < drv->backing_file_count) &&
                    (strcmp(drv->backing_files[drv->backing[c].file_index].host_path,
                            drv->tracked[i].host_path) == 0) &&
                    (vfat_fat16_get(drv, c) != 0x0000U)) {
                    (void)vfat_get_or_create_dirty(drv, c);
                }
            }
            vfat_rd_close(drv);
            drv->fp_dirty = true;
            vfat_host_unlink(drv->tracked[i].host_path);
        }
    }
    for (i = drv->tracked_count; i > 0U; --i) {
        size_t idx = i - 1U;
        if ((!drv->tracked[idx].seen_in_walk) && drv->tracked[idx].is_dir) {
            drv->fp_dirty = true;
            vfat_host_rmdir(drv->tracked[idx].host_path);
        }
    }

    /* Compact tracked array */
    {
        size_t dst = 0U;
        for (i = 0U; i < drv->tracked_count; ++i) {
            if (drv->tracked[i].seen_in_walk) {
                if (dst != i) {
                    drv->tracked[dst] = drv->tracked[i];
                }
                dst += 1U;
            }
        }
        drv->tracked_count = dst;
        drv->tracked_hash_cap = 0U; /* indices moved */
    }
    vfat_rd_close(drv);

    drv->has_in_flight_writes = any_in_flight;

    /* Update expected host fingerprint so our own DOS writes never trigger MEDIA_CHANGED */
    /* After a collision keep the old fingerprint so the next media check sees the host
     * change and rebuilds from the host (host wins). */
    if ((!any_in_flight) && (!drv->sync_collision) && drv->fp_dirty) {
        drv->fp_dirty = false;
        drv->host_fingerprint = compute_host_fingerprint(drv->root_path, NULL);
        drv->last_scan_ms = vfat_now_ms();
    }
}

/* =========================================================================
 * Public Virtual FAT16 Storage Operations
 * ========================================================================= */

vfat_dir_drive_t *vfat_dir_open(
    const char *root_path,
    bool read_only,
    const char *volume_label
) {
    vfat_dir_drive_t *drv;
    const char *base_name;

    if (!vfat_path_is_dir(root_path)) {
        fprintf(stderr, "opensvr: error: not a folder: '%s'\n",
                (root_path != NULL) ? root_path : "");
        return NULL;
    }

    drv = (vfat_dir_drive_t *)calloc(1U, sizeof(vfat_dir_drive_t));
    if (drv == NULL) {
        fprintf(stderr, "opensvr: error: out of memory\n");
        return NULL;
    }

    vfat_copy_str(drv->root_path, sizeof(drv->root_path), root_path);
    /* Strip trailing slashes (except "/" or "X:\") */
    {
        size_t rlen = strlen(drv->root_path);
        while ((rlen > 1U) &&
               ((drv->root_path[rlen - 1U] == '/') || (drv->root_path[rlen - 1U] == '\\'))) {
#if defined(_WIN32)
            if ((rlen == 3U) && (drv->root_path[1] == ':')) {
                break;
            }
#endif
            drv->root_path[--rlen] = '\0';
        }
    }
    drv->read_only = read_only;
    drv->volume_serial = 0x56464154UL; /* "VFAT" */

    if ((volume_label != NULL) && (volume_label[0] != '\0')) {
        base_name = volume_label;
    } else {
        const char *slash = strrchr(drv->root_path, '/');
        const char *bslash = strrchr(drv->root_path, '\\');
        if ((bslash != NULL) && ((slash == NULL) || (bslash > slash))) {
            slash = bslash;
        }
        base_name = ((slash != NULL) && (slash[1] != '\0')) ? (slash + 1) : "OPENLNK_DIR";
    }
    {
        size_t pos = 0U;
        const char *p = base_name;
        memset(drv->volume_label, 0, sizeof(drv->volume_label));
        while ((*p != '\0') && (pos < 11U)) {
            if (vfat_is_valid_dos_char(*p)) {
                drv->volume_label[pos++] = (char)toupper((unsigned char)*p);
            }
            ++p;
        }
        if (pos == 0U) {
            strcpy(drv->volume_label, "OPENLNK_DIR");
        }
    }

    if (!vfat_rebuild_from_host(drv)) {
        fprintf(stderr, "opensvr: error: out of memory while reading the folder '%s'\n", root_path);
        free(drv);
        return NULL;
    }
    return drv;
}

void vfat_dir_close(vfat_dir_drive_t *drv) {
    if (drv == NULL) {
        return;
    }
    if (!drv->read_only) {
        vfat_sync_to_host(drv);
    }
    vfat_clear_image_state(drv);
    free(drv);
}

uint16_t vfat_dir_get_info(vfat_dir_drive_t *drv, olnk_drive_info_t *out_info) {
    if ((drv == NULL) || (out_info == NULL)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    *out_info = drv->info;
    return OLNK_DOS_STATUS_DONE;
}

uint16_t vfat_dir_media_check(
    vfat_dir_drive_t *drv,
    uint8_t media_descriptor,
    uint8_t *out_media_status,
    olnk_drive_info_t *out_info
) {
    uint64_t now;
    (void)media_descriptor;

    if ((drv == NULL) || (out_media_status == NULL) || (out_info == NULL)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }

    now = vfat_now_ms();
    if ((!drv->has_in_flight_writes) && ((now - drv->last_scan_ms) >= VFAT_RESCAN_MIN_MS)) {
        uint64_t fp = compute_host_fingerprint(drv->root_path, NULL);
        drv->last_scan_ms = now;
        if (fp != drv->host_fingerprint) {
            drv->volume_serial += 1UL;
            if (vfat_rebuild_from_host(drv)) {
                drv->media_changed_pending = true;
            }
        }
    }

    *out_info = drv->info;
    if (drv->media_changed_pending) {
        drv->media_changed_pending = false;
        *out_media_status = (uint8_t)OLNK_MEDIA_CHANGED;
    } else {
        *out_media_status = (uint8_t)OLNK_MEDIA_UNCHANGED;
    }
    return OLNK_DOS_STATUS_DONE;
}

uint16_t vfat_dir_build_bpb(
    vfat_dir_drive_t *drv,
    uint8_t media_descriptor,
    olnk_dos_bpb_t *out_bpb
) {
    (void)media_descriptor;
    if ((drv == NULL) || (out_bpb == NULL)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    *out_bpb = drv->info.bpb;
    return OLNK_DOS_STATUS_DONE;
}

static void vfat_read_one_sector(vfat_dir_drive_t *drv, uint32_t lba, uint8_t out_sec[VFAT_BPS]) {
    if (lba == 0UL) {
        memcpy(out_sec, drv->vbr, VFAT_BPS);
        return;
    }
    if ((lba >= drv->fat1_lba) && (lba < drv->fat2_lba)) {
        size_t off = (size_t)(lba - drv->fat1_lba) * VFAT_BPS;
        memcpy(out_sec, &drv->fat1[off], VFAT_BPS);
        return;
    }
    if ((lba >= drv->fat2_lba) && (lba < drv->root_lba)) {
        size_t off = (size_t)(lba - drv->fat2_lba) * VFAT_BPS;
        memcpy(out_sec, &drv->fat2[off], VFAT_BPS);
        return;
    }
    if ((lba >= drv->root_lba) && (lba < drv->data_lba)) {
        size_t off = (size_t)(lba - drv->root_lba) * VFAT_BPS;
        memcpy(out_sec, &drv->root_dir[off], VFAT_BPS);
        return;
    }
    if (lba < drv->total_sectors) {
        uint32_t rel = lba - drv->data_lba;
        uint16_t cluster = (uint16_t)(2UL + (rel / (uint32_t)drv->spc));
        uint32_t sec_in_cluster = rel % (uint32_t)drv->spc;
        vfat_dirty_cluster_t *dc = vfat_find_dirty(drv, cluster);

        if (dc != NULL) {
            memcpy(out_sec, &dc->data[(size_t)sec_in_cluster * VFAT_BPS], VFAT_BPS);
            return;
        }
        vfat_read_clean_part(drv, cluster, sec_in_cluster * VFAT_BPS, VFAT_BPS, out_sec);
        return;
    }
    memset(out_sec, 0, VFAT_BPS);
}

uint16_t vfat_dir_read_sectors(
    vfat_dir_drive_t *drv,
    uint32_t start_lba,
    uint16_t sector_count,
    uint8_t *out_buf,
    uint16_t *out_transferred
) {
    uint32_t end_lba;
    uint16_t i;

    if (out_transferred != NULL) {
        *out_transferred = 0U;
    }
    if ((drv == NULL) || (out_buf == NULL) || (sector_count == 0U)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_READ_FAULT);
    }
    end_lba = start_lba + (uint32_t)sector_count;
    if ((end_lba < start_lba) || (end_lba > drv->total_sectors)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_SECTOR_NOT_FOUND);
    }

    for (i = 0U; i < sector_count; ++i) {
        vfat_read_one_sector(drv, start_lba + (uint32_t)i, &out_buf[(size_t)i * VFAT_BPS]);
    }
    vfat_rd_close(drv);

    if (out_transferred != NULL) {
        *out_transferred = sector_count;
    }
    return OLNK_DOS_STATUS_DONE;
}

uint16_t vfat_dir_write_sectors(
    vfat_dir_drive_t *drv,
    uint32_t start_lba,
    uint16_t sector_count,
    const uint8_t *in_buf,
    uint16_t *out_transferred,
    bool verify
) {
    uint32_t end_lba;
    uint16_t i;
    (void)verify;

    if (out_transferred != NULL) {
        *out_transferred = 0U;
    }
    if (drv == NULL) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (drv->read_only) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT);
    }
    if ((in_buf == NULL) || (sector_count == 0U)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT);
    }
    end_lba = start_lba + (uint32_t)sector_count;
    if ((end_lba < start_lba) || (end_lba > drv->total_sectors)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_SECTOR_NOT_FOUND);
    }

    drv->write_gen += 1ULL;

    for (i = 0U; i < sector_count; ++i) {
        uint32_t lba = start_lba + (uint32_t)i;
        const uint8_t *src = &in_buf[(size_t)i * VFAT_BPS];

        if (lba == 0UL) {
            /* Keep virtual VBR intact */
            continue;
        }
        if ((lba >= drv->fat1_lba) && (lba < drv->fat2_lba)) {
            size_t off = (size_t)(lba - drv->fat1_lba) * VFAT_BPS;
            memcpy(&drv->fat1[off], src, VFAT_BPS);
            continue;
        }
        if ((lba >= drv->fat2_lba) && (lba < drv->root_lba)) {
            size_t off = (size_t)(lba - drv->fat2_lba) * VFAT_BPS;
            memcpy(&drv->fat2[off], src, VFAT_BPS);
            continue;
        }
        if ((lba >= drv->root_lba) && (lba < drv->data_lba)) {
            size_t off = (size_t)(lba - drv->root_lba) * VFAT_BPS;
            memcpy(&drv->root_dir[off], src, VFAT_BPS);
            continue;
        }
        if (lba < drv->total_sectors) {
            uint32_t rel = lba - drv->data_lba;
            uint16_t cluster = (uint16_t)(2UL + (rel / (uint32_t)drv->spc));
            uint32_t sec_in_cluster = rel % (uint32_t)drv->spc;
            vfat_dirty_cluster_t *dc = vfat_get_or_create_dirty(drv, cluster);
            if (dc == NULL) {
                vfat_rd_close(drv);
                return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT);
            }
            memcpy(&dc->data[(size_t)sec_in_cluster * VFAT_BPS], src, VFAT_BPS);
            dc->dirty_gen = drv->write_gen;
        }
    }

    vfat_rd_close(drv);
    vfat_sync_to_host(drv);

    if (out_transferred != NULL) {
        *out_transferred = sector_count;
    }
    return OLNK_DOS_STATUS_DONE;
}

uint16_t vfat_dir_set_media_id(vfat_dir_drive_t *drv, const olnk_generic_ioctl_mid_t *mid) {
    if ((drv == NULL) || (mid == NULL)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (drv->read_only) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT);
    }
    drv->volume_serial = mid->serial_number;
    olnk_write_u32_le(&drv->vbr[39], mid->serial_number);
    memcpy(&drv->vbr[43], mid->volume_label, 11U);
    olnk_label_trim_copy(drv->volume_label, sizeof(drv->volume_label), (const char *)mid->volume_label, 11U);
    (void)olnk_fat_parse_vbr(drv->vbr, &drv->info);
    drv->info.write_protected = drv->read_only;
    drv->info.removable = true;
    return OLNK_DOS_STATUS_DONE;
}
