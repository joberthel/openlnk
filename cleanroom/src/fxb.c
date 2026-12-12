/* cleanroom/src/fxb.c
 *
 * Clean-room C99 /RCOPY FXB bootstrap protocol codec and synchronous host
 * sender over olnk_transport_t.
 *
 * Strictly ISO C99, zero dynamic memory allocation, zero floating-point,
 * 16-bit Real-Mode safe.
 */
#include "openlnk/fxb.h"
#include "openlnk/crc16.h"

#include <string.h>

#define FXB_SHELL_PULSE_RETRIES 16U
#define FXB_PING_RETRIES        10U
#define FXB_RESTORE_PULSE_RETRIES 5U
#define FXB_QUIET_BEFORE_TYPING_MS 150UL
/* Quiet time after `COPY COM1: FXB.COM` before streaming, so COMMAND.COM has
 * parsed the command and COPY is reading COM1 (bytes sent earlier are lost). */
#define FXB_COPY_SETTLE_MS      2000UL
/* Pause after each FXB.COM byte during `COPY COM1:`. DOS reads the device one
 * byte at a time through the BIOS with no receive buffer; a continuous 2400 bps
 * stream loses ~40% of the bytes on a slow (V30) PC, 8 ms gaps were enough.
 * Every upload is read back and compared, so the gap starts short and doubles
 * only when an upload came back damaged. */
#define FXB_COPY_GAP_FIRST_MS   8UL
#define FXB_COPY_ATTEMPTS       3U      /* 8, 16, 32 ms */
/* FXB.COM sends the final ACK only after its INT 21h create/write/close, which
 * can take seconds on a floppy (motor spin-up), so wait longer than per byte. */
#define FXB_FINAL_ACK_FACTOR    5UL
/* DOS may have to spin up a floppy before it writes or reads FXB.COM */
#define FXB_DISK_WAIT_MS        5000UL

/* =========================================================================
 * Internal Transport & Formatting Helpers
 * ========================================================================= */

static bool fxb_is_header_op(uint8_t op) {
    return (op == (uint8_t)OLNK_FXB_OP_OPEN_FILE) ||
           (op == (uint8_t)OLNK_FXB_OP_WRITE_DATA) ||
           (op == (uint8_t)OLNK_FXB_OP_CLOSE_FILE);
}

static size_t fxb_append_str(char *dst, size_t dst_cap, size_t pos, const char *src) {
    size_t idx = 0U;
    if (src == NULL) {
        return pos;
    }
    while ((src[idx] != '\0') && ((pos + 1U) < dst_cap)) {
        dst[pos] = src[idx];
        pos += 1U;
        idx += 1U;
    }
    return pos;
}

static size_t fxb_append_u32(char *dst, size_t dst_cap, size_t pos, uint32_t val) {
    char tmp[12];
    size_t n = 0U;
    if (val == 0UL) {
        if ((pos + 1U) < dst_cap) {
            dst[pos] = '0';
            pos += 1U;
        }
        return pos;
    }
    while ((val > 0UL) && (n < sizeof(tmp))) {
        tmp[n] = (char)('0' + (char)(val % 10UL));
        n += 1U;
        val /= 10UL;
    }
    while ((n > 0U) && ((pos + 1U) < dst_cap)) {
        n -= 1U;
        dst[pos] = tmp[n];
        pos += 1U;
    }
    return pos;
}

static size_t fxb_append_pct3(char *dst, size_t dst_cap, size_t pos, uint8_t pct) {
    uint8_t clamped = (pct > 100U) ? 100U : pct;
    char buf[4];
    buf[0] = (clamped >= 100U) ? (char)('0' + (char)(clamped / 100U)) : ' ';
    buf[1] = (clamped >= 10U) ? (char)('0' + (char)((clamped / 10U) % 10U)) : ' ';
    buf[2] = (char)('0' + (char)(clamped % 10U));
    buf[3] = '%';
    {
        size_t k;
        for (k = 0U; (k < 4U) && ((pos + 1U) < dst_cap); ++k) {
            dst[pos] = buf[k];
            pos += 1U;
        }
    }
    return pos;
}

