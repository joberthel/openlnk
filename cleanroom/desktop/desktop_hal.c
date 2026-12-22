/* cleanroom/desktop/desktop_hal.c
 *
 * Shared Win32 and POSIX serial-port / named-pipe transport HAL for the
 * desktop CLI tools (openlnk and opensvr).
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

#include "desktop_hal.h"
#include "cli_out.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>
#endif

#if defined(_WIN32)

static bool win32_normalize_com_port(const char *port_path, char *out, size_t out_cap) {
    size_t len;
    int n;

    if ((port_path == NULL) || (port_path[0] == '\0') || (out == NULL) || (out_cap < 8U)) {
        return false;
    }
    if ((strncmp(port_path, "\\\\.\\", 4) == 0) || (strncmp(port_path, "\\\\?\\", 4) == 0)) {
        len = strlen(port_path);
        if (len >= out_cap) {
            return false;
        }
        memcpy(out, port_path, len + 1U);
        return true;
    }
    if ((strchr(port_path, '\\') == NULL) && (strchr(port_path, '/') == NULL)) {
        char base[128];
        len = strlen(port_path);
        if (len >= sizeof(base)) {
            return false;
        }
        memcpy(base, port_path, len + 1U);
        if ((len > 0U) && (base[len - 1U] == ':')) {
            base[len - 1U] = '\0';
        }
        n = snprintf(out, out_cap, "\\\\.\\%s", base);
        return (n > 0) && ((size_t)n < out_cap);
    }
    len = strlen(port_path);
    if (len >= out_cap) {
        return false;
    }
    memcpy(out, port_path, len + 1U);
    return true;
}

static bool win32_serial_configure(HANDLE h, uint32_t bps) {
    DCB dcb;
    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = (DWORD)sizeof(dcb);
    if (!GetCommState(h, &dcb)) {
        return false;
    }
    dcb.BaudRate = (DWORD)bps;
    dcb.ByteSize = 8U;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fTXContinueOnXoff = TRUE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    return SetCommState(h, &dcb) != 0;
}

static bool win32_update_timeouts(desktop_hal_t *hal, uint32_t rx_timeout_ms, uint32_t tx_timeout_ms) {
    COMMTIMEOUTS cto;
    if (hal->timeouts_valid &&
        (hal->last_rx_timeout_ms == rx_timeout_ms) &&
        (hal->last_tx_timeout_ms == tx_timeout_ms)) {
        return true;
    }
    memset(&cto, 0, sizeof(cto));
    if (rx_timeout_ms == 0UL) {
        cto.ReadIntervalTimeout = MAXDWORD;
        cto.ReadTotalTimeoutMultiplier = 0UL;
        cto.ReadTotalTimeoutConstant = 0UL;
    } else {
        DWORD rx_ms = (rx_timeout_ms >= 0xFFFFFFFEUL) ? 0xFFFFFFFEUL : (DWORD)rx_timeout_ms;
        cto.ReadIntervalTimeout = MAXDWORD;
        cto.ReadTotalTimeoutMultiplier = MAXDWORD;
        cto.ReadTotalTimeoutConstant = rx_ms;
    }
    cto.WriteTotalTimeoutMultiplier = 0UL;
    cto.WriteTotalTimeoutConstant = (tx_timeout_ms == 0UL) ? 1UL : (DWORD)tx_timeout_ms;
    if (!SetCommTimeouts((HANDLE)hal->handle, &cto)) {
        return false;
    }
    hal->last_rx_timeout_ms = rx_timeout_ms;
    hal->last_tx_timeout_ms = tx_timeout_ms;
    hal->timeouts_valid = true;
    return true;
}

void desktop_hal_init(desktop_hal_t *hal, uint32_t pace_us) {
    (void)pace_us;
    hal->handle = INVALID_HANDLE_VALUE;
    hal->last_rx_timeout_ms = 20UL;
    hal->last_tx_timeout_ms = 1000UL;
    hal->timeouts_valid = false;
    hal->retry_eintr = false;
    hal->detect_serial_hup = false;
    hal->should_abort = NULL;
}

static bool hal_set_baud(uint32_t baudrate, void *ud) {
    desktop_hal_t *hal = (desktop_hal_t *)ud;
    (void)FlushFileBuffers((HANDLE)hal->handle);
    return win32_serial_configure((HANDLE)hal->handle, baudrate);
}

int desktop_hal_read(desktop_hal_t *hal, uint8_t *buf, size_t len, uint32_t timeout_ms) {
    DWORD got = 0UL;
    DWORD want = (len > 0x7FFFFFFFUL) ? 0x7FFFFFFFUL : (DWORD)len;
    if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
        return -1;
    }
    if (!win32_update_timeouts(hal, timeout_ms, hal->last_tx_timeout_ms)) {
        return -1;
    }
    if (!ReadFile((HANDLE)hal->handle, buf, want, &got, NULL)) {
        return -1;
    }
    return (int)got;
}

static int hal_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    return desktop_hal_read((desktop_hal_t *)ud, buf, len, timeout_ms);
}

static int hal_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    desktop_hal_t *hal = (desktop_hal_t *)ud;
    size_t sent = 0U;
    if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
        return -1;
    }
    if (!win32_update_timeouts(hal, hal->last_rx_timeout_ms, timeout_ms)) {
        return -1;
    }
    while (sent < len) {
        DWORD chunk = ((len - sent) > 0x7FFFFFFFUL) ? 0x7FFFFFFFUL : (DWORD)(len - sent);
        DWORD wrote = 0UL;
        if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
            return -1;
        }
        if (!WriteFile((HANDLE)hal->handle, &buf[sent], chunk, &wrote, NULL)) {
            return -1;
        }
        if (wrote == 0UL) {
            return (sent > 0U) ? (int)sent : 0;
        }
        sent += (size_t)wrote;
    }
    return (int)sent;
}

bool desktop_hal_open_pipe(desktop_hal_t *hal, const char *prefix, bool swap_dirs) {
    (void)hal;
    (void)prefix;
    cli_error_code(CLI_EXIT_USAGE, "%s is only available on Linux and macOS",
                   swap_dirs ? "--peer-pipe" : "--pipe");
    cli_hint("use --port COMx on Windows");
    return false;
}

bool desktop_hal_open_serial(desktop_hal_t *hal, const char *port_path) {
    char norm[256];
    HANDLE h;

    if (!win32_normalize_com_port(port_path, norm, sizeof(norm))) {
        cli_error_code(CLI_EXIT_USAGE, "invalid serial port '%s'",
                       (port_path != NULL) ? port_path : "");
        cli_hint("use a name like COM1");
        return false;
    }
    h = CreateFileA(
        norm,
        GENERIC_READ | GENERIC_WRITE,
        0UL,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        (void)cli_port_open_failed(norm);
        return false;
    }
    (void)SetupComm(h, 4096UL, 4096UL);
    if (!win32_serial_configure(h, 9600UL)) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot configure serial port '%s' (Windows error %lu)",
                       norm, (unsigned long)GetLastError());
        CloseHandle(h);
        return false;
    }
    (void)PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);

    hal->handle = h;
    hal->last_rx_timeout_ms = 20UL;
    hal->last_tx_timeout_ms = 1000UL;
    hal->timeouts_valid = false;
    (void)win32_update_timeouts(hal, 20UL, 1000UL);
    return true;
}

void desktop_hal_close(desktop_hal_t *hal) {
    if ((HANDLE)hal->handle != INVALID_HANDLE_VALUE) {
        CloseHandle((HANDLE)hal->handle);
        hal->handle = INVALID_HANDLE_VALUE;
    }
}

#else /* !defined(_WIN32) */

