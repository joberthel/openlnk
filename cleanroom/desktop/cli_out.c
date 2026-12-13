#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

/* cleanroom/desktop/cli_out.c - see cli_out.h */

#include "cli_out.h"
#include "openlnk/version.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <errno.h>
#include <unistd.h>
#endif

static const char *g_prog = "openlnk";
static int g_last_code = 0;

void cli_set_program(const char *name) {
    if ((name != NULL) && (name[0] != '\0')) {
        g_prog = name;
    }
}

static cli_verbosity_t g_verbosity = CLI_NORMAL;
static cli_color_mode_t g_color_mode = CLI_COLOR_AUTO;
static int g_color_resolved = -1; /* -1 = not yet decided */

void cli_set_verbosity(cli_verbosity_t level) {
    g_verbosity = level;
}

cli_verbosity_t cli_verbosity(void) {
    return g_verbosity;
}

void cli_set_color_mode(cli_color_mode_t mode) {
    g_color_mode = mode;
    g_color_resolved = -1;
}

static int stderr_is_tty(void) {
#if defined(_WIN32)
    return _isatty(_fileno(stderr)) != 0;
#else
    return isatty(fileno(stderr)) != 0;
#endif
}

static int cli_use_color(void) {
    if (g_color_resolved < 0) {
        const char *no_color;
        int on = 0;

        if (g_color_mode == CLI_COLOR_ALWAYS) {
            on = 1;
        } else if (g_color_mode == CLI_COLOR_AUTO) {
            no_color = getenv("NO_COLOR");
            if ((no_color == NULL) || (no_color[0] == '\0')) {
                on = stderr_is_tty();
            }
        }
#if defined(_WIN32)
        if (on) {
            /* Old consoles without VT support: no color rather than escape garbage. */
            HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
            DWORD mode = 0;
            if ((h == INVALID_HANDLE_VALUE) || !GetConsoleMode(h, &mode) ||
                !SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                on = (g_color_mode == CLI_COLOR_ALWAYS) ? 1 : 0;
            }
        }
#endif
        g_color_resolved = on;
    }
    return g_color_resolved;
}

static const char *label_color(const char *kind) {
    if (strcmp(kind, "error") == 0) {
        return "\033[1;31m";
    }
    if (strcmp(kind, "warning") == 0) {
        return "\033[1;33m";
    }
    return "\033[2;36m"; /* hint: dim cyan */
}

static void cli_vprint(const char *kind, const char *fmt, va_list ap) {
    if (cli_use_color()) {
        fprintf(stderr, "%s: %s%s:\033[0m ", g_prog, label_color(kind), kind);
    } else {
        fprintf(stderr, "%s: %s: ", g_prog, kind);
    }
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
}

static void cli_vstatus(cli_verbosity_t min_level, const char *fmt, va_list ap) {
    if (g_verbosity >= min_level) {
        vfprintf(stderr, fmt, ap);
        fputc('\n', stderr);
    }
}

void cli_info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cli_vstatus(CLI_NORMAL, fmt, ap);
    va_end(ap);
}

void cli_verbose(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cli_vstatus(CLI_VERBOSE, fmt, ap);
    va_end(ap);
}

void cli_debug(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cli_vstatus(CLI_DEBUG, fmt, ap);
    va_end(ap);
}

void cli_format_size(char *out, size_t cap, unsigned long bytes) {
    if (bytes < 1024UL) {
        (void)snprintf(out, cap, "%lu byte%s", bytes, (bytes == 1UL) ? "" : "s");
    } else if (bytes < (1024UL * 1024UL)) {
        (void)snprintf(out, cap, "%.1f KB", (double)bytes / 1024.0);
    } else {
        (void)snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    }
}