static olnk_status_t fxb_write_all(
    olnk_transport_t *tr,
    const uint8_t *buf,
    size_t len,
    uint32_t timeout_ms
) {
    size_t sent = 0U;
    if (tr->write == NULL) {
        return OLNK_ERR_INVALID_ARG;
    }
    while (sent < len) {
        int n = tr->write(&buf[sent], len - sent, timeout_ms, tr->user_data);
        if (n < 0) {
            return OLNK_ERR_HAL_IO;
        }
        if (n == 0) {
            return OLNK_ERR_HAL_TIMEOUT;
        }
        sent += (size_t)n;
    }
    return OLNK_OK;
}

static olnk_status_t fxb_read_byte(
    olnk_transport_t *tr,
    uint8_t *out_byte,
    uint32_t timeout_ms
) {
    int n;
    if (tr->read == NULL) {
        return OLNK_ERR_INVALID_ARG;
    }
    n = tr->read(out_byte, 1U, timeout_ms, tr->user_data);
    if (n < 0) {
        return OLNK_ERR_HAL_IO;
    }
    if (n == 0) {
        return OLNK_ERR_HAL_TIMEOUT;
    }
    return OLNK_OK;
}

static void fxb_drain(olnk_transport_t *tr, uint32_t silence_ms) {
    uint8_t discard = 0U;
    uint16_t guard = 0U;
    while (guard < 4096U) {
        if (fxb_read_byte(tr, &discard, silence_ms) != OLNK_OK) {
            break;
        }
        guard = (uint16_t)(guard + 1U);
    }
}