static uint64_t posix_monotonic_ms(void) {
    struct timeval tv;
    (void)gettimeofday(&tv, NULL);
    return ((uint64_t)tv.tv_sec * 1000ULL) + ((uint64_t)tv.tv_usec / 1000ULL);
}

static speed_t bps_to_termios_speed(uint32_t bps) {
    switch (bps) {
        case 1200UL:   return B1200;
        case 2400UL:   return B2400;
        case 4800UL:   return B4800;
        case 9600UL:   return B9600;
        case 19200UL:  return B19200;
        case 38400UL:  return B38400;
        case 57600UL:  return B57600;
        case 115200UL: return B115200;
        default:       return B9600;
    }
}

static bool posix_serial_configure(int fd, uint32_t bps) {
    struct termios tio;
    speed_t spd = bps_to_termios_speed(bps);

    if (tcgetattr(fd, &tio) != 0) {
        return false;
    }
    /* Pure POSIX 8N1 raw mode (no cfmakeraw dependency; keep framing-error bytes for 9600 resync) */
    tio.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | IGNPAR | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
    tio.c_oflag &= (tcflag_t)~(OPOST);
    tio.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio.c_cflag &= (tcflag_t)~(CSIZE | PARENB | CSTOPB);
#ifdef CRTSCTS
    tio.c_cflag &= (tcflag_t)~CRTSCTS;
#endif
    tio.c_cflag |= (tcflag_t)(CS8 | CLOCAL | CREAD);
    tio.c_cc[VMIN] = 0U;
    tio.c_cc[VTIME] = 0U;

    if ((cfsetispeed(&tio, spd) != 0) || (cfsetospeed(&tio, spd) != 0)) {
        return false;
    }
    /* TCSANOW: callers drain first (posix_wait_tx_empty); TCSADRAIN would
     * wait on the same unreliable driver drain as tcdrain(). */
    return tcsetattr(fd, TCSANOW, &tio) == 0;
}

