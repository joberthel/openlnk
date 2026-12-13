#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

/* cleanroom/desktop/cli_xfer.c - see cli_xfer.h */

#include "cli_xfer.h"
#include "cli_out.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <direct.h>
#include <sys/utime.h>
#else
#include <unistd.h>
#include <utime.h>
#endif


static int is_sep(char c) { return (c == '/') || (c == '\\'); }

const char *cli_xfer_base_name(const char *path) {
    const char *base = path;
    const char *p;
    for (p = path; *p != '\0'; ++p) {
        if (is_sep(*p)) {
            base = p + 1;
        }
    }
    return base;
}

int cli_xfer_ends_with_sep(const char *path) {
    size_t n = strlen(path);
    return (n > 0U) && is_sep(path[n - 1U]);
}

void cli_xfer_args_init(cli_xfer_args_t *a, const char *cmd, int in_shell) {
    memset(a, 0, sizeof(*a));
    a->cmd = cmd;
    a->in_shell = in_shell;
}

/* Usage error with a hint that fits the place where it happened. */
static int xfer_usage(const cli_xfer_args_t *a, const char *fmt, const char *arg) {
    const char *cmd = a->cmd;
    cli_error_code(CLI_EXIT_USAGE, fmt, arg);
    if (a->in_shell) {
        cli_hint("type 'help %s' for usage", cmd);
    } else {
        cli_hint("run 'openlnk %s --help' for usage", cmd);
    }
    return (int)CLI_EXIT_USAGE;
}

int cli_xfer_parse_option(cli_xfer_args_t *a, int argc, char **argv, int *i) {
    const char *arg = argv[*i];
    if (strcmp(arg, "--") == 0) {
        a->ended = 1;
        return 1;
    }
    if ((strcmp(arg, "-f") == 0) || (strcmp(arg, "--force") == 0)) {
        a->force = 1;
        return 1;
    }
    if ((strcmp(arg, "-r") == 0) || (strcmp(arg, "--recursive") == 0)) {
        a->recursive = 1;
        return 1;
    }
    if ((strcmp(arg, "-o") == 0) || (strcmp(arg, "--out") == 0) || (strcmp(arg, "--in") == 0)) {
        if ((*i + 1) >= argc) {
            return xfer_usage(a, "option '%s' needs a value", arg);
        }
        if (strcmp(arg, "--in") == 0) {
            a->in = argv[*i + 1];
        } else if (a->out != NULL) {
            return xfer_usage(a, "option '%s' given more than once", arg);
        } else {
            a->out = argv[*i + 1];
        }
        *i += 1;
        return 1;
    }
    return 0;
}

int cli_xfer_add_positional(cli_xfer_args_t *a, const char *arg) {
    if (a->npos >= 2) {
        return xfer_usage(a, "unexpected extra argument '%s'", arg);
    }
    a->pos[a->npos++] = arg;
    return 0;
}

