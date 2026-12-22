/* cleanroom/desktop/desktop_hal.h
 *
 * Shared Win32 and POSIX serial-port / named-pipe transport HAL for the
 * desktop CLI tools (openlnk and opensvr).
 */
#ifndef OPENLNK_DESKTOP_HAL_H
#define OPENLNK_DESKTOP_HAL_H

#include "openlnk/openlnk.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*desktop_hal_abort_fn)(void);

typedef struct {
#if defined(_WIN32)
    void *handle; /* Win32 HANDLE; kept opaque so <windows.h> stays out of headers */
    uint32_t last_rx_timeout_ms;
    uint32_t last_tx_timeout_ms;
    bool timeouts_valid;
#else
    int rx_fd;
    int tx_fd;
    bool is_serial;
    uint32_t pace_us;
    uint32_t baud; /* current line speed, for the TX drain estimate */
#endif
    bool retry_eintr;
    bool detect_serial_hup;
    desktop_hal_abort_fn should_abort;
} desktop_hal_t;

void desktop_hal_init(desktop_hal_t *hal, uint32_t pace_us);
bool desktop_hal_open_serial(desktop_hal_t *hal, const char *port_path);
bool desktop_hal_open_pipe(desktop_hal_t *hal, const char *prefix, bool swap_dirs);
void desktop_hal_close(desktop_hal_t *hal);
int desktop_hal_read(desktop_hal_t *hal, uint8_t *buf, size_t len, uint32_t timeout_ms);
olnk_transport_t desktop_hal_transport(desktop_hal_t *hal);

#endif /* OPENLNK_DESKTOP_HAL_H */
