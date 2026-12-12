/* cleanroom/include/openlnk/fxb.h
 *
 * Clean-room C99 /RCOPY FXB bootstrap protocol codec and synchronous host
 * sender over olnk_transport_t (MS-DOS 6.22 INTERSVR /RCOPY).
 *
 * Strictly ISO C99, zero dynamic memory allocation, zero floating-point,
 * 16-bit Real-Mode safe.
 */
#ifndef OPENLNK_FXB_H
#define OPENLNK_FXB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "openlnk/openlnk.h"
#include "openlnk/protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * FXB Protocol Constants & Sizing
 * ========================================================================= */

#define OLNK_FXB_HEADER_SIZE         183U
#define OLNK_FXB_WRITE_DATA_HDR_SIZE 185U /* 183 B header + 2 B chunk_len LE */
#define OLNK_FXB_PROGRESS_MSG_LEN    80U
#define OLNK_FXB_ERROR_MSG_LEN       80U
#define OLNK_FXB_FILENAME_LEN        13U

#ifndef OLNK_FXB_MAX_CHUNK
#define OLNK_FXB_MAX_CHUNK 2048U
#endif

#define OLNK_FXB_MAX_CHUNK_LIMIT 8192U
#define OLNK_FXB_FRAME_BUF_SIZE  (3U + OLNK_FXB_WRITE_DATA_HDR_SIZE + OLNK_FXB_MAX_CHUNK + 2U)

#define OLNK_FXB_BAUD_SHELL 2400UL
#define OLNK_FXB_BAUD_DATA  38400UL

#define OLNK_FXB_CTRL_C 0x03U
#define OLNK_FXB_CTRL_Z 0x1AU

typedef enum {
    OLNK_FXB_OP_OPEN_FILE  = 0x01U,
    OLNK_FXB_OP_WRITE_DATA = 0x02U,
    OLNK_FXB_OP_CLOSE_FILE = 0x03U,
    OLNK_FXB_OP_DONE       = 0x04U,
    OLNK_FXB_OP_PING       = 0x05U
} olnk_fxb_opcode_t;

/* =========================================================================
 * FXB 183-Byte File Operation Header
 * ========================================================================= */

typedef struct {
    uint8_t  op;
    char     progress_msg[OLNK_FXB_PROGRESS_MSG_LEN];
    char     error_msg[OLNK_FXB_ERROR_MSG_LEN];
    uint8_t  attr;
    uint16_t dos_time;
    uint16_t dos_date;
    uint32_t file_size;
    char     filename[OLNK_FXB_FILENAME_LEN];
} olnk_fxb_header_t;

/* =========================================================================
 * FXB Payload Codec Functions
 * ========================================================================= */

/**
 * Populate an olnk_fxb_header_t with sanitized 8.3 filename, attributes,
 * DOS timestamp, file size, and formatted progress/error messages.
 */
olnk_status_t olnk_fxb_init_header(
    olnk_fxb_header_t *hdr,
    uint8_t op,
    const char *dos_filename,
    uint8_t attr,
    uint16_t dos_time,
    uint16_t dos_date,
    uint32_t file_size,
    uint8_t percent
);

/**
 * Update only the progress_msg percentage (0..100) on an initialized header.
 */
void olnk_fxb_set_progress(olnk_fxb_header_t *hdr, uint8_t percent);

/**
 * Encode a 183-byte FXB header (OPEN_FILE, WRITE_DATA, or CLOSE_FILE).
 */
olnk_status_t olnk_fxb_encode_header(
    const olnk_fxb_header_t *hdr,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
);

/**
 * Decode a 183-byte FXB header from wire payload bytes.
 */
olnk_status_t olnk_fxb_decode_header(
    const uint8_t *buf,
    size_t len,
    olnk_fxb_header_t *out_hdr
);

/**
 * Encode a WRITE_DATA payload: 183 B header (op forced to 0x02) +
 * 2 B chunk_len (LE) + chunk_data[chunk_len].
 */
olnk_status_t olnk_fxb_encode_write_data(
    const olnk_fxb_header_t *hdr,
    const uint8_t *chunk,
    uint16_t chunk_len,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
);

/**
 * Encode a 1-byte DONE payload ([0x04]).
 */
olnk_status_t olnk_fxb_encode_done(
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
);

/**
 * Encode a PING_OR_MESSAGE payload ([0x05, ascii_z]).
 * If msg is NULL or empty, encodes [0x05, 0x00].
 */
