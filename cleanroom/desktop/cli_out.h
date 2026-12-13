/* cleanroom/desktop/cli_out.h
 *
 * Shared command-line diagnostics for openlnk and opensvr: one error format
 * on stderr and one set of exit codes.
 *
 *   openlnk: error: <message>
 *   openlnk: hint: <what the user can do about it>
 *   openlnk: warning: <message>
 */
#ifndef OPENLNK_DESKTOP_CLI_OUT_H
#define OPENLNK_DESKTOP_CLI_OUT_H

#if defined(__GNUC__) || defined(__clang__)
#define CLI_PRINTF_LIKE(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define CLI_PRINTF_LIKE(fmt_idx, arg_idx)
#endif

/* Process exit status of openlnk and opensvr (documented in README.md and --help). */
typedef enum {
    CLI_EXIT_OK = 0,         /* success */
    CLI_EXIT_FAILURE = 1,    /* general failure: transfer/IO error, remote error */
    CLI_EXIT_USAGE = 2,      /* unknown option/command, missing or invalid argument */
    CLI_EXIT_CONNECT = 3,    /* port cannot be opened, no answer from the peer, link lost */
    CLI_EXIT_NOT_FOUND = 4   /* remote or local file/directory does not exist */
} cli_exit_t;

/* Text of the "Exit status" section appended to each tool's --help output. */
#define CLI_EXIT_STATUS_HELP \
    "Exit status:\n" \
    "  0  success\n" \
    "  1  failure (transfer or I/O error, error reported by the other side)\n" \
    "  2  usage error (unknown option or command, missing or invalid argument)\n" \
    "  3  cannot connect (port cannot be opened, no answer, connection lost)\n" \
    "  4  not found (file or directory does not exist)\n"

/* Sets the program name used as message prefix (call once, first thing in main). */
void cli_set_program(const char *name);

/* Print "<prog>: error: ..." to stderr and remember `code` for cli_fail(). */
void cli_error_code(cli_exit_t code, const char *fmt, ...) CLI_PRINTF_LIKE(2, 3);
/* cli_error_code(CLI_EXIT_FAILURE, ...) */
void cli_error(const char *fmt, ...) CLI_PRINTF_LIKE(1, 2);
/* Print "<prog>: hint: ..." to stderr. */
void cli_hint(const char *fmt, ...) CLI_PRINTF_LIKE(1, 2);
/* Print "<prog>: warning: ..." to stderr. */
void cli_warn(const char *fmt, ...) CLI_PRINTF_LIKE(1, 2);

/* Usage error ("<prog>: error: ...") followed by "hint: run '<prog> --help' for usage".
 * Returns CLI_EXIT_USAGE so callers can `return cli_usage_error(...)`. */
int cli_usage_error(const char *fmt, ...) CLI_PRINTF_LIKE(1, 2);

/* Returns the exit code of the most recent cli_error*() call (CLI_EXIT_FAILURE
 * if none was recorded) and resets it. Use as `return cli_fail();` in a
 * function that has just reported an error. */
int cli_fail(void);

/* Forgets any recorded error code (call at the start of every command). */
void cli_reset(void);
/* True if an error was reported (cli_error*) since the last cli_reset()/cli_fail(). */
int cli_pending(void);

/* Reports that the serial port `port` could not be opened, using errno (POSIX)
 * or GetLastError() (Windows) of the failed call, with an actionable hint.
 * Call immediately after the failing open. Returns CLI_EXIT_CONNECT. */
int cli_port_open_failed(const char *port);

#endif /* OPENLNK_DESKTOP_CLI_OUT_H */