int cli_xfer_parse_tokens(cli_xfer_args_t *a, int argc, char **argv) {
    int i;
    for (i = 0; i < argc; ++i) {
        int rc = 0;
        if (!a->ended) {
            rc = cli_xfer_parse_option(a, argc, argv, &i);
            if (rc == 1) {
                continue;
            }
            if (rc != 0) {
                return rc;
            }
            if ((argv[i][0] == '-') && (argv[i][1] != '\0')) {
                return xfer_usage(a, "unknown option '%s'", argv[i]);
            }
        }
        rc = cli_xfer_add_positional(a, argv[i]);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

int cli_xfer_resolve(const cli_xfer_args_t *a, const char **src, const char **dst) {
    *src = NULL;
    *dst = NULL;
    if (strcmp(a->cmd, "get") == 0) {
        if (a->in != NULL) {
            return xfer_usage(a, "%s", "get does not take --in");
        }
        if (a->pos[0] == NULL) {
            return xfer_usage(a, "%s", "get needs a remote path");
        }
        if ((a->out != NULL) && (a->npos > 1)) {
            return xfer_usage(a, "%s", "give the local name either as an argument or with -o, not both");
        }
        *src = a->pos[0];
        *dst = (a->out != NULL) ? a->out : a->pos[1];
        if ((*dst != NULL) && ((*dst)[0] == '\0')) {
            return xfer_usage(a, "%s", "the local name is empty");
        }
        return 0;
    }
    /* put */
    if (a->in != NULL) { /* legacy: put --in <local> [remote] */
        if (((a->out != NULL) && (a->npos > 0)) || (a->npos > 1)) {
            return xfer_usage(a, "%s", "give the remote name only once");
        }
        *src = a->in;
        *dst = (a->npos > 0) ? a->pos[0] : a->out;
    } else {
        if (a->pos[0] == NULL) {
            return xfer_usage(a, "%s", "put needs a local file");
        }
        if ((a->out != NULL) && (a->npos > 1)) {
            return xfer_usage(a, "%s", "give the remote name only once");
        }
        *src = a->pos[0];
        *dst = (a->out != NULL) ? a->out : a->pos[1];
    }
    if ((*dst != NULL) && ((*dst)[0] == '\0')) {
        return xfer_usage(a, "%s", "the remote name is empty");
    }
    if (cli_xfer_local_kind(*src) == 2) {
        if (a->recursive) {
            return 0; /* the folder name is checked when the whole tree is checked */
        }
        cli_error_code(CLI_EXIT_USAGE, "'%s' is a folder", *src);
        cli_hint("use -r to upload a folder");
        return (int)CLI_EXIT_USAGE;
    }
    if (a->recursive && (cli_xfer_local_kind(*src) != 1)) {
        return 0; /* a missing folder is reported by the command itself */
    }
    if (*dst == NULL) {
        char n83[16];
        if (!cli_xfer_local_to_83(*src, n83, sizeof(n83))) {
            cli_error_code(CLI_EXIT_USAGE, "'%s' is not a valid DOS file name", cli_xfer_base_name(*src));
            cli_hint("give a remote name explicitly, e.g. put %s NAME.EXT", *src);
            return (int)CLI_EXIT_USAGE;
        }
    }
    return 0;
}

static int valid_83_char(unsigned char c) {
    if ((c >= 'A') && (c <= 'Z')) {
        return 1;
    }
    if ((c >= '0') && (c <= '9')) {
        return 1;
    }
    return (c != 0U) && (strchr("!#$%&'()-@^_`{}~", (int)c) != NULL);
}

int cli_xfer_local_to_83(const char *local_path, char *out, size_t cap) {
    const char *name = cli_xfer_base_name(local_path);
    size_t base_len = 0U;
    size_t ext_len = 0U;
    int in_ext = 0;
    size_t n = 0U;
    const char *p;

    if ((cap < 13U) || (name[0] == '\0')) {
        return 0;
    }
    for (p = name; *p != '\0'; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '.') {
            if (in_ext || (base_len == 0U)) {
                return 0;
            }
            in_ext = 1;
            out[n++] = '.';
            continue;
        }
        if ((c >= 'a') && (c <= 'z')) {
            c = (unsigned char)(c - 'a' + 'A');
        }
        if (!valid_83_char(c)) {
            return 0;
        }
        if (in_ext) {
            if (++ext_len > 3U) {
                return 0;
            }
        } else if (++base_len > 8U) {
            return 0;
        }
        out[n++] = (char)c;
    }
    if (in_ext && (ext_len == 0U)) {
        return 0;
    }
    out[n] = '\0';
    return 1;
}

/* ---- Local side of a download ----------------------------------------------- */

/* 0 = does not exist, 1 = regular file, 2 = directory, 3 = something else (device, pipe) */
int cli_xfer_local_kind(const char *path) {
#if defined(_WIN32)
    /* stat() fails for "dir\" with a trailing separator; the attribute call does not. */
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        return 0;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0UL) {
        return 2;
    }
    return ((fad.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) != 0UL) ? 3 : 1;
#else
    struct stat st;
    if (stat(path, &st) != 0) {
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        return 2;
    }
    if (S_ISREG(st.st_mode)) {
        return 1;
    }
    return 3;
#endif
}

int cli_xfer_make_dir(const char *path) {
#if defined(_WIN32)
    return (_mkdir(path) == 0) ? 0 : errno;
#else
    return (mkdir(path, 0777) == 0) ? 0 : errno;
#endif
}

