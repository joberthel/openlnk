/* cleanroom/desktop/cli_out.c - see cli_out.h */

#include "cli_out.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#endif

static const char *g_prog = "openlnk";
static int g_last_code = 0;

void cli_set_program(const char *name) {
    if ((name != NULL) && (name[0] != '\0')) {
        g_prog = name;
    }
}

static void cli_vprint(const char *kind, const char *fmt, va_list ap) {
    fprintf(stderr, "%s: %s: ", g_prog, kind);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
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