static void posix_sleep_us(uint32_t us) {
    struct timeval tv;
    tv.tv_sec = (time_t)(us / 1000000UL);
    tv.tv_usec = (suseconds_t)(us % 1000000UL);
    (void)select(0, NULL, NULL, NULL, &tv);
}

/* Lets queued TX bytes leave at the old speed before the baud changes.
 * tcdrain() is not used: with the macOS PL2303 driver it took 0.8-7 s after
 * a long session, or never returned, with nothing queued (seen on hardware).
 * That driver also reports TIOCOUTQ = 0 throughout, so in practice the fixed
 * allowance below does the work; it is enough because the speed only changes
 * after the peer has answered, i.e. once our last bytes are already out.
 * Instead poll the queue length (bounded) and allow for the last bytes in the
 * adapter and UART shift register. */
static void posix_wait_tx_empty(const desktop_hal_t *hal) {
    uint64_t deadline = posix_monotonic_ms() + 2000ULL;
    uint32_t bps = (hal->baud != 0UL) ? hal->baud : 9600UL;
    int queued = 0;

    while ((ioctl(hal->tx_fd, TIOCOUTQ, &queued) == 0) && (queued > 0) &&
           (posix_monotonic_ms() < deadline)) {
        posix_sleep_us(1000UL);
    }
    /* 2 bytes on the wire (10 bits each) plus USB transfer latency */
    posix_sleep_us((uint32_t)((20UL * 1000000UL) / bps) + 2000UL);
}

void desktop_hal_init(desktop_hal_t *hal, uint32_t pace_us) {
    hal->rx_fd = -1;
    hal->tx_fd = -1;
    hal->is_serial = false;
    hal->pace_us = pace_us;
    hal->baud = 0UL;
    hal->retry_eintr = false;
    hal->detect_serial_hup = false;
    hal->should_abort = NULL;
}

static bool hal_set_baud(uint32_t baudrate, void *ud) {
    desktop_hal_t *hal = (desktop_hal_t *)ud;
    if (!hal->is_serial) {
        return true; /* Named pipes ignore physical UART baud */
    }
    posix_wait_tx_empty(hal);
    if (!posix_serial_configure(hal->rx_fd, baudrate)) {
        return false;
    }
    hal->baud = baudrate;
    return true;
}

int desktop_hal_read(desktop_hal_t *hal, uint8_t *buf, size_t len, uint32_t timeout_ms) {
    fd_set rfds;
    struct timeval tv;
    int rc;

    if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
        return -1;
    }

    FD_ZERO(&rfds);
    FD_SET(hal->rx_fd, &rfds);
    tv.tv_sec = (time_t)(timeout_ms / 1000UL);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000UL) * 1000UL);

    if (hal->retry_eintr) {
        /* A signal (Ctrl-C) must not look like a silent line to the protocol: wait again; the
         * transfer loops check stop_requested between blocks. */
        do {
            rc = select(hal->rx_fd + 1, &rfds, NULL, NULL, &tv);
            if ((rc < 0) && (errno == EINTR)) {
                if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
                    return -1;
                }
                FD_ZERO(&rfds);
                FD_SET(hal->rx_fd, &rfds);
            }
        } while ((rc < 0) && (errno == EINTR));
    } else {
        rc = select(hal->rx_fd + 1, &rfds, NULL, NULL, &tv);
        if ((rc < 0) && (errno == EINTR)) {
            return 0;
        }
    }
    if (rc < 0) {
        return -1;
    }
    if (rc == 0) {
        return 0;
    }

    {
        ssize_t n = read(hal->rx_fd, buf, len);
        if (n < 0) {
            if ((errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR)) {
                return 0;
            }
            return -1;
        }
        if ((n == 0) && hal->is_serial && hal->detect_serial_hup) {
            /* A readable serial port that returns no data was hung up: the device is gone
             * (a pipe may also report "no writer" between two clients, so only serial counts). */
            return -1;
        }
        return (int)n;
    }
}

static int hal_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    return desktop_hal_read((desktop_hal_t *)ud, buf, len, timeout_ms);
}