time_t cli_xfer_dos_time(unsigned year, unsigned month, unsigned day, unsigned hour, unsigned minute) {
    struct tm tmv;
    if ((month < 1U) || (month > 12U) || (day < 1U) || (day > 31U) || (year < 1980U) ||
        (hour > 23U) || (minute > 59U)) {
        return (time_t)-1;
    }
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = (int)year - 1900;
    tmv.tm_mon = (int)month - 1;
    tmv.tm_mday = (int)day;
    tmv.tm_hour = (int)hour;
    tmv.tm_min = (int)minute;
    tmv.tm_isdst = -1;
    return mktime(&tmv);
}

static void apply_mtime(const char *path, time_t t) {
#if defined(_WIN32)
    struct _utimbuf ub;
    ub.actime = t;
    ub.modtime = t;
    (void)_utime(path, &ub);
#else
    struct utimbuf ub;
    ub.actime = t;
    ub.modtime = t;
    (void)utime(path, &ub);
#endif
}

/* Creates a new file that did not exist before (O_EXCL: never truncates a user
 * file, never follows a symlink). Tries name, name1, name2, ... Writes the used
 * name to out. Returns NULL with errno set on failure. */
static FILE *create_unique(const char *base, char *out, size_t cap) {
    int n;
    for (n = 0; n < 1000; ++n) {
        int fd;
        FILE *fp;
        int len = (n == 0) ? snprintf(out, cap, "%s.openlnk-part", base)
                           : snprintf(out, cap, "%s.openlnk-part%d", base, n);
        if ((len < 0) || ((size_t)len >= cap)) {
            errno = ENAMETOOLONG;
            return NULL;
        }
#if defined(_WIN32)
        fd = _open(out, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
        fd = open(out, O_CREAT | O_EXCL | O_WRONLY, 0666);
#endif
        if (fd < 0) {
            if (errno == EEXIST) {
                continue;
            }
            return NULL;
        }
#if defined(_WIN32)
        fp = _fdopen(fd, "wb");
#else
        fp = fdopen(fd, "wb");
#endif
        if (fp == NULL) {
            int e = errno;
#if defined(_WIN32)
            _close(fd);
#else
            close(fd);
#endif
            (void)remove(out);
            errno = e;
        }
        return fp;
    }
    errno = EEXIST;
    return NULL;
}

static int join_path(char *out, size_t cap, const char *dir, const char *name) {
    int n = cli_xfer_ends_with_sep(dir)
                ? snprintf(out, cap, "%s%s", dir, name)
                : snprintf(out, cap, "%s/%s", dir, name);
    return (n > 0) && ((size_t)n < cap);
}

int cli_xfer_sink_open(cli_xfer_sink_t *s, const char *local, const char *remote_name, int force) {
    int kind;
    int n;

    memset(s, 0, sizeof(*s));
    if ((local != NULL) && (strcmp(local, "-") == 0)) {
        s->to_stdout = 1;
        s->fp = stdout;
        return 0;
    }
    if (local == NULL) {
        n = snprintf(s->dest, sizeof(s->dest), "%s", remote_name);
        if ((n < 0) || ((size_t)n >= sizeof(s->dest))) {
            cli_error("file name too long");
            return (int)CLI_EXIT_FAILURE;
        }
    } else if (cli_xfer_ends_with_sep(local) || (cli_xfer_local_kind(local) == 2)) {
        if (cli_xfer_local_kind(local) != 2) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "folder not found: %s", local);
            return (int)CLI_EXIT_NOT_FOUND;
        }
        if (!join_path(s->dest, sizeof(s->dest), local, remote_name)) {
            cli_error("path too long: %s", local);
            return (int)CLI_EXIT_FAILURE;
        }
    } else {
        n = snprintf(s->dest, sizeof(s->dest), "%s", local);
        if ((n < 0) || ((size_t)n >= sizeof(s->dest))) {
            cli_error("path too long: %s", local);
            return (int)CLI_EXIT_FAILURE;
        }
    }

    kind = cli_xfer_local_kind(s->dest);
    if (kind == 2) {
        cli_error("'%s' is a folder", s->dest);
        cli_hint("give a file name, or end the folder name with / to save inside it");
        return (int)CLI_EXIT_FAILURE;
    }
    if ((kind == 1) && !force) {
        cli_error("'%s' already exists", s->dest);
        cli_hint("use -f to overwrite");
        return (int)CLI_EXIT_FAILURE;
    }
    if (kind == 3) {
        s->use_temp = 0; /* /dev/null, a named pipe, ...: write straight into it */
    } else {
        s->use_temp = 1;
    }
    s->fp = s->use_temp ? create_unique(s->dest, s->tmp, sizeof(s->tmp)) : fopen(s->dest, "wb");
    if (s->fp == NULL) {
        int e = errno;
        if (e == ENOENT) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "cannot write '%s': folder not found", s->dest);
            return (int)CLI_EXIT_NOT_FOUND;
        }
        cli_error("cannot open '%s' for writing: %s", s->dest, strerror(e));
        return (int)CLI_EXIT_FAILURE;
    }
