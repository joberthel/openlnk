#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

/* cleanroom/desktop/cli_tree.c - see cli_tree.h */

#include "cli_tree.h"
#include "cli_out.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

/* The 8.3 conversion of the transfer module (name part of a path -> "NAME.EXT"). */
#include "cli_xfer.h"

/* ---- Pure helpers ------------------------------------------------------------- */

int cli_tree_join(char *out, size_t cap, const char *dir, const char *name) {
    size_t dl = strlen(dir);
    size_t nl = strlen(name);
    size_t sep = (dl > 0U) ? 1U : 0U;
    if ((cap == 0U) || ((dl + sep + nl) >= cap)) {
        return 0; /* does not fit */
    }
    memmove(out, dir, dl); /* memmove: out may alias dir */
    if (sep != 0U) {
        out[dl] = '/';
    }
    memcpy(out + dl + sep, name, nl);
    out[dl + sep + nl] = '\0';
    return (dl + sep + nl) > 0U;
}

size_t cli_tree_dos_path_len(const char *base_dos, const char *rel) {
    size_t n = 1U + strlen(rel);
    if (base_dos[0] != '\0') {
        n += 1U + strlen(base_dos);
    }
    return n;
}

typedef struct {
    const char *name;
    size_t idx;
} name_idx_t;

static int cmp_name_idx(const void *x, const void *y) {
    const name_idx_t *a = (const name_idx_t *)x;
    const name_idx_t *b = (const name_idx_t *)y;
    int c = strcmp(a->name, b->name);
    if (c != 0) {
        return c;
    }
    return (a->idx < b->idx) ? -1 : ((a->idx > b->idx) ? 1 : 0);
}

int cli_tree_find_clash(const char *const *names83, size_t n, size_t *a, size_t *b) {
    name_idx_t *v;
    size_t m = 0U;
    size_t k;
    int found = 0;

    if (n < 2U) {
        return 0;
    }
    v = (name_idx_t *)malloc(n * sizeof(*v));
    if (v == NULL) {
        return 0;
    }
    for (k = 0U; k < n; ++k) {
        if (names83[k] != NULL) {
            v[m].name = names83[k];
            v[m].idx = k;
            ++m;
        }
    }
    qsort(v, m, sizeof(*v), cmp_name_idx);
    for (k = 1U; k < m; ++k) {
        if (strcmp(v[k - 1U].name, v[k].name) == 0) {
            *a = v[k - 1U].idx;
            *b = v[k].idx;
            found = 1;
            break;
        }
    }
    free(v);
    return found;
}

/* ---- Lists ----------------------------------------------------------------------- */

void cli_tree_free(cli_tree_t *t) {
    size_t k;
    for (k = 0U; k < t->count; ++k) {
        free(t->items[k].rel);
        free(t->items[k].rel83);
    }
    free(t->items);
    memset(t, 0, sizeof(*t));
}

const char *cli_tree_dos_rel(const cli_tree_item_t *it) {
    return (it->rel83 != NULL) ? it->rel83 : it->rel;
}

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1U;
    char *p = (char *)malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

/* Appends an item (copies the strings). Returns 0, or -1 after reporting. */
static int tree_add(cli_tree_t *t, const char *rel, const char *rel83, int is_dir, uint32_t size, size_t parent) {
    cli_tree_item_t *it;

    if (t->count >= CLI_TREE_MAX_ITEMS) {
        cli_error("the folder has more than %lu files and folders", (unsigned long)CLI_TREE_MAX_ITEMS);
        return -1;
    }
    if (t->count == t->cap) {
        size_t ncap = (t->cap == 0U) ? 64U : (t->cap * 2U);
        cli_tree_item_t *n = (cli_tree_item_t *)realloc(t->items, ncap * sizeof(*n));
        if (n == NULL) {
            cli_error("out of memory while reading the folder tree");
            return -1;
        }
        t->items = n;
        t->cap = ncap;
    }
    it = &t->items[t->count];
    memset(it, 0, sizeof(*it));
    it->rel = dup_str(rel);
    it->rel83 = (rel83 != NULL) ? dup_str(rel83) : NULL;
    if ((it->rel == NULL) || ((rel83 != NULL) && (it->rel83 == NULL))) {
        free(it->rel);
        free(it->rel83);
        cli_error("out of memory while reading the folder tree");
        return -1;
    }
    it->is_dir = is_dir;
    it->size = size;
    it->parent = parent;
    t->count += 1U;
    if (is_dir) {
        t->dirs += 1UL;
    } else {
        t->files += 1UL;
        t->total_bytes += (uint64_t)size;
    }
    return 0;
}