static int hal_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    desktop_hal_t *hal = (desktop_hal_t *)ud;
    size_t sent = 0U;

    if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
        return -1;
    }

    while (sent < len) {
        size_t chunk = (hal->pace_us > 0UL) ? 1U : (len - sent);
        ssize_t n;
        if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
            return -1;
        }
        n = write(hal->tx_fd, &buf[sent], chunk);
        if (n > 0) {
            sent += (size_t)n;
            if (hal->pace_us > 0UL) {
                posix_sleep_us(hal->pace_us);
            }
            continue;
        }
        if ((n < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK))) {
            fd_set wfds;
            struct timeval tv;
            int rc;
            FD_ZERO(&wfds);
            FD_SET(hal->tx_fd, &wfds);
            tv.tv_sec = (time_t)(timeout_ms / 1000UL);
            tv.tv_usec = (suseconds_t)((timeout_ms % 1000UL) * 1000UL);
            rc = select(hal->tx_fd + 1, NULL, &wfds, NULL, &tv);
            if (rc <= 0) {
                if ((hal->should_abort != NULL) && (hal->should_abort() != 0)) {
                    return -1;
                }
                return (sent > 0U) ? (int)sent : 0;
            }
            continue;
        }
        if ((n < 0) && (errno == EINTR)) {
            continue;
        }
        return -1;
    }
    return (int)sent;
}

static bool ensure_fifo(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISFIFO(st.st_mode)) {
            return true;
        }
        cli_error_code(CLI_EXIT_CONNECT, "path exists and is not a named pipe: %s", path);
        return false;
    }
    if (mkfifo(path, 0600) != 0) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot create named pipe %s: %s", path, strerror(errno));
        return false;
    }
    return true;
}

bool desktop_hal_open_pipe(desktop_hal_t *hal, const char *prefix, bool swap_dirs) {
    char in_path[512];
    char out_path[512];
    const char *rx_path;
    const char *tx_path;
    uint8_t drain[256];

    if ((prefix == NULL) || (strlen(prefix) + 8U >= sizeof(in_path))) {
        cli_error_code(CLI_EXIT_USAGE, "pipe prefix is too long");
        return false;
    }
    snprintf(in_path, sizeof(in_path), "%s.in", prefix);
    snprintf(out_path, sizeof(out_path), "%s.out", prefix);

    if (!ensure_fifo(in_path) || !ensure_fifo(out_path)) {
        return false;
    }

    /* 86Box writes to .out and reads from .in.
     * In --peer-pipe mode (connecting to host opensvr --pipe), roles swap. */
    rx_path = swap_dirs ? in_path : out_path;
    tx_path = swap_dirs ? out_path : in_path;

    hal->rx_fd = open(rx_path, O_RDWR | O_NONBLOCK);
    if (hal->rx_fd < 0) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open %s: %s", rx_path, strerror(errno));
        return false;
    }
    hal->tx_fd = open(tx_path, O_RDWR | O_NONBLOCK);
    if (hal->tx_fd < 0) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open %s: %s", tx_path, strerror(errno));
        close(hal->rx_fd);
        hal->rx_fd = -1;
        return false;
    }
    hal->is_serial = false;

    /* Drain any stale bytes left from a previous session */
    while (read(hal->rx_fd, drain, sizeof(drain)) > 0) {
        /* discard */
    }
    return true;
}

bool desktop_hal_open_serial(desktop_hal_t *hal, const char *port_path) {
    int fd = open(port_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        (void)cli_port_open_failed(port_path);
        return false;
    }
    if (!posix_serial_configure(fd, 9600UL)) {
        cli_warn("could not configure %s (%s); continuing with default settings",
                 port_path, strerror(errno));
    }
    (void)tcflush(fd, TCIOFLUSH);

    hal->rx_fd = fd;
    hal->tx_fd = fd;
    hal->is_serial = true;
    hal->baud = 9600UL;
    return true;
}

void desktop_hal_close(desktop_hal_t *hal) {
    if (hal->rx_fd >= 0) {
        close(hal->rx_fd);
    }
    if ((hal->tx_fd >= 0) && (hal->tx_fd != hal->rx_fd)) {
        close(hal->tx_fd);
    }
    hal->rx_fd = -1;
    hal->tx_fd = -1;
}

#endif /* !_WIN32 */

olnk_transport_t desktop_hal_transport(desktop_hal_t *hal) {
    olnk_transport_t tr;
    tr.read = hal_read;
    tr.write = hal_write;
    tr.set_baud = hal_set_baud;
    tr.user_data = hal;
    return tr;
}