#if !defined(_WIN32)
    if (s->use_temp && (kind == 1)) {
        struct stat old;
        if (stat(s->dest, &old) == 0) {
            (void)fchmod(fileno(s->fp), old.st_mode & 0777); /* keep the permissions of the replaced file */
        }
    }
#endif
    return 0;
}

int cli_xfer_sink_close(cli_xfer_sink_t *s, int ok) {
    if (s->to_stdout) {
        if ((fflush(stdout) != 0) && ok) {
            cli_error("cannot write to standard output: %s", strerror(errno));
            return 0;
        }
        return ok;
    }
    if (s->fp != NULL) {
        if (fclose(s->fp) != 0) {
            if (ok) {
                cli_error("cannot write '%s': %s", s->dest, strerror(errno));
            }
            ok = 0;
        }
        s->fp = NULL;
    }
    if (!s->use_temp) {
        return ok;
    }
    if (ok) {
#if defined(_WIN32)
        if (!MoveFileExA(s->tmp, s->dest, MOVEFILE_REPLACE_EXISTING)) {
            cli_error("cannot create '%s' (Windows error %lu)", s->dest, (unsigned long)GetLastError());
            ok = 0;
        }
#else
        if (rename(s->tmp, s->dest) != 0) {
            cli_error("cannot create '%s': %s", s->dest, strerror(errno));
            ok = 0;
        }
#endif
        if (ok && s->has_mtime) {
            apply_mtime(s->dest, s->mtime);
        }
    }
    if (!ok) {
        (void)remove(s->tmp); /* never leave a partial download behind */
    }
    return ok;
}

int cli_xfer_self_test(void) {
    static const struct { const char *in; const char *out; } good[] = {
        { "notes.txt", "NOTES.TXT" }, { "/tmp/a/Readme.Md", "README.MD" },
        { "C:\\x\\game.zip", "GAME.ZIP" }, { "noext", "NOEXT" }, { "12345678.abc", "12345678.ABC" },
        { "a-b_c~1.t", "A-B_C~1.T" }
    };
    static const char *const bad[] = {
        "longfilename.txt", "a.b.c", "my file.txt", "x.long", ".hidden", "a+b.txt", "dir/", "x.", "a,b"
    };
    char out[16];
    size_t k;
    cli_xfer_args_t a;
    const char *src;
    const char *dst;
    char *t1[] = { "R.TXT", "-", "-f" };
    char *t2[] = { "R.TXT", "-o" };

    for (k = 0U; k < (sizeof(good) / sizeof(good[0])); ++k) {
        if (!cli_xfer_local_to_83(good[k].in, out, sizeof(out)) || (strcmp(out, good[k].out) != 0)) {
            fprintf(stderr, "xfer self-test: 8.3 conversion of '%s' failed\n", good[k].in);
            return 1;
        }
    }
    for (k = 0U; k < (sizeof(bad) / sizeof(bad[0])); ++k) {
        if (cli_xfer_local_to_83(bad[k], out, sizeof(out))) {
            fprintf(stderr, "xfer self-test: '%s' must not convert to 8.3\n", bad[k]);
            return 1;
        }
    }
    cli_xfer_args_init(&a, "get", 1);
    if ((cli_xfer_parse_tokens(&a, 3, t1) != 0) || !a.force ||
        (cli_xfer_resolve(&a, &src, &dst) != 0) || (strcmp(src, "R.TXT") != 0) ||
        (dst == NULL) || (strcmp(dst, "-") != 0)) {
        fprintf(stderr, "xfer self-test: get argument parsing failed\n");
        return 1;
    }
    cli_xfer_args_init(&a, "get", 1);
    cli_reset();
    if (cli_xfer_parse_tokens(&a, 2, t2) != (int)CLI_EXIT_USAGE) {
        fprintf(stderr, "xfer self-test: missing -o value must be a usage error\n");
        return 1;
    }
    cli_reset();
    return 0;
}
