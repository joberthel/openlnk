/* cleanroom/desktop/cli_tree.h
 *
 * Folder trees for `get -r` and `put -r` of openlnk: walking a local folder
 * or (through a callback) a folder of the DOS PC into a flat list, in the
 * order the entries must be created (a folder before its contents, folders
 * before files, each group sorted by name), plus the checks that must pass
 * before the first byte is transferred.
 *
 * Memory is proportional to the number of entries (at most CLI_TREE_MAX_ITEMS);
 * recursion depth is at most CLI_TREE_MAX_DEPTH, which is what a DOS path of
 * 64 characters allows.
 */
#ifndef OPENLNK_DESKTOP_CLI_TREE_H
#define OPENLNK_DESKTOP_CLI_TREE_H

#include <stddef.h>
#include <stdint.h>

#include "client_view.h"

#define CLI_TREE_DOS_PATH_MAX 64   /* "\DIR\SUB\FILE.EXT": at most this many characters */
#define CLI_TREE_MAX_DEPTH 32      /* a folder level needs at least 2 characters ("\A") */
#define CLI_TREE_MAX_ITEMS 100000UL
#define CLI_TREE_REPORT_LINES 10   /* offending paths kept for an error message */

typedef struct {
    char *rel;          /* path below the root, '/' separated, with the names of the local side */
    char *rel83;        /* local trees: the same path with DOS names; remote trees: the path as
                           shown to the user (OEM bytes as '?'); NULL: same as rel */
    int is_dir;
    uint32_t size;
    unsigned year, month, day, hour, minute; /* month == 0: no date */
    size_t parent;      /* index of the folder item that holds this one, CLI_TREE_NO_PARENT for the root */
    /* Remote trees: the entry as stored on the drive. put -r: filled by the caller. */
    uint8_t raw83[11];
    uint16_t cluster;   /* first cluster */
    uint16_t dos_date, dos_time;
    uint32_t aux_lba;   /* put -r: where the entry of an existing file is stored */
    uint16_t aux_off;
    int flag;           /* free for the caller */
} cli_tree_item_t;

#define CLI_TREE_NO_PARENT ((size_t)-1)

typedef struct {
    cli_tree_item_t *items;
    size_t count;
    size_t cap;
    uint64_t total_bytes;
    unsigned long files;
    unsigned long dirs;
    unsigned long skipped;  /* symbolic links and special files left out (local trees) */
} cli_tree_t;

void cli_tree_free(cli_tree_t *t);
/* The path of an item with DOS names. */
const char *cli_tree_dos_rel(const cli_tree_item_t *it);

/* A counted list that remembers the first few lines, for error messages. */
typedef struct {
    unsigned long total;
    char lines[CLI_TREE_REPORT_LINES][320];
    size_t stored;
} cli_tree_issues_t;

void cli_tree_issues_init(cli_tree_issues_t *s);
void cli_tree_issues_add(cli_tree_issues_t *s, const char *fmt, ...);
/* Prints up to `max` stored lines indented on stderr, then "... and N more". */
void cli_tree_issues_print(const cli_tree_issues_t *s, size_t max);

/* ---- Local tree ------------------------------------------------------------- */
/* Walks `root` (not included in the list). Symbolic links and special files
 * are skipped with a warning (never followed). Every name that cannot be a DOS
 * 8.3 name, two names of one folder that become the same DOS name, files over
 * 4 GB and a tree that is too deep are added to `bad` (the walk goes on, to
 * report as many as possible). Returns 0, or -1 after reporting an error
 * (unreadable folder, out of memory, too many entries). */
int cli_tree_scan_local(const char *root, cli_tree_t *t, cli_tree_issues_t *bad);

/* Adds every entry whose DOS path is longer than CLI_TREE_DOS_PATH_MAX to `bad`
 * (also the folder itself). base_dos is the folder of the tree on the DOS PC
 * without leading or trailing backslash ("GAMES\\SUB", "" for the root of the
 * drive); local_root is only used to name the offending path. */
void cli_tree_check_dos_paths(const cli_tree_t *t, const char *local_root, const char *base_dos,
                              cli_tree_issues_t *bad);

/* ---- Remote tree -------------------------------------------------------------- */
/* Lists the folder that starts at `dir_cluster` (0 = root of the drive) into `out`. Returns 0, or
 * -1 after reporting an error. */
typedef int (*cli_tree_list_fn)(void *ud, uint16_t dir_cluster, view_list_t *out);

/* Walks the folder that starts at `base_cluster` (not included in the list) through `list`. Items
 * keep the raw entry of the drive; their local names are made with cli_tree_local_name().
 * Names that cannot be used on this computer, and names that become equal here, are added to
 * `bad` as "<label>/<path as shown>  (reason)" (the walk goes on). Returns 0, or -1 after
 * reporting an error (also when the stop check says so). */
int cli_tree_scan_remote(cli_tree_list_fn list, void *ud, uint16_t base_cluster, const char *label,
                         cli_tree_t *t, cli_tree_issues_t *bad);

/* Called during the long walks; return non-zero (after reporting why) to stop them. */
void cli_tree_set_stop_check(int (*fn)(void));

/* File name on this computer for the 11 bytes of a DOS directory entry ("NAME    EXT").
 * Returns 1, or 0 with *why set when it cannot be used: control bytes, / \ : * ? " < > |,
 * an empty name or one that starts with '.' or ' ', Windows device names (CON, PRN, AUX, NUL,
 * COM1-9, LPT1-9), and on Windows every byte of 0x80 or more. On other systems those bytes are
 * read as code page 437 and written as UTF-8. out: 64 bytes are enough. */
int cli_tree_local_name(const uint8_t raw[11], char *out, size_t cap, const char **why);

/* ---- Pure helpers (also used by the self-test) ------------------------------ */
/* "a" + "b" -> "a/b"; an empty dir gives just the name. 1 on success, 0 if it does not fit. */
int cli_tree_join(char *out, size_t cap, const char *dir, const char *name);
/* Length of the DOS path of `rel` below `base_dos` (see above) including the leading backslash. */
size_t cli_tree_dos_path_len(const char *base_dos, const char *rel);
/* Finds two entries of `names83` (already upper case) that are equal; returns 1
 * and their indexes in *a and *b (a < b), 0 if all differ. */
int cli_tree_find_clash(const char *const *names83, size_t n, size_t *a, size_t *b);

int cli_tree_self_test(void);

#endif /* OPENLNK_DESKTOP_CLI_TREE_H */
