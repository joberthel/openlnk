/* cleanroom/desktop/cli_xfer.h
 *
 * Shared by the command line and the interactive shell of openlnk: the
 * argument rules of `get` and `put`, and the local side of a download (where
 * the file goes, refusing to overwrite, temporary file + rename).
 *
 *   get <remote> [<local>]   (also: -o/--out <local>, -f/--force, -r/--recursive)
 *   put <local> [<remote>]   (also: -f/--force, -r/--recursive)
 */
#ifndef OPENLNK_DESKTOP_CLI_XFER_H
#define OPENLNK_DESKTOP_CLI_XFER_H

#include <stddef.h>
#include <stdio.h>
#include <time.h>

typedef struct {
    const char *pos[2]; /* positional arguments after the command */
    int npos;
    const char *out;    /* -o / --out */
    const char *in;     /* --in (legacy, put) */
    int force;          /* -f / --force */
    int recursive;      /* -r / --recursive: a whole folder */
    const char *cmd;    /* "get" or "put", for hints */
    int ended;          /* "--" seen: everything after it is a positional argument */
    int in_shell;       /* hints refer to 'help <cmd>' instead of 'openlnk <cmd> --help' */
} cli_xfer_args_t;

void cli_xfer_args_init(cli_xfer_args_t *a, const char *cmd, int in_shell);

/* Handles "--" (end of options), -f/--force, -o/--out <v> and --in <v> at argv[*i] (a bare "-" is not
 * an option). Returns 1 if consumed (advancing *i past a value), 0 if not one
 * of these options, or CLI_EXIT_USAGE (2) after reporting a missing value. */
int cli_xfer_parse_option(cli_xfer_args_t *a, int argc, char **argv, int *i);

/* Adds a positional argument. Returns 0, or CLI_EXIT_USAGE after reporting
 * that there are too many. */
int cli_xfer_add_positional(cli_xfer_args_t *a, const char *arg);

/* Parses a whole token list (the shell). Unknown options are usage errors. */
int cli_xfer_parse_tokens(cli_xfer_args_t *a, int argc, char **argv);

/* Checks the arguments of `cmd` ("get" or "put") and derives the source and
 * destination. *src is the remote file (get) or local file (put); *dst is the
 * local name (get) or remote name (put), NULL when not given. For put without
 * a destination, the local name must be usable as a DOS 8.3 name.
 * Returns 0 or CLI_EXIT_USAGE after reporting the problem. */
int cli_xfer_resolve(const cli_xfer_args_t *a, const char **src, const char **dst);

/* Converts the file-name part of a local path to an upper-case DOS 8.3 name
 * ("Notes.txt" -> "NOTES.TXT"). Returns 1 on success, 0 if it cannot be
 * represented (too long, invalid characters, more than one dot). out: >= 13 bytes. */
int cli_xfer_local_to_83(const char *local_path, char *out, size_t cap);

/* Last path component (both / and \ separate). */
const char *cli_xfer_base_name(const char *path);

/* True if the path ends with / or \ . */
int cli_xfer_ends_with_sep(const char *path);

/* ---- Local side of a download ---------------------------------------------- */
typedef struct {
    FILE *fp;
    int to_stdout;       /* destination is "-" */
    int use_temp;        /* write to `tmp`, rename to `dest` on success */
    char dest[1024];
    char tmp[1100];
    int has_mtime;       /* set the modification time of the finished file ... */
    time_t mtime;        /* ... to this */
} cli_xfer_sink_t;

/* 0 = does not exist, 1 = regular file, 2 = directory, 3 = something else. */
int cli_xfer_local_kind(const char *path);
/* Creates one folder (not its parents). Returns 0 or the errno value. */
int cli_xfer_make_dir(const char *path);
/* Local time from the date and time stored on the DOS PC; (time_t)-1 if the
 * date is not set or invalid (month 0 or out of range). */
time_t cli_xfer_dos_time(unsigned year, unsigned month, unsigned day, unsigned hour, unsigned minute);

/* Chooses the destination: local == NULL -> `remote_name` in the current
 * directory; "-" -> stdout; an existing directory or a name ending in / or \
 * -> `remote_name` inside it. Refuses an existing regular file unless force.
 * Opens the (temporary) output file. Returns 0, or the exit code after
 * reporting the error. Must not be called before the remote file is known to
 * exist, so that failures leave nothing behind. */
int cli_xfer_sink_open(cli_xfer_sink_t *s, const char *local, const char *remote_name, int force);
/* Finishes the download: ok -> flush, close and move the temporary file into
 * place; otherwise close and delete the temporary file. Returns 1 on success;
 * 0 after reporting an error. */
int cli_xfer_sink_close(cli_xfer_sink_t *s, int ok);

/* Self-test of the pure helpers: 0 = pass, otherwise prints the failure to stderr. */
int cli_xfer_self_test(void);

#endif /* OPENLNK_DESKTOP_CLI_XFER_H */