static olnk_status_t fxb_wait_for_char(
    olnk_transport_t *tr,
    uint8_t target,
    uint32_t timeout_ms
) {
    uint16_t guard = 0U;
    while (guard < 4096U) {
        uint8_t ch = 0U;
        olnk_status_t st = fxb_read_byte(tr, &ch, timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
        if (ch == target) {
            return OLNK_OK;
        }
        guard = (uint16_t)(guard + 1U);
    }
    return OLNK_ERR_HAL_TIMEOUT;
}

/* Types a command into a CTTY COM1 console the way INTERSVR does: one byte,
 * then wait for COMMAND.COM to echo it before sending the next. The console
 * is read through the BIOS without a receive buffer, so a byte that arrives
 * while DOS is still echoing the previous one is dropped (and a burst ends
 * in "General failure reading device COM1"). */
static olnk_status_t fxb_type_cstr(
    olnk_transport_t *tr,
    const char *str,
    uint32_t timeout_ms
) {
    const char *p;
    /* Start only once DOS has finished printing: a '>' we waited for may
     * belong to an earlier prompt (e.g. the one printed when FXB.COM exits)
     * while "^C" and a new prompt are still on their way (seen on hardware). */
    fxb_drain(tr, FXB_QUIET_BEFORE_TYPING_MS);
    for (p = str; *p != '\0'; ++p) {
        uint8_t c = (uint8_t)*p;
        olnk_status_t st = fxb_write_all(tr, &c, 1U, timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
        st = fxb_wait_for_char(tr, c, timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
    }
    return OLNK_OK;
}

/* Sends Ctrl-C and waits for the fresh prompt, so the next command is not
 * typed while COMMAND.COM is still printing "^C" and the prompt. */
static olnk_status_t fxb_break_to_prompt(olnk_transport_t *tr, uint32_t timeout_ms) {
    uint8_t ctrl_c = (uint8_t)OLNK_FXB_CTRL_C;
    olnk_status_t st = fxb_write_all(tr, &ctrl_c, 1U, timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    return fxb_wait_for_char(tr, (uint8_t)'>', timeout_ms);
}

/* Waits up to `ms` using the transport's read timeout (there is no sleep in
 * olnk_transport_t). The peer is silent here, so this is a plain delay. */
static void fxb_pause(olnk_transport_t *tr, uint32_t ms) {
    uint8_t discard = 0U;
    (void)fxb_read_byte(tr, &discard, ms);
}

static bool fxb_set_baud(olnk_transport_t *tr, uint32_t baudrate) {
    if (tr->set_baud == NULL) {
        return true;
    }
    return tr->set_baud(baudrate, tr->user_data);
}

static olnk_status_t fxb_send_frame_once(
    olnk_rcopy_sender_t *sender,
    const uint8_t *payload,
    uint16_t payload_len
) {
    bool is_short = (payload_len <= 255U);
    uint8_t hdr = olnk_hdr_make(is_short, false, sender->echo_pacing, sender->seq);
    size_t len_bytes = is_short ? 1U : 2U;
    /* The payload always lives at frame_buf[3] so it is never shifted (a
     * retry must resend identical bytes). The wire frame (len, payload, CRC)
     * starts at frame_buf[3 - len_bytes]. */
    size_t start = 3U - len_bytes;
    size_t end = 3U + (size_t)payload_len + 2U;
    uint8_t ack_hdr = 0U;
    uint8_t final_ack = 0U;
    bool echo_mode = false;
    uint16_t crc;
    olnk_status_t st;

    if (end > sizeof(sender->frame_buf)) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }

    if (is_short) {
        sender->frame_buf[2] = (uint8_t)payload_len;
    } else {
        olnk_write_u16_le(&sender->frame_buf[1], payload_len);
    }
    if ((payload_len > 0U) && (payload != &sender->frame_buf[3])) {
        memmove(&sender->frame_buf[3], payload, (size_t)payload_len);
    }
    crc = olnk_crc16_genibus(&sender->frame_buf[start], len_bytes + (size_t)payload_len);
    olnk_write_u16_be(&sender->frame_buf[3U + (size_t)payload_len], crc);

    st = fxb_write_all(&sender->transport, &hdr, 1U, sender->frame_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }

    st = fxb_read_byte(&sender->transport, &ack_hdr, sender->frame_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    if (!olnk_hdr_verify_ack(hdr, ack_hdr, &echo_mode)) {
        return OLNK_ERR_PROTOCOL;
    }

    if (echo_mode) {
        size_t i;
        size_t echo_limit = end - 1U; /* crc_lo is not echoed */
        for (i = start; i < echo_limit; ++i) {
            uint8_t echoed = 0U;
            st = fxb_write_all(&sender->transport, &sender->frame_buf[i], 1U, sender->frame_timeout_ms);
            if (st != OLNK_OK) {
                return st;
            }
            st = fxb_read_byte(&sender->transport, &echoed, sender->frame_timeout_ms);
            if (st != OLNK_OK) {
                return st;
            }
            if (echoed != sender->frame_buf[i]) {
                return OLNK_ERR_PROTOCOL;
            }
        }
        st = fxb_write_all(&sender->transport, &sender->frame_buf[end - 1U], 1U, sender->frame_timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
    } else {
        st = fxb_write_all(&sender->transport, &sender->frame_buf[start], end - start, sender->frame_timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
    }

    st = fxb_read_byte(&sender->transport, &final_ack, sender->frame_timeout_ms * FXB_FINAL_ACK_FACTOR);
    if (st != OLNK_OK) {
        return st;
    }
    if (final_ack != hdr) {
        return OLNK_ERR_PROTOCOL;
    }

    sender->seq = (uint8_t)((sender->seq + 1U) & OLNK_HDR_SEQ_MASK);
    return OLNK_OK;
}

/* =========================================================================
 * FXB Payload Codec Functions
 * ========================================================================= */

void olnk_fxb_set_progress(olnk_fxb_header_t *hdr, uint8_t percent) {
    size_t pos = 0U;
    if (hdr == NULL) {
        return;
    }
    memset(hdr->progress_msg, 0, sizeof(hdr->progress_msg));
    pos = fxb_append_str(hdr->progress_msg, sizeof(hdr->progress_msg), pos, "Receiving ");
    pos = fxb_append_str(hdr->progress_msg, sizeof(hdr->progress_msg), pos, hdr->filename);
    pos = fxb_append_str(hdr->progress_msg, sizeof(hdr->progress_msg), pos, " (");
    pos = fxb_append_u32(hdr->progress_msg, sizeof(hdr->progress_msg), pos, hdr->file_size);
    pos = fxb_append_str(hdr->progress_msg, sizeof(hdr->progress_msg), pos, ") ");
    pos = fxb_append_pct3(hdr->progress_msg, sizeof(hdr->progress_msg), pos, percent);
    hdr->progress_msg[sizeof(hdr->progress_msg) - 1U] = '\0';
}

olnk_status_t olnk_fxb_init_header(
    olnk_fxb_header_t *hdr,
    uint8_t op,
    const char *dos_filename,
    uint8_t attr,
    uint16_t dos_time,
    uint16_t dos_date,
    uint32_t file_size,
    uint8_t percent
) {
    size_t pos = 0U;
    size_t i = 0U;
    if ((hdr == NULL) || (dos_filename == NULL) || !fxb_is_header_op(op)) {
        return OLNK_ERR_INVALID_ARG;
    }
    memset(hdr, 0, sizeof(*hdr));
    hdr->op = op;
    hdr->attr = attr;
    hdr->dos_time = dos_time;
    hdr->dos_date = dos_date;
    hdr->file_size = file_size;

    while ((dos_filename[i] != '\0') && (i < (OLNK_FXB_FILENAME_LEN - 1U))) {
        char c = dos_filename[i];
        if ((c >= 'a') && (c <= 'z')) {
            c = (char)(c - 'a' + 'A');
        }
        hdr->filename[i] = c;
        i += 1U;
    }
    hdr->filename[i] = '\0';

    olnk_fxb_set_progress(hdr, percent);

    pos = fxb_append_str(hdr->error_msg, sizeof(hdr->error_msg), pos, "Error creating file ");
    pos = fxb_append_str(hdr->error_msg, sizeof(hdr->error_msg), pos, hdr->filename);
    pos = fxb_append_str(hdr->error_msg, sizeof(hdr->error_msg), pos, ".");
    (void)pos;
    hdr->error_msg[sizeof(hdr->error_msg) - 1U] = '\0';

    return OLNK_OK;
}

olnk_status_t olnk_fxb_encode_header(
    const olnk_fxb_header_t *hdr,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
) {
    if ((hdr == NULL) || (out == NULL) || (out_len == NULL) || !fxb_is_header_op(hdr->op)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (out_cap < OLNK_FXB_HEADER_SIZE) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }

    out[0] = hdr->op;
    memcpy(&out[1], hdr->progress_msg, OLNK_FXB_PROGRESS_MSG_LEN);
    memcpy(&out[81], hdr->error_msg, OLNK_FXB_ERROR_MSG_LEN);
    out[161] = hdr->attr;
    olnk_write_u16_le(&out[162], hdr->dos_time);
    olnk_write_u16_le(&out[164], hdr->dos_date);
    olnk_write_u32_le(&out[166], hdr->file_size);
    memcpy(&out[170], hdr->filename, OLNK_FXB_FILENAME_LEN);

    *out_len = OLNK_FXB_HEADER_SIZE;
    return OLNK_OK;
}

olnk_status_t olnk_fxb_decode_header(
    const uint8_t *buf,
    size_t len,
    olnk_fxb_header_t *out_hdr
) {
    if ((buf == NULL) || (out_hdr == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (len < OLNK_FXB_HEADER_SIZE) {
        return OLNK_ERR_INVALID_FRAME;
    }
    if (!fxb_is_header_op(buf[0])) {
        return OLNK_ERR_INVALID_FRAME;
    }

    out_hdr->op = buf[0];
    memcpy(out_hdr->progress_msg, &buf[1], OLNK_FXB_PROGRESS_MSG_LEN);
    memcpy(out_hdr->error_msg, &buf[81], OLNK_FXB_ERROR_MSG_LEN);
    out_hdr->attr = buf[161];
    out_hdr->dos_time = olnk_read_u16_le(&buf[162]);
    out_hdr->dos_date = olnk_read_u16_le(&buf[164]);
    out_hdr->file_size = olnk_read_u32_le(&buf[166]);
    memcpy(out_hdr->filename, &buf[170], OLNK_FXB_FILENAME_LEN);

    return OLNK_OK;
}

olnk_status_t olnk_fxb_encode_write_data(
    const olnk_fxb_header_t *hdr,
    const uint8_t *chunk,
    uint16_t chunk_len,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
) {
    olnk_fxb_header_t tmp_hdr;
    size_t hdr_len = 0U;
    olnk_status_t st;

    if ((hdr == NULL) || (out == NULL) || (out_len == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if ((chunk_len > 0U) && (chunk == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (chunk_len > OLNK_FXB_MAX_CHUNK_LIMIT) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }
    if (out_cap < (OLNK_FXB_WRITE_DATA_HDR_SIZE + (size_t)chunk_len)) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }

    tmp_hdr = *hdr;
    tmp_hdr.op = (uint8_t)OLNK_FXB_OP_WRITE_DATA;
    st = olnk_fxb_encode_header(&tmp_hdr, out, out_cap, &hdr_len);
    if (st != OLNK_OK) {
        return st;
    }

    olnk_write_u16_le(&out[OLNK_FXB_HEADER_SIZE], chunk_len);
    if (chunk_len > 0U) {
        memcpy(&out[OLNK_FXB_WRITE_DATA_HDR_SIZE], chunk, (size_t)chunk_len);
    }

    *out_len = OLNK_FXB_WRITE_DATA_HDR_SIZE + (size_t)chunk_len;
    return OLNK_OK;
}

olnk_status_t olnk_fxb_encode_done(
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
) {
    if ((out == NULL) || (out_len == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (out_cap < 1U) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }
    out[0] = (uint8_t)OLNK_FXB_OP_DONE;
    *out_len = 1U;
    return OLNK_OK;
}

olnk_status_t olnk_fxb_encode_ping(
    const char *msg,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
) {
    size_t msg_len = 0U;
    if ((out == NULL) || (out_len == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (msg != NULL) {
        msg_len = strlen(msg);
    }
    if (out_cap < (1U + msg_len + 1U)) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }
    out[0] = (uint8_t)OLNK_FXB_OP_PING;
    if (msg_len > 0U) {
        memcpy(&out[1], msg, msg_len);
    }
    out[1U + msg_len] = '\0';
    *out_len = 1U + msg_len + 1U;
    return OLNK_OK;
}

/* =========================================================================
 * Synchronous /RCOPY Host Sender
 * ========================================================================= */

olnk_status_t olnk_rcopy_sender_init(
    olnk_rcopy_sender_t *sender,
    olnk_transport_t transport
) {
    if ((sender == NULL) || (transport.read == NULL) || (transport.write == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    memset(sender, 0, sizeof(*sender));
    sender->transport = transport;
    sender->seq = 0U;
    sender->chunk_size = OLNK_FXB_MAX_CHUNK;
    sender->shell_timeout_ms = 1000UL;
    sender->frame_timeout_ms = 1000UL;
    sender->max_retries = 5U;
    sender->echo_pacing = false;
    return OLNK_OK;
}

olnk_status_t olnk_rcopy_send_fxb_frame(
    olnk_rcopy_sender_t *sender,
    const uint8_t *payload,
    uint16_t payload_len
) {
    uint8_t attempt;
    olnk_status_t last_err = OLNK_ERR_HAL_TIMEOUT;

    if ((sender == NULL) || ((payload_len > 0U) && (payload == NULL))) {
        return OLNK_ERR_INVALID_ARG;
    }

    for (attempt = 0U; attempt <= sender->max_retries; ++attempt) {
        last_err = fxb_send_frame_once(sender, payload, payload_len);
        if (last_err == OLNK_OK) {
            return OLNK_OK;
        }
        if (last_err == OLNK_ERR_HAL_IO) {
            return last_err;
        }
        /* FXB.COM rejects a failed frame without acting on it, so retrying in
         * echo-paced mode is safe; stay there for the rest of the transfer. */
        sender->echo_pacing = true;
        /* FXB.COM discards input until ~275 ms of silence after a bad frame */
        fxb_drain(&sender->transport, 400UL);
    }
    return last_err;
}

/* Phase 1 step 3: `COPY COM1: FXB.COM`, then stream the bytes with `gap_ms`
 * after each one and end with Ctrl-Z. Returns once the prompt is back. */
static olnk_status_t fxb_upload_fxb(
    olnk_rcopy_sender_t *sender,
    const uint8_t *fxb_com,
    size_t fxb_com_len,
    uint32_t gap_ms
) {
    olnk_transport_t *tr = &sender->transport;
    uint8_t ctrl_z = (uint8_t)OLNK_FXB_CTRL_Z;
    uint32_t tx_ms;
    olnk_status_t st;
    size_t i;

    st = fxb_type_cstr(tr, "COPY COM1: FXB.COM\r", sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    /* Wait for the rest of the newline echo, then give COPY time to open COM1 */
    (void)fxb_wait_for_char(tr, (uint8_t)'\n', sender->shell_timeout_ms);
    fxb_drain(tr, FXB_COPY_SETTLE_MS);

    for (i = 0U; i < fxb_com_len; ++i) {
        st = fxb_write_all(tr, &fxb_com[i], 1U, sender->shell_timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
        fxb_pause(tr, gap_ms);
    }
    st = fxb_write_all(tr, &ctrl_z, 1U, sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    /* write() may only queue bytes: also allow the UART time for them at
     * 2400 bps (10 bits per byte) before expecting the prompt. */
    tx_ms = (uint32_t)((((uint32_t)fxb_com_len + 1UL) * 10000UL) / OLNK_FXB_BAUD_SHELL);
    return fxb_wait_for_char(tr, (uint8_t)'>', tx_ms + FXB_DISK_WAIT_MS);
}

/* Phase 1 step 4: `COPY /B FXB.COM COM1` makes DOS send the file back
 * unchanged; compare it byte by byte. Only our own bytes are inspected, so
 * this works whatever language or DOS version prints the messages around it.
 * Returns OLNK_ERR_CHECKSUM_MISMATCH (prompt back) if the copy is damaged. */
static olnk_status_t fxb_verify_fxb(
    olnk_rcopy_sender_t *sender,
    const uint8_t *fxb_com,
    size_t fxb_com_len
) {
    olnk_transport_t *tr = &sender->transport;
    bool match = true;
    olnk_status_t st;
    size_t i;

    st = fxb_type_cstr(tr, "COPY /B FXB.COM COM1\r", sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    st = fxb_wait_for_char(tr, (uint8_t)'\n', sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    for (i = 0U; i < fxb_com_len; ++i) {
        uint8_t ch = 0U;
        /* The first byte waits for DOS to read the file from disk */
        st = fxb_read_byte(tr, &ch, (i == 0U) ? FXB_DISK_WAIT_MS : sender->shell_timeout_ms);
        if (st == OLNK_ERR_HAL_TIMEOUT) {
            match = false; /* copy is shorter than the original */
            break;
        }
        if (st != OLNK_OK) {
            return st;
        }
        if (ch != fxb_com[i]) {
            match = false;
            break;
        }
    }
    if (!match) {
        /* Let the rest of the file and COPY's message run out */
        fxb_drain(tr, sender->shell_timeout_ms);
        return fxb_break_to_prompt(tr, sender->shell_timeout_ms) == OLNK_OK
            ? OLNK_ERR_CHECKSUM_MISMATCH : OLNK_ERR_HAL_TIMEOUT;
    }
    /* Junk bytes (BIOS receive timeouts without MODE ...,P) can only arise
     * while COPY waits for input, i.e. before our first byte, and then shift
     * everything into a mismatch above. Ctrl-Z follows our last byte without
     * a pause, so nothing extra can end up after it. COPY's message contains
     * no '>', so the next '>' is the prompt. */
    return fxb_wait_for_char(tr, (uint8_t)'>', sender->shell_timeout_ms * 2UL);
}

olnk_status_t olnk_rcopy_phase1_bootstrap(
    olnk_rcopy_sender_t *sender,
    const uint8_t *fxb_com,
    size_t fxb_com_len
) {
    uint8_t attempt;
    uint8_t ctrl_c = (uint8_t)OLNK_FXB_CTRL_C;
    olnk_status_t st = OLNK_ERR_HAL_TIMEOUT;
    bool got_prompt = false;
    uint32_t gap_ms;

    if ((sender == NULL) || (fxb_com == NULL) || (fxb_com_len == 0U)) {
        return OLNK_ERR_INVALID_ARG;
    }

    if (!fxb_set_baud(&sender->transport, OLNK_FXB_BAUD_SHELL)) {
        return OLNK_ERR_HAL_IO;
    }
    fxb_drain(&sender->transport, 50UL);

    /* Step 1: Ctrl-C pulses until target COMMAND.COM echoes prompt '>' */
    for (attempt = 0U; attempt < FXB_SHELL_PULSE_RETRIES; ++attempt) {
        st = fxb_write_all(&sender->transport, &ctrl_c, 1U, sender->shell_timeout_ms);
        if (st != OLNK_OK) {
            return st;
        }
        st = fxb_wait_for_char(&sender->transport, (uint8_t)'>', sender->shell_timeout_ms);
        if (st == OLNK_OK) {
            got_prompt = true;
            break;
        }
        if (st == OLNK_ERR_HAL_IO) {
            return st;
        }
    }
    if (!got_prompt) {
        return OLNK_ERR_HAL_TIMEOUT;
    }

    /* Step 2: echo Loading bootstrap > CON\r */
    st = fxb_type_cstr(&sender->transport, "echo Loading bootstrap > CON\r", sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    st = fxb_wait_for_char(&sender->transport, (uint8_t)'>', sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }

    /* Steps 3-4: upload FXB.COM with COPY COM1:, read it back and compare.
     * A damaged copy is deleted and sent again with twice the byte gap, so a
     * broken FXB.COM is never started (it would hang the DOS PC). */
    gap_ms = FXB_COPY_GAP_FIRST_MS;
    for (attempt = 0U; attempt < FXB_COPY_ATTEMPTS; ++attempt) {
        st = fxb_upload_fxb(sender, fxb_com, fxb_com_len, gap_ms);
        if (st != OLNK_OK) {
            return st;
        }
        st = fxb_verify_fxb(sender, fxb_com, fxb_com_len);
        if (st != OLNK_ERR_CHECKSUM_MISMATCH) {
            break;
        }
        st = fxb_type_cstr(&sender->transport, "DEL FXB.COM\r", sender->shell_timeout_ms);
        if (st == OLNK_OK) {
            st = fxb_wait_for_char(&sender->transport, (uint8_t)'>', sender->shell_timeout_ms);
        }
        if (st != OLNK_OK) {
            return st;
        }
        st = OLNK_ERR_CHECKSUM_MISMATCH;
        gap_ms *= 2UL;
    }
    if (st != OLNK_OK) {
        return st;
    }

    /* Step 5: Send Ctrl-C, wait for the prompt, then type "fxb\r" to launch FXB.COM */
    st = fxb_break_to_prompt(&sender->transport, sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    st = fxb_type_cstr(&sender->transport, "fxb\r", sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    (void)fxb_wait_for_char(&sender->transport, (uint8_t)'\n', 250UL);

    return OLNK_OK;
}

olnk_status_t olnk_rcopy_phase2_begin(olnk_rcopy_sender_t *sender) {
    uint8_t ping_buf[2];
    size_t ping_len = 0U;
    uint8_t attempt;
    olnk_status_t st;

    if (sender == NULL) {
        return OLNK_ERR_INVALID_ARG;
    }

    if (!fxb_set_baud(&sender->transport, OLNK_FXB_BAUD_DATA)) {
        return OLNK_ERR_HAL_IO;
    }
    sender->seq = 0U;
    fxb_drain(&sender->transport, 50UL);

    st = olnk_fxb_encode_ping(NULL, ping_buf, sizeof(ping_buf), &ping_len);
    if (st != OLNK_OK) {
        return st;
    }

    for (attempt = 0U; attempt < FXB_PING_RETRIES; ++attempt) {
        st = fxb_send_frame_once(sender, ping_buf, (uint16_t)ping_len);
        if (st == OLNK_OK) {
            return OLNK_OK;
        }
        if (st == OLNK_ERR_HAL_IO) {
            return st;
        }
        fxb_drain(&sender->transport, 50UL);
    }
    return st;
}

olnk_status_t olnk_rcopy_send_file_begin(
    olnk_rcopy_sender_t *sender,
    olnk_fxb_header_t *hdr
) {
    uint8_t buf[OLNK_FXB_HEADER_SIZE];
    size_t len = 0U;
    olnk_status_t st;

    if ((sender == NULL) || (hdr == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    hdr->op = (uint8_t)OLNK_FXB_OP_OPEN_FILE;
    olnk_fxb_set_progress(hdr, 0U);
    st = olnk_fxb_encode_header(hdr, buf, sizeof(buf), &len);
    if (st != OLNK_OK) {
        return st;
    }
    return olnk_rcopy_send_fxb_frame(sender, buf, (uint16_t)len);
}

olnk_status_t olnk_rcopy_send_file_chunk(
    olnk_rcopy_sender_t *sender,
    olnk_fxb_header_t *hdr,
    const uint8_t *data,
    uint16_t len,
    uint32_t bytes_sent_so_far
) {
    uint8_t *payload;
    size_t payload_cap;
    size_t payload_len = 0U;
    uint8_t pct = 0U;
    olnk_status_t st;

    if ((sender == NULL) || (hdr == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (len > OLNK_FXB_MAX_CHUNK) {
        return OLNK_ERR_BUFFER_OVERFLOW;
    }

    if (hdr->file_size > 0UL) {
        uint32_t total_after = bytes_sent_so_far + (uint32_t)len;
        if (total_after >= hdr->file_size) {
            pct = 100U;
        } else {
            pct = (uint8_t)((total_after * 100UL) / hdr->file_size);
        }
    } else {
        pct = 100U;
    }

    payload = &sender->frame_buf[3];
    payload_cap = sizeof(sender->frame_buf) - 5U;

    hdr->op = (uint8_t)OLNK_FXB_OP_WRITE_DATA;
    olnk_fxb_set_progress(hdr, pct);
    st = olnk_fxb_encode_write_data(hdr, data, len, payload, payload_cap, &payload_len);
    if (st != OLNK_OK) {
        return st;
    }
    return olnk_rcopy_send_fxb_frame(sender, payload, (uint16_t)payload_len);
}

olnk_status_t olnk_rcopy_send_file_end(
    olnk_rcopy_sender_t *sender,
    olnk_fxb_header_t *hdr
) {
    uint8_t buf[OLNK_FXB_HEADER_SIZE];
    size_t len = 0U;
    olnk_status_t st;

    if ((sender == NULL) || (hdr == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    hdr->op = (uint8_t)OLNK_FXB_OP_CLOSE_FILE;
    olnk_fxb_set_progress(hdr, 100U);
    st = olnk_fxb_encode_header(hdr, buf, sizeof(buf), &len);
    if (st != OLNK_OK) {
        return st;
    }
    return olnk_rcopy_send_fxb_frame(sender, buf, (uint16_t)len);
}

olnk_status_t olnk_rcopy_send_file_mem(
    olnk_rcopy_sender_t *sender,
    const char *dos_filename,
    uint8_t attr,
    uint16_t dos_time,
    uint16_t dos_date,
    const uint8_t *data,
    uint32_t file_size
) {
    olnk_fxb_header_t hdr;
    uint32_t offset = 0UL;
    uint16_t chunk_cap;
    olnk_status_t st;

    if ((sender == NULL) || (dos_filename == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }
    if ((file_size > 0UL) && (data == NULL)) {
        return OLNK_ERR_INVALID_ARG;
    }

    chunk_cap = sender->chunk_size;
    if ((chunk_cap == 0U) || (chunk_cap > OLNK_FXB_MAX_CHUNK)) {
        chunk_cap = OLNK_FXB_MAX_CHUNK;
    }

    st = olnk_fxb_init_header(
        &hdr,
        (uint8_t)OLNK_FXB_OP_OPEN_FILE,
        dos_filename,
        attr,
        dos_time,
        dos_date,
        file_size,
        0U
    );
    if (st != OLNK_OK) {
        return st;
    }

    st = olnk_rcopy_send_file_begin(sender, &hdr);
    if (st != OLNK_OK) {
        return st;
    }

    while (offset < file_size) {
        uint32_t rem = file_size - offset;
        uint16_t chunk = (rem > (uint32_t)chunk_cap) ? chunk_cap : (uint16_t)rem;
        st = olnk_rcopy_send_file_chunk(sender, &hdr, &data[offset], chunk, offset);
        if (st != OLNK_OK) {
            return st;
        }
        offset += (uint32_t)chunk;
    }

    return olnk_rcopy_send_file_end(sender, &hdr);
}

olnk_status_t olnk_rcopy_phase2_done(olnk_rcopy_sender_t *sender) {
    uint8_t done_buf[1];
    size_t done_len = 0U;
    olnk_status_t st;

    if (sender == NULL) {
        return OLNK_ERR_INVALID_ARG;
    }
    st = olnk_fxb_encode_done(done_buf, sizeof(done_buf), &done_len);
    if (st != OLNK_OK) {
        return st;
    }
    return olnk_rcopy_send_fxb_frame(sender, done_buf, (uint16_t)done_len);
}

olnk_status_t olnk_rcopy_phase3_restore(olnk_rcopy_sender_t *sender) {
    olnk_status_t st = OLNK_ERR_HAL_TIMEOUT;
    uint8_t attempt;

    if (sender == NULL) {
        return OLNK_ERR_INVALID_ARG;
    }
    if (!fxb_set_baud(&sender->transport, OLNK_FXB_BAUD_SHELL)) {
        return OLNK_ERR_HAL_IO;
    }

    /* The prompt COMMAND.COM prints when FXB.COM exits can arrive while the
     * host is still switching baud and be lost, so drop whatever is there and
     * ask for a fresh prompt with Ctrl-C pulses, as in Phase 1. */
    fxb_drain(&sender->transport, 200UL);
    for (attempt = 0U; attempt < FXB_RESTORE_PULSE_RETRIES; ++attempt) {
        st = fxb_break_to_prompt(&sender->transport, sender->shell_timeout_ms);
        if ((st == OLNK_OK) || (st == OLNK_ERR_HAL_IO)) {
            break;
        }
    }
    if (st != OLNK_OK) {
        return st;
    }
    st = fxb_type_cstr(&sender->transport, "ctty con\r", sender->shell_timeout_ms);
    if (st != OLNK_OK) {
        return st;
    }
    (void)fxb_wait_for_char(&sender->transport, (uint8_t)'\n', 250UL);
    return OLNK_OK;
}