void cli_tree_issues_init(cli_tree_issues_t *s) {
    memset(s, 0, sizeof(*s));
}

void cli_tree_issues_add(cli_tree_issues_t *s, const char *fmt, ...) {
    va_list ap;
    s->total += 1UL;
    if (s->stored < CLI_TREE_REPORT_LINES) {
        va_start(ap, fmt);
        (void)vsnprintf(s->lines[s->stored], sizeof(s->lines[0]), fmt, ap);
        va_end(ap);
        s->stored += 1U;
    }
}

void cli_tree_issues_print(const cli_tree_issues_t *s, size_t max) {
    size_t k;
    size_t shown = (s->stored < max) ? s->stored : max;
    for (k = 0U; k < shown; ++k) {
        fprintf(stderr, "  %s\n", s->lines[k]);
    }
    if (s->total > (unsigned long)shown) {
        fprintf(stderr, "  ... and %lu more\n", s->total - (unsigned long)shown);
    }
}

/* ---- Local tree --------------------------------------------------------------------- */

enum { LK_FILE = 1, LK_DIR = 2, LK_LINK = 3, LK_OTHER = 4 };

typedef struct {
    char *name;
    int kind;
    uint64_t size;
} local_ent_t;

static void free_ents(local_ent_t *e, size_t n) {
    size_t k;
    for (k = 0U; k < n; ++k) {
        free(e[k].name);
    }
    free(e);
}

static int cmp_ent(const void *x, const void *y) {
    const local_ent_t *a = (const local_ent_t *)x;
    const local_ent_t *b = (const local_ent_t *)y;
    int ad = (a->kind == LK_DIR);
    int bd = (b->kind == LK_DIR);
    if (ad != bd) {
        return ad ? -1 : 1; /* folders first */
    }
    return strcmp(a->name, b->name);
}

static int ents_push(local_ent_t **v, size_t *n, size_t *cap, const char *name, int kind, uint64_t size) {
    if (*n == *cap) {
        size_t ncap = (*cap == 0U) ? 32U : (*cap * 2U);
        local_ent_t *nv = (local_ent_t *)realloc(*v, ncap * sizeof(*nv));
        if (nv == NULL) {
            return -1;
        }
        *v = nv;
        *cap = ncap;
    }
    (*v)[*n].name = dup_str(name);
    if ((*v)[*n].name == NULL) {
        return -1;
    }
    (*v)[*n].kind = kind;
    (*v)[*n].size = size;
    *n += 1U;
    return 0;
}