int cli_parse_common_option(int argc, char **argv, int *i) {
    const char *a = argv[*i];
    const char *val = NULL;

    if ((strcmp(a, "-q") == 0) || (strcmp(a, "--quiet") == 0)) {
        g_verbosity = CLI_QUIET;
        return 1;
    }
    if ((strcmp(a, "-v") == 0) || (strcmp(a, "--verbose") == 0)) {
        g_verbosity = (g_verbosity >= CLI_VERBOSE) ? CLI_DEBUG : CLI_VERBOSE;
        return 1;
    }
    if (strcmp(a, "-vv") == 0) {
        g_verbosity = CLI_DEBUG;
        return 1;
    }
    if (strncmp(a, "--color=", 8U) == 0) {
        val = a + 8;
    } else if (strcmp(a, "--color") == 0) {
        if ((*i + 1) >= argc) {
            return cli_usage_error("option '--color' needs a value (auto, always or never)");
        }
        *i += 1;
        val = argv[*i];
    } else {
        return 0;
    }
    if (strcmp(val, "auto") == 0) {
        cli_set_color_mode(CLI_COLOR_AUTO);
    } else if ((strcmp(val, "always") == 0) || (strcmp(val, "yes") == 0)) {
        cli_set_color_mode(CLI_COLOR_ALWAYS);
    } else if ((strcmp(val, "never") == 0) || (strcmp(val, "no") == 0)) {
        cli_set_color_mode(CLI_COLOR_NEVER);
    } else {
        return cli_usage_error("invalid value '%s' for --color (use auto, always or never)", val);
    }
    return 1;
}

void cli_error_code(cli_exit_t code, const char *fmt, ...) {
    va_list ap;
    g_last_code = (int)code;
    va_start(ap, fmt);
    cli_vprint("error", fmt, ap);
    va_end(ap);
}

void cli_error(const char *fmt, ...) {
    va_list ap;
    g_last_code = (int)CLI_EXIT_FAILURE;
    va_start(ap, fmt);
    cli_vprint("error", fmt, ap);
    va_end(ap);
}

void cli_hint(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cli_vprint("hint", fmt, ap);
    va_end(ap);
}

void cli_warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cli_vprint("warning", fmt, ap);
    va_end(ap);
}

int cli_usage_error(const char *fmt, ...) {
    va_list ap;
    g_last_code = (int)CLI_EXIT_USAGE;
    va_start(ap, fmt);
    cli_vprint("error", fmt, ap);
    va_end(ap);
    cli_hint("run '%s --help' for usage", g_prog);
    g_last_code = 0;
    return (int)CLI_EXIT_USAGE;
}

void cli_reset(void) {
    g_last_code = 0;
}

int cli_pending(void) {
    return g_last_code != 0;
}

int cli_fail(void) {
    int code = (g_last_code != 0) ? g_last_code : (int)CLI_EXIT_FAILURE;
    g_last_code = 0;
    return code;
}

#if defined(_WIN32)
int cli_port_open_failed(const char *port) {
    DWORD err = GetLastError();
    const char *name = (port != NULL) ? port : "";

    if ((err == ERROR_FILE_NOT_FOUND) || (err == ERROR_PATH_NOT_FOUND)) {
        cli_error_code(CLI_EXIT_CONNECT, "no such serial port '%s'", name);
        cli_hint("check the port name (for example COM1); see Device Manager for the ports on this PC");
    } else if (err == ERROR_ACCESS_DENIED) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open serial port '%s': access denied", name);
        cli_hint("the port is probably in use by another program; close it and try again");
    } else {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open serial port '%s' (Windows error %lu)",
                       name, (unsigned long)err);
    }
    return (int)CLI_EXIT_CONNECT;
}
#else
int cli_port_open_failed(const char *port) {
    int err = errno;
    const char *name = (port != NULL) ? port : "";

    if ((err == ENOENT) || (err == ENODEV) || (err == ENXIO)) {
        cli_error_code(CLI_EXIT_CONNECT, "no such serial port '%s'", name);
        cli_hint("check the device name (on Linux usually /dev/ttyUSB0 or /dev/ttyS0, "
                 "on macOS /dev/cu.usbserial-*)");
    } else if ((err == EACCES) || (err == EPERM)) {
        cli_error_code(CLI_EXIT_CONNECT, "no permission to open serial port '%s'", name);
#if defined(__APPLE__)
        cli_hint("use the /dev/cu.* device instead of /dev/tty.*, and check its permissions");
#else
        cli_hint("add your user to the 'dialout' group (sudo usermod -aG dialout $USER), "
                 "then log out and in again");
#endif
    } else if (err == EBUSY) {
        cli_error_code(CLI_EXIT_CONNECT, "serial port '%s' is busy", name);
        cli_hint("another program is probably using it; close that program and try again");
    } else {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open serial port '%s': %s", name, strerror(err));
    }
    return (int)CLI_EXIT_CONNECT;
}
#endif

void cli_print_version(void) {
#if defined(OPENLNK_GIT_REV)
    printf("%s %s (%s)\n", g_prog, OLNK_VERSION_STRING, OPENLNK_GIT_REV);
#else
    printf("%s %s\n", g_prog, OLNK_VERSION_STRING);
#endif
}