olnk_status_t olnk_fxb_encode_ping(
    const char *msg,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
);

/* =========================================================================
 * Synchronous /RCOPY Host Sender (Phase 1 -> Phase 2 -> Phase 3)
 * ========================================================================= */

typedef struct {
    olnk_transport_t transport;
    uint8_t  seq;
    uint16_t chunk_size;
    uint32_t shell_timeout_ms;
    uint32_t frame_timeout_ms;
    uint8_t  max_retries;
    /* Request byte-by-byte echo pacing (header bit 0x04) from FXB.COM. Starts
     * false (Burst); the sender switches to true for good after the first
     * failed frame, since slow PCs (e.g. 8088/V30) overrun on 38400 bps bursts. */
    bool     echo_pacing;
    uint8_t  frame_buf[OLNK_FXB_FRAME_BUF_SIZE];
} olnk_rcopy_sender_t;

/**
 * Initialize a caller-allocated /RCOPY sender context.
 */
olnk_status_t olnk_rcopy_sender_init(
    olnk_rcopy_sender_t *sender,
    olnk_transport_t transport
);

/**
 * Send a single Phase 2 FXB link-layer frame over sender->transport using
 * Burst Mode (or Echo-Paced if requested by peer) and CRC-16/GENIBUS.
 */
olnk_status_t olnk_rcopy_send_fxb_frame(
    olnk_rcopy_sender_t *sender,
    const uint8_t *payload,
    uint16_t payload_len
);

/**
 * Phase 1 (2400 bps):
 *   1. Ctrl-C sync until COMMAND.COM prompt ('>')
 *   2. "echo Loading bootstrap > CON\r"
 *   3. "COPY COM1: FXB.COM\r"
 *   4. Stream fxb_com[0..fxb_com_len-1] + 0x1A Ctrl-Z EOF, wait for prompt
 *   5. Send 0x03 + "fxb\r"
 */
olnk_status_t olnk_rcopy_phase1_bootstrap(
    olnk_rcopy_sender_t *sender,
    const uint8_t *fxb_com,
    size_t fxb_com_len
);

/**
 * Phase 2 start (38400 bps):
 *   Switch UART to 38400 bps, reset seq = 0, and send FXB_PING (0x05, 0x00)
 *   with retries until FXB.COM acknowledges.
 */
olnk_status_t olnk_rcopy_phase2_begin(olnk_rcopy_sender_t *sender);

/**
 * Phase 2 file begin: send FXB_OPEN (0x01) for the given header.
 */
olnk_status_t olnk_rcopy_send_file_begin(
    olnk_rcopy_sender_t *sender,
    olnk_fxb_header_t *hdr
);

/**
 * Phase 2 file chunk: send FXB_DATA (0x02) for a single chunk (<= chunk_size).
 */
olnk_status_t olnk_rcopy_send_file_chunk(
    olnk_rcopy_sender_t *sender,
    olnk_fxb_header_t *hdr,
    const uint8_t *data,
    uint16_t len,
    uint32_t bytes_sent_so_far
);

/**
 * Phase 2 file end: send FXB_CLOSE (0x03) with 100% progress.
 */
olnk_status_t olnk_rcopy_send_file_end(
    olnk_rcopy_sender_t *sender,
    olnk_fxb_header_t *hdr
);

/**
 * Convenience helper: send a complete in-memory file (OPEN -> DATA* -> CLOSE).
 */
olnk_status_t olnk_rcopy_send_file_mem(
    olnk_rcopy_sender_t *sender,
    const char *dos_filename,
    uint8_t attr,
    uint16_t dos_time,
    uint16_t dos_date,
    const uint8_t *data,
    uint32_t file_size
);

/**
 * Phase 2 end: send FXB_DONE (0x04) to exit FXB.COM and restore 2400 bps.
 */
olnk_status_t olnk_rcopy_phase2_done(olnk_rcopy_sender_t *sender);

/**
 * Phase 3 (2400 bps):
 *   Switch UART to 2400 bps, wait for COMMAND.COM prompt ('>'), and send
 *   0x03 + "ctty con\r" to restore target console control.
 */
olnk_status_t olnk_rcopy_phase3_restore(olnk_rcopy_sender_t *sender);

#ifdef __cplusplus
}
#endif

#endif /* OPENLNK_FXB_H */