/* Lists one local folder (without "." and ".."), sorted. Returns 0, or -1 after reporting. */
static int list_local_dir(const char *path, local_ent_t **out, size_t *count) {
    local_ent_t *v = NULL;
    size_t n = 0U;
    size_t cap = 0U;
#if defined(_WIN32)
    char pat[2100];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    if (snprintf(pat, sizeof(pat), "%s\\*", path) >= (int)sizeof(pat)) {
        cli_error("path too long: %s", path);
        return -1;
    }
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        cli_error("cannot read folder '%s' (Windows error %lu)", path, (unsigned long)GetLastError());
        return -1;
    }
    do {
        int kind;
        uint64_t size;
        if ((strcmp(fd.cFileName, ".") == 0) || (strcmp(fd.cFileName, "..") == 0)) {
            continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0UL) {
            kind = LK_LINK;
        } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0UL) {
            kind = LK_DIR;
        } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) != 0UL) {
            kind = LK_OTHER;
        } else {
            kind = LK_FILE;
        }
        size = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
        if (ents_push(&v, &n, &cap, fd.cFileName, kind, size) != 0) {
            FindClose(h);
            free_ents(v, n);
            cli_error("out of memory while reading '%s'", path);
            return -1;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(path);
    struct dirent *de;

    if (d == NULL) {
        cli_error("cannot read folder '%s': %s", path, strerror(errno));
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        char full[2100];
        struct stat st;
        int kind;
        if ((strcmp(de->d_name, ".") == 0) || (strcmp(de->d_name, "..") == 0)) {
            continue;
        }
        if (snprintf(full, sizeof(full), "%s/%s", path, de->d_name) >= (int)sizeof(full)) {
            closedir(d);
            free_ents(v, n);
            cli_error("path too long: %s/%s", path, de->d_name);
            return -1;
        }
        if (lstat(full, &st) != 0) {
            closedir(d);
            free_ents(v, n);
            cli_error("cannot read '%s': %s", full, strerror(errno));
            return -1;
        }
        if (S_ISLNK(st.st_mode)) {
            kind = LK_LINK;
        } else if (S_ISDIR(st.st_mode)) {
            kind = LK_DIR;
        } else if (S_ISREG(st.st_mode)) {
            kind = LK_FILE;
        } else {
            kind = LK_OTHER;
        }
        if (ents_push(&v, &n, &cap, de->d_name, kind, (uint64_t)st.st_size) != 0) {
            closedir(d);
            free_ents(v, n);
            cli_error("out of memory while reading '%s'", path);
            return -1;
        }
    }
    closedir(d);
#endif
    if (n > 1U) {
        qsort(v, n, sizeof(*v), cmp_ent);
    }
    *out = v;
    *count = n;
    return 0;
}

static int walk_local(const char *root, const char *rel, const char *rel83, int depth, size_t parent_idx,
                      cli_tree_t *t, cli_tree_issues_t *bad) {
    char path[2048];
    local_ent_t *ents = NULL;
    size_t n = 0U;
    char (*n83)[16] = NULL;
    const char **names = NULL;
    size_t k;
    int rc = 0;

    if (cli_tree_join(path, sizeof(path), root, rel) == 0) {
        cli_error("path too long: %s/%s", root, rel);
        return -1;
    }
    if (list_local_dir(path, &ents, &n) != 0) {
        return -1;
    }
    if (n == 0U) {
        return 0;
    }
    n83 = (char (*)[16])calloc(n, sizeof(*n83));
    names = (const char **)calloc(n, sizeof(*names));
    if ((n83 == NULL) || (names == NULL)) {
        cli_error("out of memory while reading '%s'", path);
        rc = -1;
        goto out;
    }

    /* Names first: every folder is judged as a whole, so that all problems are reported together. */
    for (k = 0U; k < n; ++k) {
        char child[1024];
        if ((ents[k].kind != LK_FILE) && (ents[k].kind != LK_DIR)) {
            continue;
        }
        if ((strpbrk(ents[k].name, "/\\") == NULL) && cli_xfer_local_to_83(ents[k].name, n83[k], sizeof(n83[k]))) {
            names[k] = n83[k];
        } else {
            n83[k][0] = '\0';
            (void)cli_tree_join(child, sizeof(child), rel, ents[k].name);
            cli_tree_issues_add(bad, "%s/%s  (not a valid DOS 8.3 name)", root, child);
        }
    }
    {
        size_t a;
        size_t b;
        while (cli_tree_find_clash(names, n, &a, &b)) {
            char pa[1024];
            char pb[1024];
            (void)cli_tree_join(pa, sizeof(pa), rel, ents[a].name);
            (void)cli_tree_join(pb, sizeof(pb), rel, ents[b].name);
            cli_tree_issues_add(bad, "%s/%s and %s/%s  (both become %s)", root, pa, root, pb, names[a]);
            names[b] = NULL; /* look for further clashes with the same name */
        }
    }
    /* find_clash above dropped the later clashing names; rebuild what is usable below. */
    for (k = 0U; k < n; ++k) {
        char child[1024];
        char child83[1024];
        int is_dir;

        if ((ents[k].kind == LK_LINK) || (ents[k].kind == LK_OTHER)) {
            (void)cli_tree_join(child, sizeof(child), rel, ents[k].name);
#if defined(_WIN32)
            cli_warn("skipped %s: %s/%s", (ents[k].kind == LK_LINK) ? "link or placeholder" : "special file", root, child);
#else
            cli_warn("skipped %s: %s/%s", (ents[k].kind == LK_LINK) ? "symbolic link" : "special file", root, child);
#endif
            t->skipped += 1UL;
            continue;
        }
        if (n83[k][0] == '\0') {
            continue; /* not a DOS name: already reported */
        }
        is_dir = (ents[k].kind == LK_DIR);
        if (!is_dir && (ents[k].size > 0xFFFFFFFFULL)) {
            (void)cli_tree_join(child, sizeof(child), rel, ents[k].name);
            cli_tree_issues_add(bad, "%s/%s  (file is larger than 4 GB)", root, child);
            continue;
        }
        if (!cli_tree_join(child, sizeof(child), rel, ents[k].name) ||
            !cli_tree_join(child83, sizeof(child83), rel83, n83[k])) {
            cli_error("path too long: %s/%s", rel, ents[k].name);
            rc = -1;
            goto out;
        }
        if (is_dir && ((depth + 1) > CLI_TREE_MAX_DEPTH)) {
            cli_tree_issues_add(bad, "%s/%s  (folders are nested too deeply for DOS)", root, child);
            continue;
        }
        if (tree_add(t, child, child83, is_dir, is_dir ? 0UL : (uint32_t)ents[k].size, parent_idx) != 0) {
            rc = -1;
            goto out;
        }
        if (is_dir && (walk_local(root, child, child83, depth + 1, t->count - 1U, t, bad) != 0)) {
            rc = -1;
            goto out;
        }
    }
out:
    free(n83);
    free((void *)names);
    free_ents(ents, n);
    return rc;
}

int cli_tree_scan_local(const char *root, cli_tree_t *t, cli_tree_issues_t *bad) {
    memset(t, 0, sizeof(*t));
    if (walk_local(root, "", "", 1, CLI_TREE_NO_PARENT, t, bad) != 0) {
        cli_tree_free(t);
        return -1;
    }
    return 0;
}

void cli_tree_check_dos_paths(const cli_tree_t *t, const char *local_root, const char *base_dos,
                              cli_tree_issues_t *bad) {
    size_t k;
    size_t blen = (base_dos[0] != '\0') ? (1U + strlen(base_dos)) : 0U;

    if (blen > (size_t)CLI_TREE_DOS_PATH_MAX) {
        cli_tree_issues_add(bad, "%s  (DOS path \\%s is %lu characters)", local_root, base_dos, (unsigned long)blen);
    }
    for (k = 0U; k < t->count; ++k) {
        size_t len = cli_tree_dos_path_len(base_dos, cli_tree_dos_rel(&t->items[k]));
        if ((len > (size_t)CLI_TREE_DOS_PATH_MAX) && (blen <= (size_t)CLI_TREE_DOS_PATH_MAX)) {
            cli_tree_issues_add(bad, "%s/%s  (DOS path would be %lu characters)", local_root, t->items[k].rel,
                                (unsigned long)len);
        }
    }
}

/* ---- Remote tree --------------------------------------------------------------------- */

static int (*g_stop_check)(void) = NULL;

void cli_tree_set_stop_check(int (*fn)(void)) {
    g_stop_check = fn;
}

#if !defined(_WIN32)
/* Code page 437 above 0x7F (the same table as the --dir share of opensvr). */
static const uint16_t cp437_high[128] = {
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

static int is_device_base(const char *b, size_t n) {
    static const char *const fixed[] = { "CON", "PRN", "AUX", "NUL" };
    size_t i;
    char u[5];
    if ((n != 3U) && (n != 4U)) {
        return 0;
    }
    for (i = 0U; i < n; ++i) {
        u[i] = (b[i] >= 'a' && b[i] <= 'z') ? (char)(b[i] - 'a' + 'A') : b[i];
    }
    u[n] = '\0';
    for (i = 0U; i < 4U; ++i) {
        if ((n == 3U) && (strcmp(u, fixed[i]) == 0)) {
            return 1;
        }
    }
    return (n == 4U) && (u[3] >= '1') && (u[3] <= '9') && ((strncmp(u, "COM", 3) == 0) || (strncmp(u, "LPT", 3) == 0));
}

int cli_tree_local_name(const uint8_t raw[11], char *out, size_t cap, const char **why) {
    uint8_t b[11];
    size_t base_end = 8U;
    size_t ext_end = 11U;
    size_t n = 0U;
    size_t i;
    char asc_base[9];

    memcpy(b, raw, 11U);
    if (b[0] == 0x05U) {
        b[0] = 0xE5U; /* the marker for a name that starts with 0xE5 */
    }
    while ((base_end > 0U) && (b[base_end - 1U] == ' ')) {
        base_end -= 1U;
    }
    while ((ext_end > 8U) && (b[ext_end - 1U] == ' ')) {
        ext_end -= 1U;
    }
    if ((base_end == 0U) && (ext_end == 8U)) {
        *why = "empty name";
        return 0;
    }
    if ((base_end == 0U) || (b[0] == '.') || (b[0] == ' ')) {
        *why = "name starts with a dot or a space";
        return 0;
    }
    for (i = 0U; i < 11U; ++i) {
        if ((i >= base_end) && (i < 8U)) {
            continue;
        }
        if ((i >= ext_end) && (i >= 8U)) {
            break;
        }
        if (i == 8U) {
            if (n + 1U >= cap) {
                *why = "name too long";
                return 0;
            }
            out[n++] = '.';
        }
        {
            unsigned char c = b[i];
            if ((c < 0x20U) || (c == 0x7FU) || (strchr("\"*/:<>?\\|", (int)c) != NULL)) {
                *why = "name has characters that cannot be used in file names";
                return 0;
            }
            if (c < 0x80U) {
                if (n + 1U >= cap) {
                    *why = "name too long";
                    return 0;
                }
                out[n++] = (char)c;
            } else {
#if defined(_WIN32)
                *why = "name has non-ASCII characters (not supported on Windows)";
                return 0;
#else
                uint16_t u = cp437_high[c - 0x80U];
                if (n + 3U >= cap) {
                    *why = "name too long";
                    return 0;
                }
                if (u < 0x800U) {
                    out[n++] = (char)(0xC0U | (u >> 6U));
                    out[n++] = (char)(0x80U | (u & 0x3FU));
                } else {
                    out[n++] = (char)(0xE0U | (u >> 12U));
                    out[n++] = (char)(0x80U | ((u >> 6U) & 0x3FU));
                    out[n++] = (char)(0x80U | (u & 0x3FU));
                }
#endif
            }
        }
    }
    out[n] = '\0';
    memcpy(asc_base, b, base_end);
    asc_base[base_end] = '\0';
    if (is_device_base(asc_base, base_end)) {
        *why = "name is reserved on Windows";
        return 0;
    }
    return 1;
}

static void lower_copy(char *dst, size_t cap, const char *src) {
    size_t i;
    for (i = 0U; (src[i] != '\0') && (i + 1U < cap); ++i) {
        dst[i] = ((src[i] >= 'A') && (src[i] <= 'Z')) ? (char)(src[i] - 'A' + 'a') : src[i];
    }
    dst[i] = '\0';
}

static int walk_remote(cli_tree_list_fn list, void *ud, uint16_t cluster, const char *label,
                       const char *rel, const char *shown, int depth, size_t parent_idx,
                       cli_tree_t *t, cli_tree_issues_t *bad) {
    view_list_t l = { NULL, 0U, 0U };
    char (*lname)[64] = NULL;
    char (*lower)[64] = NULL;
    const char **keys = NULL;
    unsigned char *ok = NULL;
    size_t k;
    int rc = 0;

    if ((g_stop_check != NULL) && (g_stop_check() != 0)) {
        return -1;
    }
    if (list(ud, cluster, &l) != 0) {
        view_list_free(&l);
        return -1;
    }
    view_list_sort(&l);
    if (l.count > 0U) {
        lname = (char (*)[64])calloc(l.count, sizeof(*lname));
        lower = (char (*)[64])calloc(l.count, sizeof(*lower));
        keys = (const char **)calloc(l.count, sizeof(*keys));
        ok = (unsigned char *)calloc(l.count, 1U);
        if ((lname == NULL) || (lower == NULL) || (keys == NULL) || (ok == NULL)) {
            cli_error("out of memory while reading the folder tree");
            rc = -1;
            goto out;
        }
    }
    /* Which names can be used here, and do two of them become the same name? */
    for (k = 0U; k < l.count; ++k) {
        const char *why = "";
        char sp[1024];
        if (cli_tree_local_name(l.items[k].raw83, lname[k], sizeof(lname[k]), &why)) {
            ok[k] = 1U;
            lower_copy(lower[k], sizeof(lower[k]), lname[k]);
            keys[k] = lower[k];
        } else {
            (void)cli_tree_join(sp, sizeof(sp), shown, l.items[k].name);
            cli_tree_issues_add(bad, "%s/%s  (%s)", label, sp, why);
        }
    }
    {
        size_t a;
        size_t b;
        while (cli_tree_find_clash(keys, l.count, &a, &b)) {
            char pa[1024];
            char pb[1024];
            (void)cli_tree_join(pa, sizeof(pa), shown, l.items[a].name);
            (void)cli_tree_join(pb, sizeof(pb), shown, l.items[b].name);
            cli_tree_issues_add(bad, "%s/%s and %s/%s  (become the same name here)", label, pa, label, pb);
            keys[b] = NULL;
            ok[b] = 0U;
        }
    }
    for (k = 0U; (k < l.count) && (rc == 0); ++k) {
        const view_entry_t *e = &l.items[k];
        char child[1024];
        char child_shown[1024];
        if (!ok[k]) {
            continue;
        }
        if (!cli_tree_join(child, sizeof(child), rel, lname[k]) ||
            !cli_tree_join(child_shown, sizeof(child_shown), shown, e->name)) {
            cli_error("folder path too long: %s/%s", rel, lname[k]);
            rc = -1;
            break;
        }
        if (e->is_dir && (depth >= CLI_TREE_MAX_DEPTH)) {
            cli_error("folders are nested too deeply: %s", child_shown);
            rc = -1;
            break;
        }
        if (tree_add(t, child, child_shown, e->is_dir, e->size, parent_idx) != 0) {
            rc = -1;
            break;
        }
        {
            cli_tree_item_t *it = &t->items[t->count - 1U];
            it->year = e->year;
            it->month = e->month;
            it->day = e->day;
            it->hour = e->hour;
            it->minute = e->minute;
            memcpy(it->raw83, e->raw83, 11U);
            it->cluster = e->cluster;
            it->dos_date = e->dos_date;
            it->dos_time = e->dos_time;
        }
        if (e->is_dir) {
            if (e->cluster < 2U) {
                cli_error("folder %s is damaged (it has no data)", child_shown);
                rc = -1;
                break;
            }
            rc = walk_remote(list, ud, e->cluster, label, child, child_shown, depth + 1, t->count - 1U, t, bad);
        }
    }
out:
    free(lname);
    free(lower);
    free((void *)keys);
    free(ok);
    view_list_free(&l);
    return rc;
}

int cli_tree_scan_remote(cli_tree_list_fn list, void *ud, uint16_t base_cluster, const char *label,
                         cli_tree_t *t, cli_tree_issues_t *bad) {
    memset(t, 0, sizeof(*t));
    if (walk_remote(list, ud, base_cluster, label, "", "", 1, CLI_TREE_NO_PARENT, t, bad) != 0) {
        cli_tree_free(t);
        return -1;
    }
    return 0;
}

/* ---- Self-test ------------------------------------------------------------------------- */

int cli_tree_self_test(void) {
    char out[32];
    const char *same[] = { "A.TXT", "B.TXT", "A.TXT" };
    const char *diff[] = { "A.TXT", "B.TXT", "A.TXT1" };
    const char *nulls[] = { "A.TXT", NULL, NULL, "B" };
    size_t a = 99U;
    size_t b = 99U;
    volatile size_t tiny = 5U; /* a buffer that is too small for "AB/CDE" */

    if (!cli_tree_join(out, sizeof(out), "", "A") || (strcmp(out, "A") != 0) ||
        !cli_tree_join(out, sizeof(out), "A/B", "C.TXT") || (strcmp(out, "A/B/C.TXT") != 0) ||
        cli_tree_join(out, tiny, "AB", "CDE")) {
        fprintf(stderr, "tree self-test: path joining failed\n");
        return 1;
    }
    if (!cli_tree_find_clash(same, 3U, &a, &b) || (a != 0U) || (b != 2U) ||
        cli_tree_find_clash(diff, 3U, &a, &b) || cli_tree_find_clash(nulls, 4U, &a, &b)) {
        fprintf(stderr, "tree self-test: 8.3 clash detection failed\n");
        return 1;
    }
    {
        const char *why = "";
        char nm[64];
        static const uint8_t ok1[11] = { 'R','E','A','D','M','E',' ',' ','T','X','T' };
        static const uint8_t ok2[11] = { 'N','O','E','X','T',' ',' ',' ',' ',' ',' ' };
        static const uint8_t bad1[11] = { 'C','O','N',' ',' ',' ',' ',' ','T','X','T' };
        static const uint8_t bad2[11] = { '.','.','/','.','.','/','P','W','.','N',' ' };
        static const uint8_t bad3[11] = { ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ' };
        static const uint8_t bad4[11] = { 'A',0x07,' ',' ',' ',' ',' ',' ',' ',' ',' ' };
        static const uint8_t bad5[11] = { 'L','P','T','1',' ',' ',' ',' ',' ',' ',' ' };
        static const uint8_t bad6[11] = { '.',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ' };
        if (!cli_tree_local_name(ok1, nm, sizeof(nm), &why) || (strcmp(nm, "README.TXT") != 0) ||
            !cli_tree_local_name(ok2, nm, sizeof(nm), &why) || (strcmp(nm, "NOEXT") != 0) ||
            cli_tree_local_name(bad1, nm, sizeof(nm), &why) || cli_tree_local_name(bad2, nm, sizeof(nm), &why) ||
            cli_tree_local_name(bad3, nm, sizeof(nm), &why) || cli_tree_local_name(bad4, nm, sizeof(nm), &why) ||
            cli_tree_local_name(bad5, nm, sizeof(nm), &why) || cli_tree_local_name(bad6, nm, sizeof(nm), &why)) {
            fprintf(stderr, "tree self-test: local names from DOS entries failed\n");
            return 1;
        }
#if !defined(_WIN32)
        {
            static const uint8_t hi[11] = { 'M', 0x9A, 'L', 'L', ' ', ' ', ' ', ' ', 'T', 'X', 'T' };
            if (!cli_tree_local_name(hi, nm, sizeof(nm), &why) || (strcmp(nm, "M\xC3\x9CLL.TXT") != 0)) {
                fprintf(stderr, "tree self-test: CP437 name failed\n");
                return 1;
            }
        }
#endif
    }
    /* "\GAMES\DOOM\DOOM.EXE" is 20 characters; the root of the drive adds nothing. */
    if ((cli_tree_dos_path_len("GAMES", "DOOM/DOOM.EXE") != 20U) ||
        (cli_tree_dos_path_len("", "A.TXT") != 6U) || (cli_tree_dos_path_len("", "") != 1U)) {
        fprintf(stderr, "tree self-test: DOS path length failed\n");
        return 1;
    }
    {
        cli_tree_t t;
        cli_tree_issues_t bad;
        char longbase[80];
        memset(&t, 0, sizeof(t));
        if (tree_add(&t, "A/B.TXT", "A/B.TXT", 0, 5UL, CLI_TREE_NO_PARENT) != 0) {
            return 1;
        }
        memset(longbase, 'X', 60U);
        longbase[60] = '\0';
        cli_tree_issues_init(&bad);
        cli_tree_check_dos_paths(&t, "src", "GAMES", &bad);
        if (bad.total != 0UL) {
            fprintf(stderr, "tree self-test: short path rejected\n");
            cli_tree_free(&t);
            return 1;
        }
        cli_tree_check_dos_paths(&t, "src", longbase, &bad); /* 61 + 8 characters */
        cli_tree_free(&t);
        if (bad.total != 1UL) {
            fprintf(stderr, "tree self-test: long path accepted\n");
            return 1;
        }
    }
    return 0;
}
