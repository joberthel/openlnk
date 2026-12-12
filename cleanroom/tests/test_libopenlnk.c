/* cleanroom/tests/test_libopenlnk.c
 *
 * Comprehensive unit, link-layer state-machine, end-to-end RPC loopback,
 * and fault-injection test suite for libopenlnk (MS-DOS 6.22 protocol).
 *
 * Strictly ISO C99, zero dynamic memory allocation, zero floating-point.
 */
#include "openlnk/client.h"
#include "openlnk/crc16.h"
#include "openlnk/fxb.h"
#include "openlnk/openlnk.h"
#include "openlnk/protocol.h"
#include "openlnk/server.h"
#include "openlnk/storage.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures += 1; \
    } \
} while (0)

#define EXPECT_EQ_U32(actual, expected) do { \
    uint32_t _a = (uint32_t)(actual); \
    uint32_t _e = (uint32_t)(expected); \
    if (_a != _e) { \
        fprintf(stderr, "FAIL %s:%d: %s == %lu (0x%lX), expected %lu (0x%lX)\n", \
                __FILE__, __LINE__, #actual, \
                (unsigned long)_a, (unsigned long)_a, \
                (unsigned long)_e, (unsigned long)_e); \
        g_failures += 1; \
    } \
} while (0)

/* =========================================================================
 * Reusable Fault-Injecting Loopback Harness (Zero-Alloc, Single-Threaded)
 * ========================================================================= */

#define LB_RING_CAP 20480U

typedef struct {
    uint8_t buf[LB_RING_CAP];
    size_t head;
    size_t tail;
    size_t count;
} lb_ring_t;

typedef struct {
    lb_ring_t s2c;
    olnk_server_t *srv;
    uint32_t cli_baud;
    uint32_t srv_baud;

    /* Fault-injection controls */
    bool drop_all_c2s;
    bool flip_c2s_once;
    size_t flip_c2s_countdown;
    uint8_t flip_c2s_mask;
    uint32_t c2s_bytes_total;
    uint32_t s2c_bytes_total;

    /* Wire observer for echo verification */
    bool record_wire;
    uint8_t last_c2s_bytes[64];
    size_t last_c2s_len;
    uint8_t last_s2c_bytes[64];
    size_t last_s2c_len;
} lb_bus_t;

static void lb_ring_push(lb_ring_t *r, const uint8_t *data, size_t len) {
    size_t i;
    for (i = 0U; i < len; ++i) {
        if (r->count < LB_RING_CAP) {
            r->buf[r->tail] = data[i];
            r->tail = (r->tail + 1U) % LB_RING_CAP;
            r->count += 1U;
        }
    }
}

static size_t lb_ring_pop(lb_ring_t *r, uint8_t *out, size_t len) {
    size_t n = 0U;
    while ((n < len) && (r->count > 0U)) {
        out[n++] = r->buf[r->head];
        r->head = (r->head + 1U) % LB_RING_CAP;
        r->count -= 1U;
    }
    return n;
}

static int lb_srv_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    lb_bus_t *bus = (lb_bus_t *)ud;
    (void)timeout_ms;
    bus->s2c_bytes_total += (uint32_t)len;
    if (bus->record_wire) {
        size_t i;
        for (i = 0U; (i < len) && (bus->last_s2c_len < sizeof(bus->last_s2c_bytes)); ++i) {
            bus->last_s2c_bytes[bus->last_s2c_len++] = buf[i];
        }
    }
    lb_ring_push(&bus->s2c, buf, len);
    return (int)len;
}

static bool lb_srv_set_baud(uint32_t baud, void *ud) {
    lb_bus_t *bus = (lb_bus_t *)ud;
    bus->srv_baud = baud;
    return true;
}

static int lb_cli_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    lb_bus_t *bus = (lb_bus_t *)ud;
    size_t i;
    (void)timeout_ms;

    for (i = 0U; i < len; ++i) {
        uint8_t b = buf[i];
        bus->c2s_bytes_total += 1U;
        if (bus->record_wire && (bus->last_c2s_len < sizeof(bus->last_c2s_bytes))) {
            bus->last_c2s_bytes[bus->last_c2s_len++] = b;
        }
        if (bus->drop_all_c2s) {
            continue;
        }
        if (bus->flip_c2s_once) {
            if (bus->flip_c2s_countdown == 0U) {
                b = (uint8_t)(b ^ bus->flip_c2s_mask);
                bus->flip_c2s_once = false;
            } else {
                bus->flip_c2s_countdown -= 1U;
            }
        }
        if (bus->cli_baud == bus->srv_baud) {
            olnk_server_feed_bytes(bus->srv, &b, 1U);
        }
    }
    return (int)len;
}

static int lb_cli_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    lb_bus_t *bus = (lb_bus_t *)ud;
    size_t n = lb_ring_pop(&bus->s2c, buf, len);
    if ((n == 0U) && (timeout_ms > 0U)) {
        /* Advance server timers on client read timeout (for silent drain / beacon expiry) */
        olnk_server_tick(bus->srv, timeout_ms);
        n = lb_ring_pop(&bus->s2c, buf, len);
    }
    return (int)n;
}

static bool lb_cli_set_baud(uint32_t baud, void *ud) {
    lb_bus_t *bus = (lb_bus_t *)ud;
    bus->cli_baud = baud;
    return true;
}

static void lb_setup(
    lb_bus_t *bus,
    olnk_server_t *srv,
    olnk_ctx_t *cli,
    olnk_storage_ops_t storage
) {
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;

    memset(bus, 0, sizeof(*bus));
    bus->srv = srv;
    bus->cli_baud = 9600UL;
    bus->srv_baud = 9600UL;

    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = lb_srv_write;
    srv_tr.set_baud = lb_srv_set_baud;
    srv_tr.user_data = bus;

    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = lb_cli_read;
    cli_tr.write = lb_cli_write;
    cli_tr.set_baud = lb_cli_set_baud;
    cli_tr.user_data = bus;

    EXPECT_EQ_U32(olnk_server_init(srv, srv_tr, storage), OLNK_OK);
    EXPECT_EQ_U32(olnk_init(cli, cli_tr), OLNK_OK);
}

/* =========================================================================
 * Test 1: CRC-16/GENIBUS & Check Residue 0x1D0F
 * ========================================================================= */

static void test_crc16_genibus_and_residue(void) {
    /* 1. Standard ASCII "123456789" -> CCITT-FALSE 0x29B1, GENIBUS 0xD64E */
    const uint8_t std_msg[9] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
    const uint8_t std_with_crc[11] = {
        '1', '2', '3', '4', '5', '6', '7', '8', '9', 0xD6U, 0x4EU
    };
    /* 2. Sync Trigger (0x00, len=2): 02 00 00 -> 0x5D03 */
    const uint8_t sync_trig[5] = { 0x02U, 0x00U, 0x00U, 0x5DU, 0x03U };
    /* 3. Get Drive Info C: (0x1C, len=2): 02 1C 02 -> 0x3B5F */
    const uint8_t get_info[5] = { 0x02U, 0x1CU, 0x02U, 0x3BU, 0x5FU };
    /* 4. Read Sector LBA 0x53 (0x04, len=11) -> 0x704E */
    const uint8_t read_req[14] = {
        0x0BU, 0x04U, 0x02U, 0xF8U, 0x01U, 0x00U, 0xFFU, 0xFFU,
        0x53U, 0x00U, 0x00U, 0x00U, 0x70U, 0x4EU
    };
    uint8_t corrupt[14];

    EXPECT_EQ_U32(olnk_crc16_ccitt(std_msg, sizeof(std_msg)), 0x29B1U);
    EXPECT_EQ_U32(olnk_crc16_genibus(std_msg, sizeof(std_msg)), 0xD64EU);
    EXPECT_EQ_U32(olnk_crc16_ccitt(std_with_crc, sizeof(std_with_crc)), OLNK_CRC16_RESIDUE_GOOD);
    EXPECT_TRUE(olnk_crc16_check_residue(std_with_crc, sizeof(std_with_crc)));

    EXPECT_EQ_U32(olnk_crc16_genibus(sync_trig, 3U), 0x5D03U);
    EXPECT_TRUE(olnk_crc16_check_residue(sync_trig, sizeof(sync_trig)));

    EXPECT_EQ_U32(olnk_crc16_genibus(get_info, 3U), 0x3B5FU);
    EXPECT_TRUE(olnk_crc16_check_residue(get_info, sizeof(get_info)));

    EXPECT_EQ_U32(olnk_crc16_genibus(read_req, 12U), 0x704EU);
    EXPECT_TRUE(olnk_crc16_check_residue(read_req, sizeof(read_req)));

    memcpy(corrupt, read_req, sizeof(corrupt));
    corrupt[13] ^= 0x01U; /* Matches Fixture 22 */
    EXPECT_TRUE(!olnk_crc16_check_residue(corrupt, sizeof(corrupt)));
}

/* =========================================================================
 * Test 2: Header Bits, ACK Calculation, Keepalive, Turnaround, Baud Table
 * ========================================================================= */

static void test_protocol_tokens_and_wire_framing(void) {
    static uint8_t wire[OLNK_FRAME_BUFFER_SIZE];
    static uint8_t payload_big[8192];
    size_t wire_len = 0U;
    size_t consumed = 0U;
    olnk_wire_frame_t f;
    bool echo = false;
    uint8_t idx = 0U;
    size_t i;

    /* Header ACK Echo vs Burst */
    EXPECT_EQ_U32(olnk_hdr_compute_ack(0x80U, true), 0x7FU);
    EXPECT_EQ_U32(olnk_hdr_compute_ack(0x80U, false), 0x7BU);
    EXPECT_EQ_U32(olnk_hdr_compute_ack(0x84U, false), 0x7FU);
    EXPECT_TRUE(olnk_hdr_verify_ack(0x80U, 0x7FU, &echo) && echo);
    EXPECT_TRUE(olnk_hdr_verify_ack(0x80U, 0x7BU, &echo) && (!echo));
    EXPECT_TRUE(!olnk_hdr_verify_ack(0x80U, 0x7EU, &echo));

    /* Keepalive bytes for seq 0..3 -> 0xFD, 0xFC, 0xFF, 0xFE */
    EXPECT_EQ_U32(olnk_keepalive_byte(0U), 0xFDU);
    EXPECT_EQ_U32(olnk_keepalive_byte(1U), 0xFCU);
    EXPECT_EQ_U32(olnk_keepalive_byte(2U), 0xFFU);
    EXPECT_EQ_U32(olnk_keepalive_byte(3U), 0xFEU);

    /* Baud request bytes never collide with keepalive bytes for any seq */
    for (i = 0U; i < 4U; ++i) {
        EXPECT_TRUE(olnk_baud_req_byte((uint8_t)i) != olnk_keepalive_byte((uint8_t)i));
    }

    /* Baud index table */
    EXPECT_EQ_U32(olnk_baud_index_to_bps(OLNK_BAUD_9600), 9600UL);
    EXPECT_EQ_U32(olnk_baud_index_to_divisor(OLNK_BAUD_9600), 12U);
    EXPECT_EQ_U32(olnk_baud_index_to_bps(OLNK_BAUD_115200), 115200UL);
    EXPECT_EQ_U32(olnk_baud_index_to_divisor(OLNK_BAUD_115200), 1U);
    EXPECT_TRUE(olnk_bps_to_baud_index(38400UL, &idx) && (idx == OLNK_BAUD_38400));
    EXPECT_TRUE(!olnk_bps_to_baud_index(14400UL, &idx));

    /* Exact wire encoding match for Fixture 01: 80 02 00 00 5d 03 */
    {
        const uint8_t trig[2] = { 0x00U, 0x00U };
        const uint8_t expect[6] = { 0x80U, 0x02U, 0x00U, 0x00U, 0x5DU, 0x03U };
        EXPECT_EQ_U32(olnk_wire_frame_encode(0U, false, false, trig, 2U, wire, sizeof(wire), &wire_len), OLNK_OK);
        EXPECT_EQ_U32(wire_len, 6U);
        EXPECT_TRUE(memcmp(wire, expect, 6U) == 0);
        EXPECT_EQ_U32(olnk_wire_frame_decode(wire, wire_len, &f, &consumed), OLNK_OK);
        EXPECT_EQ_U32(consumed, 6U);
        EXPECT_EQ_U32(f.crc16, 0x5D03U);
        EXPECT_TRUE(f.is_short_len && !f.more_fragments && !f.echo_request);
    }

    /* Max-size 8192 B fragmented frame (8197 B on wire) */
    for (i = 0U; i < sizeof(payload_big); ++i) {
        payload_big[i] = (uint8_t)((i * 13U + 5U) & 0xFFU);
    }
    EXPECT_EQ_U32(olnk_wire_frame_encode(2U, true, false, payload_big, 8192U, wire, sizeof(wire), &wire_len), OLNK_OK);
    EXPECT_EQ_U32(wire_len, OLNK_FRAME_BUFFER_SIZE);
    EXPECT_EQ_U32(wire[0], 0x42U);
    EXPECT_EQ_U32(olnk_wire_frame_decode(wire, wire_len, &f, &consumed), OLNK_OK);
    EXPECT_EQ_U32(f.payload_length, 8192U);
    EXPECT_EQ_U32(f.sequence_number, 2U);
    EXPECT_TRUE(!f.is_short_len && f.more_fragments);
    EXPECT_TRUE(memcmp(f.payload, payload_big, 8192U) == 0);

    /* Reserved header bits (Fixture 24: 0x98) -> OLNK_ERR_INVALID_FRAME */
    {
        const uint8_t bad_hdr[6] = { 0x98U, 0x02U, 0x00U, 0x00U, 0x5DU, 0x03U };
        EXPECT_EQ_U32(olnk_wire_frame_decode(bad_hdr, sizeof(bad_hdr), &f, &consumed), OLNK_ERR_INVALID_FRAME);
    }

    /* Truncated frame -> OLNK_ERR_NEED_DATA */
    EXPECT_EQ_U32(olnk_wire_frame_decode(wire, 100U, &f, &consumed), OLNK_ERR_NEED_DATA);

    /* Oversized length (> 8192) -> OLNK_ERR_BUFFER_OVERFLOW */
    {
        uint8_t over[5] = { 0x00U, 0x01U, 0x20U, 0x00U, 0x00U }; /* len = 8193 */
        EXPECT_EQ_U32(olnk_wire_frame_decode(over, sizeof(over), &f, &consumed), OLNK_ERR_BUFFER_OVERFLOW);
    }
}

/* =========================================================================
 * Test 3: Streaming Canonical Frame Parser & Fault Recovery
 * ========================================================================= */

typedef struct {
    uint32_t count;
    olnk_wire_frame_t last;
} parser_sink_t;

static void on_parsed_frame(const olnk_wire_frame_t *frame, void *ud) {
    parser_sink_t *s = (parser_sink_t *)ud;
    s->count += 1U;
    s->last = *frame;
}

static void test_streaming_parser_and_faults(void) {
    static olnk_ctx_t ctx;
    olnk_transport_t tr;
    parser_sink_t sink;
    const uint8_t valid_read_req[15] = {
        0x83U, 0x0BU, 0x04U, 0x02U, 0xF8U, 0x01U, 0x00U, 0xFFU,
        0xFFU, 0x53U, 0x00U, 0x00U, 0x00U, 0x70U, 0x4EU
    };
    uint8_t bad_crc[15];
    const uint8_t bad_rsvd[6] = { 0x98U, 0x02U, 0x00U, 0x00U, 0x5DU, 0x03U };
    size_t i;
    size_t consumed = 0U;

    memset(&tr, 0, sizeof(tr));
    memset(&sink, 0, sizeof(sink));
    EXPECT_EQ_U32(olnk_init(&ctx, tr), OLNK_OK);
    olnk_set_frame_handler(&ctx, on_parsed_frame, &sink);

    /* Byte-by-byte valid frame (Fixture 13) */
    for (i = 0U; i < sizeof(valid_read_req); ++i) {
        olnk_status_t st = olnk_feed_bytes(&ctx, &valid_read_req[i], 1U, &consumed);
        EXPECT_EQ_U32(consumed, 1U);
        if (i + 1U < sizeof(valid_read_req)) {
            EXPECT_EQ_U32(st, OLNK_ERR_NEED_DATA);
        } else {
            EXPECT_EQ_U32(st, OLNK_OK);
        }
    }
    EXPECT_EQ_U32(sink.count, 1U);
    EXPECT_EQ_U32(sink.last.sequence_number, 3U);
    EXPECT_EQ_U32(sink.last.crc16, 0x704EU);

    /* Bitflip -> CHECKSUM_MISMATCH */
    memcpy(bad_crc, valid_read_req, sizeof(bad_crc));
    bad_crc[14] ^= 0x01U;
    EXPECT_EQ_U32(olnk_feed_bytes(&ctx, bad_crc, sizeof(bad_crc), &consumed), OLNK_ERR_CHECKSUM_MISMATCH);
    EXPECT_EQ_U32(ctx.frames_rx_err, 1U);

    /* Reserved header bits -> immediate OLNK_ERR_INVALID_FRAME on byte 0 */
    EXPECT_EQ_U32(olnk_feed_bytes(&ctx, bad_rsvd, sizeof(bad_rsvd), &consumed), OLNK_ERR_INVALID_FRAME);
    EXPECT_EQ_U32(consumed, 1U);
    EXPECT_EQ_U32(ctx.frames_rx_err, 2U);

    /* Clean recovery on next valid frame */
    EXPECT_EQ_U32(olnk_feed_bytes(&ctx, valid_read_req, sizeof(valid_read_req), &consumed), OLNK_OK);
    EXPECT_EQ_U32(sink.count, 2U);
}

/* =========================================================================
 * Test 4: Phase A Sync, Phase B Baud Negotiation (3->7) & Fallback
 * ========================================================================= */

static void test_sync_and_baud_negotiation_and_fallback(void) {
    static olnk_server_t srv;
    static olnk_ctx_t cli;
    static lb_bus_t bus;
    static uint8_t disk[OLNK_SECTOR_SIZE * 4U];
    olnk_mem_drive_t drv;

    olnk_fat_build_synthetic_vbr(disk, 4UL, 0xF0U, "BAUD_TEST", 0x12345678UL);
    olnk_mem_drive_init(&drv, disk, 4UL);

    /* 4a. Full step-up 9600 -> 19200 -> 38400 -> 57600 -> 115200 */
    lb_setup(&bus, &srv, &cli, olnk_mem_drive_ops(&drv));
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);
    EXPECT_EQ_U32(cli.current_baud_idx, OLNK_BAUD_115200);
    EXPECT_EQ_U32(srv.link.current_baud_idx, OLNK_BAUD_115200);
    EXPECT_EQ_U32(bus.cli_baud, 115200UL);
    EXPECT_EQ_U32(bus.srv_baud, 115200UL);
    EXPECT_EQ_U32(cli.baud_switches, 4U);
    EXPECT_EQ_U32(srv.link.baud_switches, 4U);

    /* 4b. Server ceiling cap at 19200 -> client negotiates 19200 & clamps safely */
    lb_setup(&bus, &srv, &cli, olnk_mem_drive_ops(&drv));
    srv.link.max_baud_idx = OLNK_BAUD_19200;
    cli.max_baud_idx = OLNK_BAUD_115200;
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);
    EXPECT_EQ_U32(cli.current_baud_idx, OLNK_BAUD_19200);
    EXPECT_EQ_U32(cli.max_baud_idx, OLNK_BAUD_19200);
    EXPECT_EQ_U32(srv.link.current_baud_idx, OLNK_BAUD_19200);
    EXPECT_EQ_U32(bus.cli_baud, 19200UL);
    EXPECT_EQ_U32(bus.srv_baud, 19200UL);

    /* 4c. Line quality failure during 38400 test -> both sides revert to 19200 */
    lb_setup(&bus, &srv, &cli, olnk_mem_drive_ops(&drv));
    cli.max_baud_idx = OLNK_BAUD_19200;
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);
    EXPECT_EQ_U32(bus.cli_baud, 19200UL);

    /* Corrupt 5th TX byte during 19200->38400 negotiation (hits TEST_TX) */
    bus.flip_c2s_once = true;
    bus.flip_c2s_countdown = 5U;
    bus.flip_c2s_mask = 0x80U;
    EXPECT_TRUE(olnk_link_negotiate_baud_initiator(&cli, OLNK_BAUD_38400) != OLNK_OK);
    EXPECT_EQ_U32(cli.current_baud_idx, OLNK_BAUD_19200);
    EXPECT_EQ_U32(srv.link.current_baud_idx, OLNK_BAUD_19200);
    EXPECT_EQ_U32(bus.cli_baud, 19200UL);
    EXPECT_EQ_U32(bus.srv_baud, 19200UL);
}

/* =========================================================================
 * Test 5: Echo Mode (crc_lo NOT echoed) vs Burst Mode & Burst->Echo Recovery
 * ========================================================================= */

static void test_echo_vs_burst_and_error_recovery(void) {
    static olnk_server_t srv;
    static olnk_ctx_t cli;
    static lb_bus_t bus;
    static uint8_t disk[OLNK_SECTOR_SIZE * 4U];
    olnk_mem_drive_t drv;
    uint8_t msg[32];
    size_t msg_len = 0U;
    uint16_t rx_len = 0U;
    bool more = false;
    olnk_get_drive_info_req_t req = { OLNK_OP_GET_DRIVE_INFO, 0U };

    olnk_fat_build_synthetic_vbr(disk, 4UL, 0xF0U, "ECHO_TEST", 0xAABBCCDDUL);
    olnk_mem_drive_init(&drv, disk, 4UL);

    /* 5a. Echo-Paced Mode: verify exact wire bytes (crc_lo NOT echoed!) */
    lb_setup(&bus, &srv, &cli, olnk_mem_drive_ops(&drv));
    cli.max_baud_idx = OLNK_BAUD_9600;
    srv.link.local_requires_echo = true;
    cli.local_requires_echo = true;
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);

    (void)olnk_encode_get_drive_info_req(&req, msg, sizeof(msg), &msg_len);
    bus.record_wire = true;
    bus.last_c2s_len = 0U;
    bus.last_s2c_len = 0U;
    EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
    bus.record_wire = false;

    /* Frame: hdr(80), len(02), op(1C), unit(00), crc_hi, crc_lo (6 bytes C->S).
     * Echo S->C must be: ack_hdr(7F), len(02), op(1C), unit(00), crc_hi, final_ack(80)
     * — exactly 6 bytes (crc_lo is NOT echoed, directly final_ack == 0x80)! */
    EXPECT_EQ_U32(bus.last_c2s_len, 6U);
    EXPECT_EQ_U32(bus.last_s2c_len, 6U);
    EXPECT_EQ_U32(bus.last_s2c_bytes[0], 0x7FU); /* ~0x80 => Echo mode */
    EXPECT_EQ_U32(bus.last_s2c_bytes[1], 0x02U);
    EXPECT_EQ_U32(bus.last_s2c_bytes[2], OLNK_OP_GET_DRIVE_INFO);
    EXPECT_EQ_U32(bus.last_s2c_bytes[3], 0x00U);
    EXPECT_EQ_U32(bus.last_s2c_bytes[4], bus.last_c2s_bytes[4]); /* crc_hi echoed */
    EXPECT_EQ_U32(bus.last_s2c_bytes[5], 0x80U); /* final_ack == hdr (NOT crc_lo!) */

    EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
    EXPECT_EQ_U32(rx_len, OLNK_LEN_GET_DRIVE_INFO_RSP);
    EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);

    /* 5b. Burst (No-Echo) Mode: verify ack_hdr = (~hdr) & 0xFB and only 2 bytes S->C! */
    srv.link.local_requires_echo = false;
    cli.local_requires_echo = false;
    (void)olnk_encode_get_drive_info_req(&req, msg, sizeof(msg), &msg_len);
    bus.record_wire = true;
    bus.last_c2s_len = 0U;
    bus.last_s2c_len = 0U;
    EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
    bus.record_wire = false;

    EXPECT_EQ_U32(bus.last_c2s_len, 6U);
    EXPECT_EQ_U32(bus.last_s2c_len, 2U); /* Only ack_hdr and final_ack! */
    EXPECT_EQ_U32(bus.last_s2c_bytes[0], (uint8_t)((~(unsigned int)bus.last_c2s_bytes[0]) & 0xFBU));
    EXPECT_EQ_U32(bus.last_s2c_bytes[1], bus.last_c2s_bytes[0]);

    EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);

    /* 5c. Fault Injection in Burst Mode: bitflip -> silent drain -> auto Echo retry succeeds! */
    (void)olnk_encode_get_drive_info_req(&req, msg, sizeof(msg), &msg_len);
    bus.flip_c2s_once = true;
    bus.flip_c2s_countdown = 3U; /* Flip payload byte inside Burst frame */
    bus.flip_c2s_mask = 0x01U;
    EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
    EXPECT_TRUE(cli.peer_echo_forced);
    EXPECT_EQ_U32(cli.frames_tx_retry, 1U);
    EXPECT_EQ_U32(srv.link.frames_rx_err, 1U);

    EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
}

/* =========================================================================
 * Test 6: Full Multi-Drive End-to-End RPC Suite (MBR + FAT12/FAT16 + Keepalive)
 * ========================================================================= */

static void test_end_to_end_rpc_and_session_resumption(void) {
    static olnk_server_t srv;
    static olnk_ctx_t cli;
    static lb_bus_t bus;
    static uint8_t floppy_a[OLNK_SECTOR_SIZE * 16U];
    static uint8_t floppy_b[OLNK_SECTOR_SIZE * 16U];
    /* Partitioned disk image: MBR at LBA 0 + FAT16 volume starting at LBA 17 (48 sectors total) */
    static uint8_t hdd_c[OLNK_SECTOR_SIZE * 65U];
    static uint8_t pattern_20k[OLNK_SECTOR_SIZE * 40U]; /* 20,480 B = 2x 8192 + 4096 B! */
    static uint8_t readback_20k[OLNK_SECTOR_SIZE * 40U];

    olnk_mem_drive_t drv_a;
    olnk_mem_drive_t drv_c;
    olnk_mem_drive_set_t dset;
    uint8_t msg[256];
    size_t msg_len = 0U;
    uint16_t rx_len = 0U;
    uint32_t total_rx = 0UL;
    bool more = false;
    uint32_t saved_server_id = 0UL;
    size_t i;

    memset(floppy_a, 0, sizeof(floppy_a));
    memset(floppy_b, 0, sizeof(floppy_b));
    memset(hdd_c, 0, sizeof(hdd_c));

    olnk_fat_build_synthetic_vbr(floppy_a, 16UL, 0xF0U, "DISK_A", 0xFACA1E25UL);
    olnk_fat_build_synthetic_vbr(floppy_b, 16UL, 0xF0U, "DISK_B", 0x41011E25UL);

    /* Build MBR at sector 0 pointing to FAT16 partition at LBA 17 (48 sectors) */
    hdd_c[0x1BEU + 0U] = 0x80U;
    hdd_c[0x1BEU + 4U] = 0x04U; /* FAT16 < 32MB */
    olnk_write_u32_le(&hdd_c[0x1BEU + 8U], 17UL);
    olnk_write_u32_le(&hdd_c[0x1BEU + 12U], 48UL);
    hdd_c[510] = 0x55U;
    hdd_c[511] = 0xAAU;
    olnk_fat_build_synthetic_vbr(&hdd_c[17U * OLNK_SECTOR_SIZE], 48UL, 0xF8U, "DOS622_SRV", 0x29661CF8UL);

    olnk_mem_drive_init(&drv_a, floppy_a, 16UL);
    olnk_mem_drive_init(&drv_c, hdd_c, 65UL);
    EXPECT_EQ_U32(drv_c.partition_lba, 17UL);
    EXPECT_EQ_U32(drv_c.volume_sectors, 48UL);

    memset(&dset, 0, sizeof(dset));
    dset.drives[0] = &drv_a; /* Server A: */
    dset.drives[2] = &drv_c; /* Server C: */
    dset.drive_count = 3U;

    lb_setup(&bus, &srv, &cli, olnk_mem_drive_set_ops(&dset));
    srv.idle_disconnect_ms = 1000UL;
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);

    /* 1. 0x00 SESSION_SYNC (initial) */
    {
        olnk_sync_trigger_t trig = { OLNK_OP_SESSION_SYNC, 0U };
        olnk_session_sync_req_t req;
        olnk_session_sync_resp_t resp;
        memset(&req, 0, sizeof(req));
        req.client_version = OLNK_CLIENT_VERSION_DOS622;
        req.proto_major = 1U;
        req.capability = 1U;
        req.max_block_size = 8192U;
        req.client_id = 0xAD37AFF7UL;
        req.server_id = 0UL;

        (void)olnk_encode_sync_trigger(&trig, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        (void)olnk_encode_session_sync_req(&req, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, OLNK_LEN_SESSION_SYNC_RESP);
        EXPECT_EQ_U32(olnk_decode_session_sync_resp(msg, rx_len, &resp), OLNK_OK);
        EXPECT_EQ_U32(resp.server_version, OLNK_SERVER_VERSION_DOS622);
        EXPECT_EQ_U32(resp.ready_flag, 1U);
        EXPECT_EQ_U32(resp.prev_client_id, 0UL);
        EXPECT_TRUE(resp.server_id != 0UL);
        saved_server_id = resp.server_id;
    }

    /* 2. 0x01 MAP_CONFIG (auto-assigns A:=0 and C:=2 into slots 0 & 1!) */
    {
        olnk_map_config_req_t req;
        olnk_map_config_resp_t resp;
        memset(&req, 0, sizeof(req));
        req.opcode = OLNK_OP_MAP_CONFIG;
        req.client_proto_ver = OLNK_MAP_PROTO_VER;
        req.client_dos_minor = 22U;
        req.client_dos_major = 6U;
        req.max_client_drives = 4U;
        req.first_client_drive = 3U;
        req.lpt_map_req[0] = OLNK_MAP_NONE;
        req.lpt_map_req[1] = OLNK_MAP_AUTO;
        req.lpt_map_req[2] = OLNK_MAP_AUTO;
        memset(req.drive_map_req, OLNK_MAP_AUTO, sizeof(req.drive_map_req));

        (void)olnk_encode_map_config_req(&req, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_map_config_resp(msg, rx_len, &resp), OLNK_OK);
        EXPECT_EQ_U32(resp.server_drive_count, 3U);
        EXPECT_EQ_U32(resp.drive_map_resp[0], 0U);
        EXPECT_EQ_U32(resp.drive_map_resp[1], 2U);
        EXPECT_EQ_U32(resp.drive_map_resp[2], OLNK_MAP_AUTO);
        EXPECT_EQ_U32(resp.server_drive_attrs[0], OLNK_DRIVE_ATTR_DEFAULT);
        EXPECT_EQ_U32(resp.server_drive_attrs[2], OLNK_DRIVE_ATTR_DEFAULT);
    }

    /* 3. 0x16 / 0x17 BLK_DEVICE_OPEN & CLOSE + 0x07 DRIVE_INCOMPAT (one-way) */
    {
        olnk_unit_ctrl_req_t ureq = { OLNK_OP_BLK_DEVICE_OPEN, 2U };
        olnk_drive_incompat_t inc = { OLNK_OP_DRIVE_INCOMPAT, 0xFFU, 1U, 0x00U, 5U };
        uint16_t st = 0U;

        (void)olnk_encode_unit_ctrl_req(&ureq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_status_only_resp(msg, rx_len, &st), OLNK_OK);
        EXPECT_EQ_U32(st, OLNK_DOS_STATUS_DONE);

        /* One-way 0x07 DRIVE_INCOMPAT: no turnaround, no server response */
        (void)olnk_encode_drive_incompat(&inc, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
    }

    /* 4. 0x1D GENERIC_IOCTL Get Media ID (08h/66h) + Set Media ID (08h/46h) + Unsupported */
    {
        olnk_generic_ioctl_req_t ireq = { OLNK_OP_GENERIC_IOCTL, 2U, OLNK_IOCTL_CAT_DISK, OLNK_IOCTL_FN_GET_MEDIA_ID };
        olnk_generic_ioctl_mid_t mid;
        uint16_t st = 0U;

        (void)olnk_encode_generic_ioctl_req(&ireq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_status_only_resp(msg, rx_len, &st), OLNK_OK);
        EXPECT_EQ_U32(st, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_generic_ioctl_mid(msg, rx_len, &mid), OLNK_OK);
        EXPECT_EQ_U32(mid.serial_number, 0x29661CF8UL);
        EXPECT_TRUE(memcmp(mid.volume_label, "DOS622_SRV ", 11U) == 0);

        /* Set Media ID (08h/46h) -> verify updated serial */
        ireq.function = OLNK_IOCTL_FN_SET_MEDIA_ID;
        mid.serial_number = 0xDEADBEEFUL;
        memcpy(mid.volume_label, "NEW_LABEL  ", 11U);
        (void)olnk_encode_generic_ioctl_req(&ireq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        (void)olnk_encode_generic_ioctl_mid(&mid, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_status_only_resp(msg, rx_len, &st), OLNK_OK);
        EXPECT_EQ_U32(st, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(drv_c.info.volume_serial, 0xDEADBEEFUL);
    }

    /* 5. Multi-Fragment 20 KiB (40 sectors = 8192 + 8192 + 4096 B) WRITE_VERIFY & READ on C: */
    for (i = 0U; i < sizeof(pattern_20k); ++i) {
        pattern_20k[i] = (uint8_t)((i * 73U + 19U) & 0xFFU);
    }
    {
        olnk_sector_io_req_t wreq = { OLNK_OP_WRITE_VERIFY, 2U, 0xF8U, 40U, 0xFFFFU, 4UL };
        olnk_sector_io_resp_t wresp;
        (void)olnk_encode_sector_io_req(&wreq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_message(&cli, pattern_20k, (uint32_t)sizeof(pattern_20k)), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_sector_io_resp(msg, rx_len, &wresp), OLNK_OK);
        EXPECT_EQ_U32(wresp.status, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(wresp.sectors_transferred, 40U);

        /* Verify write landed at physical LBA = partition_lba(17) + 4 = 21! */
        EXPECT_TRUE(memcmp(&hdd_c[21U * OLNK_SECTOR_SIZE], pattern_20k, sizeof(pattern_20k)) == 0);

        /* Read back 40 sectors via 3 fragments */
        wreq.opcode = OLNK_OP_READ_SECTORS;
        (void)olnk_encode_sector_io_req(&wreq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_sector_io_resp(msg, rx_len, &wresp), OLNK_OK);
        EXPECT_EQ_U32(wresp.status, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(wresp.sectors_transferred, 40U);
        EXPECT_EQ_U32(olnk_link_recv_message(&cli, readback_20k, (uint32_t)sizeof(readback_20k), &total_rx, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(total_rx, (uint32_t)sizeof(pattern_20k));
        EXPECT_TRUE(memcmp(readback_20k, pattern_20k, sizeof(pattern_20k)) == 0);
    }

    /* 6. Invalid Disk Change (0x810F with 20-byte Volume ID payload) on A: */
    drv_a.invalid_disk_change = true;
    {
        olnk_sector_io_req_t rreq = { OLNK_OP_READ_SECTORS, 0U, 0xF0U, 1U, 1U, 1UL };
        olnk_sector_io_resp_t rresp;
        (void)olnk_encode_sector_io_req(&rreq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, OLNK_LEN_SECTOR_IO_RESP_CHG);
        EXPECT_EQ_U32(olnk_decode_sector_io_resp(msg, rx_len, &rresp), OLNK_OK);
        EXPECT_EQ_U32(rresp.status, OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_INVALID_DISK_CHG));
        EXPECT_TRUE(rresp.has_volume_id);
        EXPECT_TRUE(strcmp(rresp.volume_label, "DISK_A") == 0);
        EXPECT_EQ_U32(rresp.volume_serial, 0xFACA1E25UL);
    }

    /* 7. Idle Keepalives, Blackout Disconnect (>10 misses), Reconnect & Session Resumption! */
    EXPECT_EQ_U32(olnk_link_send_keepalive(&cli), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_send_keepalive(&cli), OLNK_OK);
    EXPECT_TRUE(srv.link.keepalives_ok >= 2U);

    bus.drop_all_c2s = true;
    for (i = 0U; i < OLNK_KEEPALIVE_MAX_MISSED; ++i) {
        EXPECT_EQ_U32(olnk_link_send_keepalive(&cli), OLNK_ERR_HAL_TIMEOUT);
    }
    /* 11th miss drops link to 9600 bps */
    EXPECT_EQ_U32(olnk_link_send_keepalive(&cli), OLNK_ERR_DISCONNECTED);
    EXPECT_EQ_U32(cli.link_state, OLNK_LINK_DISCONNECTED);
    EXPECT_EQ_U32(bus.cli_baud, 9600UL);

    /* Server detects idle silence and drops back to 9600 bps, preserving session IDs */
    olnk_server_tick(&srv, 1000UL);
    EXPECT_EQ_U32(srv.srv_state, OLNK_SRV_SYNC_WAIT_AA);
    EXPECT_EQ_U32(bus.srv_baud, 9600UL);

    /* Restore line, reconnect, and verify transparent Session Resumption! */
    bus.drop_all_c2s = false;
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);
    EXPECT_EQ_U32(bus.cli_baud, 115200UL);
    {
        olnk_sync_trigger_t trig = { OLNK_OP_SESSION_SYNC, 0U };
        olnk_session_sync_req_t req;
        olnk_session_sync_resp_t resp;
        memset(&req, 0, sizeof(req));
        req.client_version = OLNK_CLIENT_VERSION_DOS622;
        req.proto_major = 1U;
        req.capability = 1U;
        req.max_block_size = 8192U;
        req.client_id = 0xAD37AFF7UL;
        req.server_id = saved_server_id;

        (void)olnk_encode_sync_trigger(&trig, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        (void)olnk_encode_session_sync_req(&req, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_session_sync_resp(msg, rx_len, &resp), OLNK_OK);
        EXPECT_EQ_U32(resp.prev_client_id, 0xAD37AFF7UL);
        EXPECT_EQ_U32(resp.server_id, saved_server_id);
        EXPECT_TRUE(srv.link.session_resumed);
    }
}

/* =========================================================================
 * Test 7: Storage Helpers (VHD Footer, Size Formatting, FAT12/FAT16 Parsing)
 * ========================================================================= */

static void test_storage_helpers(void) {
    uint8_t tail[OLNK_SECTOR_SIZE];
    char size_str[10];

    memset(tail, 0, sizeof(tail));
    EXPECT_TRUE(!olnk_vhd_has_fixed_footer(tail));
    memcpy(tail, "conectix", 8U);
    EXPECT_TRUE(olnk_vhd_has_fixed_footer(tail));

    olnk_fat_format_size_string(20791UL, 512U, size_str);
    EXPECT_TRUE(strcmp(size_str, "(10Mb)") == 0);

    olnk_fat_format_size_string(2880UL, 512U, size_str);
    EXPECT_TRUE(strcmp(size_str, "(1440Kb)") == 0);
}

/* =========================================================================
 * Test 8: High-Level olnk_client_* Engine End-to-End Against olnk_server_t
 * ========================================================================= */

static void test_high_level_client_rpc_engine(void) {
    static olnk_server_t srv;
    static olnk_client_t cli;
    static lb_bus_t bus;
    static uint8_t disk[OLNK_SECTOR_SIZE * 48U];
    static uint8_t tx_buf[OLNK_SECTOR_SIZE * 24U]; /* 12 KiB (> 8192 B multi-fragment!) */
    static uint8_t rx_buf[OLNK_SECTOR_SIZE * 24U];

    olnk_mem_drive_t drv;
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_session_sync_resp_t sresp;
    olnk_map_config_resp_t mresp;
    olnk_get_drive_info_resp_t gresp;
    olnk_media_check_resp_t mcresp;
    olnk_build_bpb_resp_t bresp;
    olnk_sector_io_resp_t ior;
    olnk_generic_ioctl_mid_t mid;
    uint16_t dos_st = 0U;
    size_t i;

    memset(disk, 0, sizeof(disk));
    olnk_fat_build_synthetic_vbr(disk, 48UL, 0xF8U, "CLIENT_API", 0xCAFE1234UL);
    olnk_mem_drive_init(&drv, disk, 48UL);

    memset(&bus, 0, sizeof(bus));
    bus.srv = &srv;
    bus.cli_baud = 9600UL;
    bus.srv_baud = 9600UL;

    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = lb_srv_write;
    srv_tr.set_baud = lb_srv_set_baud;
    srv_tr.user_data = &bus;

    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = lb_cli_read;
    cli_tr.write = lb_cli_write;
    cli_tr.set_baud = lb_cli_set_baud;
    cli_tr.user_data = &bus;

    EXPECT_EQ_U32(olnk_server_init(&srv, srv_tr, olnk_mem_drive_ops(&drv)), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_init(&cli, cli_tr), OLNK_OK);

    /* Phase A + B connect */
    EXPECT_EQ_U32(olnk_client_connect(&cli, 3U), OLNK_OK);
    EXPECT_EQ_U32(bus.cli_baud, 115200UL);
    EXPECT_EQ_U32(bus.srv_baud, 115200UL);

    /* Session sync & Map config */
    EXPECT_EQ_U32(olnk_client_session_sync(&cli, false, &sresp), OLNK_OK);
    EXPECT_EQ_U32(sresp.ready_flag, 1U);
    EXPECT_TRUE(!cli.link.session_resumed);

    EXPECT_EQ_U32(olnk_client_map_config(&cli, 4U, 3U, &mresp), OLNK_OK);
    EXPECT_EQ_U32(mresp.server_drive_count, 1U);
    EXPECT_EQ_U32(mresp.drive_map_resp[0], 0U);
    EXPECT_TRUE(olnk_client_unit_supports_lba32(&cli, 0U));

    /* Drive info, Media Check, Build BPB */
    EXPECT_EQ_U32(olnk_client_get_drive_info(&cli, 0U, &gresp), OLNK_OK);
    EXPECT_TRUE(strcmp(gresp.volume_label, "CLIENT_API") == 0);
    EXPECT_EQ_U32(olnk_client_media_check(&cli, 0U, 0xF8U, &mcresp), OLNK_OK);
    EXPECT_EQ_U32(mcresp.media_status, OLNK_MEDIA_UNCHANGED);
    EXPECT_EQ_U32(olnk_client_build_bpb(&cli, 0U, 0xF8U, &bresp), OLNK_OK);
    EXPECT_TRUE(bresp.has_bpb);
    EXPECT_EQ_U32(bresp.bpb.total_sectors_16, 48U);

    /* Open/Close + One-way Drive Incompat */
    EXPECT_EQ_U32(olnk_client_blk_ctrl(&cli, OLNK_OP_BLK_DEVICE_OPEN, 0U, &dos_st), OLNK_OK);
    EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(olnk_client_drive_incompat(&cli, 1U, 5U), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_blk_ctrl(&cli, OLNK_OP_BLK_DEVICE_CLOSE, 0U, &dos_st), OLNK_OK);
    EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);

    /* Generic IOCTL Get/Set Media ID */
    EXPECT_EQ_U32(olnk_client_get_media_id(&cli, 0U, &dos_st, &mid), OLNK_OK);
    EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(mid.serial_number, 0xCAFE1234UL);
    mid.serial_number = 0x13572468UL;
    EXPECT_EQ_U32(olnk_client_set_media_id(&cli, 0U, &mid, &dos_st), OLNK_OK);
    EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(olnk_client_get_media_id(&cli, 0U, &dos_st, &mid), OLNK_OK);
    EXPECT_EQ_U32(mid.serial_number, 0x13572468UL);

    /* Multi-fragment 12 KiB Write + Read */
    for (i = 0U; i < sizeof(tx_buf); ++i) {
        tx_buf[i] = (uint8_t)((i * 41U + 3U) & 0xFFU);
    }
    EXPECT_EQ_U32(olnk_client_write_sectors(&cli, 0U, 0xF8U, 8UL, 24U, 512U, tx_buf, false, &ior), OLNK_OK);
    EXPECT_EQ_U32(ior.sectors_transferred, 24U);
    EXPECT_EQ_U32(olnk_client_read_sectors(&cli, 0U, 0xF8U, 8UL, 24U, 512U, rx_buf, (uint32_t)sizeof(rx_buf), &ior), OLNK_OK);
    EXPECT_EQ_U32(ior.sectors_transferred, 24U);
    EXPECT_TRUE(memcmp(tx_buf, rx_buf, sizeof(tx_buf)) == 0);

    /* Write-Protect returns DOS 0x8100 cleanly without losing sync */
    drv.write_protected = true;
    EXPECT_EQ_U32(olnk_client_write_sectors(&cli, 0U, 0xF8U, 1UL, 1U, 512U, tx_buf, false, &ior), OLNK_OK);
    EXPECT_EQ_U32(ior.status, OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT));
    EXPECT_EQ_U32(ior.sectors_transferred, 0U);

    /* Keepalive + Disconnect + Session Resumption */
    EXPECT_EQ_U32(olnk_client_keepalive(&cli), OLNK_OK);
    olnk_client_disconnect(&cli);
    olnk_server_drop_link(&srv);
    EXPECT_EQ_U32(olnk_client_connect(&cli, 2U), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_session_sync(&cli, false, &sresp), OLNK_OK);
    EXPECT_TRUE(cli.link.session_resumed);
}

static int dummy_null_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    (void)buf;
    (void)timeout_ms;
    (void)ud;
    return (int)len;
}

typedef struct {
    uint8_t reply_byte;
    uint32_t max_quiet_seen_ms;
    uint16_t reads;
} proto_err_hal_t;

static int proto_err_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    proto_err_hal_t *h = (proto_err_hal_t *)ud;
    if ((h == NULL) || (buf == NULL) || (len == 0U)) {
        return 0;
    }
    h->reads += 1U;
    /* First read of each sync attempt gets a mismatched-baud non-0x00 reply byte;
     * subsequent drain reads return 0 so we can observe the quiet_ms passed in. */
    if ((h->reads % 2U) == 1U) {
        buf[0] = h->reply_byte;
        return 1;
    }
    if (timeout_ms > h->max_quiet_seen_ms) {
        h->max_quiet_seen_ms = timeout_ms;
    }
    return 0;
}

static bool dummy_set_baud(uint32_t baudrate, void *ud) {
    (void)baudrate;
    (void)ud;
    return true;
}

static void test_serial_burst_wire_timeout_and_resync_recovery(void) {
    static olnk_server_t srv;
    olnk_transport_t tr;
    olnk_storage_ops_t st_ops;
    uint8_t aa = OLNK_SYNC_C1;
    uint8_t sync_seq[3] = { OLNK_SYNC_C1, OLNK_SYNC_C2, OLNK_SYNC_C3 };

    memset(&tr, 0, sizeof(tr));
    memset(&st_ops, 0, sizeof(st_ops));
    tr.write = dummy_null_write;
    EXPECT_EQ_U32(olnk_server_init(&srv, tr, st_ops), OLNK_OK);

    /* 1. Burst TX wire-time margin at 9600 bps: 8192 B frame takes ~8.5s on wire
     * (large data TX frames reuse srv.link.rx_buffer, whereas tx_ctrl_buf is 256 B) */
    srv.link.current_baud_idx = (uint8_t)OLNK_BAUD_9600;
    srv.srv_state = (uint8_t)OLNK_SRV_TX_WAIT_FINAL_ACK;
    srv.tx_echo_mode = false;
    srv.tx_stream_total = 8196U;
    srv.tx_payload_ptr = srv.link.rx_buffer;
    srv.tx_payload_len = 8192U;
    srv.tx_retries = 0U;
    srv.state_elapsed_ms = 0UL;

    /* Must NOT time out at 600 ms (or 8000 ms) while UART is still clocking out bytes */
    olnk_server_tick(&srv, 600UL);
    EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_TX_WAIT_FINAL_ACK);
    EXPECT_EQ_U32(srv.link.frames_tx_retry, 0UL);
    olnk_server_tick(&srv, 7400UL);
    EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_TX_WAIT_FINAL_ACK);
    EXPECT_EQ_U32(srv.link.frames_tx_retry, 0UL);

    /* Must still time out & retry once wire serialization + tx_timeout_ms elapses */
    olnk_server_tick(&srv, 3500UL);
    EXPECT_EQ_U32(srv.link.frames_tx_retry, 1UL);
    EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_TX_WAIT_HDR_ACK);

    /* 2. Aborted multi-frame WRITE_DATA at 9600 bps recovers immediately on 0xAA sync */
    olnk_server_drop_link(&srv);
    olnk_server_feed_bytes(&srv, sync_seq, 3U);
    EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_IDLE_RX);
    srv.req_phase = (uint8_t)OLNK_REQ_PHASE_WRITE_DATA;
    olnk_server_feed_bytes(&srv, &aa, 1U);
    EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_SYNC_WAIT_55);
    EXPECT_EQ_U32(srv.req_phase, (uint32_t)OLNK_REQ_PHASE_CMD);

    /* 3. Periodic 0xAA sync probe (>=100 ms gap) breaks out of RX_ERROR_DRAIN at 9600 bps */
    srv.srv_state = (uint8_t)OLNK_SRV_RX_ERROR_DRAIN;
    srv.state_elapsed_ms = 0UL;
    olnk_server_tick(&srv, 150UL);
    olnk_server_feed_bytes(&srv, &aa, 1U);
    EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_SYNC_WAIT_55);

    /* 4. Single corrupted Burst frame at 115200 bps must NOT drop the link, while
     * 3 spaced 9600-bps 0xAA probes (even arriving as 0x00,0x00,0x00,0x00 with seq==0!)
     * MUST drop back to 9600 bps SYNC_WAIT_AA. */
    olnk_server_drop_link(&srv);
    olnk_server_feed_bytes(&srv, sync_seq, 3U);
    srv.link.current_baud_idx = (uint8_t)OLNK_BAUD_115200;
    srv.link.seq = 0U;
    {
        uint8_t burst_glitch[6] = { 0xF8U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U };
        olnk_server_feed_bytes(&srv, burst_glitch, sizeof(burst_glitch));
        EXPECT_EQ_U32(srv.link.current_baud_idx, (uint32_t)OLNK_BAUD_115200);
        EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_RX_ERROR_DRAIN);
        EXPECT_EQ_U32(srv.idle_garbage_count, 1U);
    }

    /* Reset and verify seq==0 + 0x00,0x00,0x00,0x00 (exact 9600 bps 0xAA on 115200 UART) */
    olnk_server_drop_link(&srv);
    olnk_server_feed_bytes(&srv, sync_seq, 3U);
    srv.link.current_baud_idx = (uint8_t)OLNK_BAUD_115200;
    srv.link.seq = 0U;
    {
        uint8_t probe_115k[4] = { 0x00U, 0x00U, 0x00U, 0x00U };
        /* Probe 1: 0x00 matches seq==0 long header -> len=0x0000 -> error 1 + drain */
        olnk_server_feed_bytes(&srv, probe_115k, sizeof(probe_115k));
        EXPECT_EQ_U32(srv.idle_garbage_count, 1U);
        EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_RX_ERROR_DRAIN);

        /* Probe 2 arriving mid-drain (>=50 ms gap) increments to error 2 */
        olnk_server_tick(&srv, 110UL);
        olnk_server_feed_bytes(&srv, probe_115k, sizeof(probe_115k));
        EXPECT_EQ_U32(srv.idle_garbage_count, 2U);

        /* Probe 3 after drain timeout returns to IDLE_RX -> error 3 -> drop to 9600 bps! */
        olnk_server_tick(&srv, 275UL);
        EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_IDLE_RX);
        olnk_server_feed_bytes(&srv, probe_115k, sizeof(probe_115k));
        EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_SYNC_WAIT_AA);
        EXPECT_EQ_U32(srv.link.current_baud_idx, (uint32_t)OLNK_BAUD_9600);
    }

    /* 5. seq==0 at 38400 bps (0x80, 0x78 false short-frame -> RX_PAYLOAD timeout) drops */
    olnk_server_drop_link(&srv);
    olnk_server_feed_bytes(&srv, sync_seq, 3U);
    srv.link.current_baud_idx = (uint8_t)OLNK_BAUD_38400;
    srv.link.seq = 0U;
    {
        uint8_t probe_38k[2] = { 0x80U, 0x78U };
        int p;
        for (p = 0; p < 3; ++p) {
            olnk_server_feed_bytes(&srv, probe_38k, sizeof(probe_38k));
            olnk_server_tick(&srv, 275UL);
        }
        EXPECT_EQ_U32(srv.srv_state, (uint32_t)OLNK_SRV_SYNC_WAIT_AA);
        EXPECT_EQ_U32(srv.link.current_baud_idx, (uint32_t)OLNK_BAUD_9600);
    }

    /* 6. Client sync retry spaces probes by sync_timeout_ms on OLNK_ERR_PROTOCOL */
    {
        static olnk_client_t cli;
        proto_err_hal_t hal;
        olnk_transport_t ctr;
        memset(&hal, 0, sizeof(hal));
        memset(&ctr, 0, sizeof(ctr));
        hal.reply_byte = 0xFEU;
        ctr.read = proto_err_read;
        ctr.write = dummy_null_write;
        ctr.set_baud = dummy_set_baud;
        ctr.user_data = &hal;
        EXPECT_EQ_U32(olnk_client_init(&cli, ctr), OLNK_OK);
        EXPECT_EQ_U32(olnk_client_connect(&cli, 2U), OLNK_ERR_PROTOCOL);
        EXPECT_EQ_U32(hal.max_quiet_seen_ms, (uint32_t)OLNK_TIMEOUT_SYNC_MS);
    }
}

/* =========================================================================
 * /RCOPY FXB Codec & Full Phase 1 -> 2 -> 3 Loopback Tests
 * ========================================================================= */

static void test_fxb_codec_and_fixture_parity(void) {
    /* Exact 183-byte payload from tests/fixtures/21_fxb_open_intersvr.json */
    static const uint8_t k_fixture_payload[OLNK_FXB_HEADER_SIZE] = {
        0x01U,
        0x52U, 0x65U, 0x63U, 0x65U, 0x69U, 0x76U, 0x69U, 0x6EU, 0x67U, 0x20U,
        0x49U, 0x4EU, 0x54U, 0x45U, 0x52U, 0x53U, 0x56U, 0x52U, 0x2EU, 0x45U,
        0x58U, 0x45U, 0x20U, 0x28U, 0x33U, 0x37U, 0x34U, 0x32U, 0x36U, 0x29U,
        0x20U, 0x20U, 0x20U, 0x30U, 0x25U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x45U, 0x72U, 0x72U, 0x6FU, 0x72U, 0x20U, 0x63U, 0x72U, 0x65U, 0x61U,
        0x74U, 0x69U, 0x6EU, 0x67U, 0x20U, 0x66U, 0x69U, 0x6CU, 0x65U, 0x20U,
        0x49U, 0x4EU, 0x54U, 0x45U, 0x52U, 0x53U, 0x56U, 0x52U, 0x2EU, 0x45U,
        0x58U, 0x45U, 0x2EU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x20U, 0xCBU, 0xA9U, 0x7AU, 0x5DU, 0x32U, 0x92U, 0x00U, 0x00U,
        0x49U, 0x4EU, 0x54U, 0x45U, 0x52U, 0x53U, 0x56U, 0x52U, 0x2EU, 0x45U,
        0x58U, 0x45U, 0x00U
    };
    olnk_fxb_header_t dec;
    olnk_fxb_header_t enc_hdr;
    uint8_t enc[OLNK_FXB_WRITE_DATA_HDR_SIZE + 16U];
    size_t enc_len = 0U;
    uint8_t len_and_payload[1U + OLNK_FXB_HEADER_SIZE];
    uint8_t chunk_sample[5] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U };

    EXPECT_EQ_U32(olnk_fxb_decode_header(k_fixture_payload, sizeof(k_fixture_payload), &dec), OLNK_OK);
    EXPECT_EQ_U32(dec.op, (uint32_t)OLNK_FXB_OP_OPEN_FILE);
    EXPECT_EQ_U32(dec.attr, 0x20U);
    EXPECT_EQ_U32(dec.dos_time, 43467U);
    EXPECT_EQ_U32(dec.dos_date, 23930U);
    EXPECT_EQ_U32(dec.file_size, 37426UL);
    EXPECT_TRUE(strcmp(dec.filename, "INTERSVR.EXE") == 0);
    EXPECT_TRUE(strcmp(dec.progress_msg, "Receiving INTERSVR.EXE (37426)   0%") == 0);
    EXPECT_TRUE(strcmp(dec.error_msg, "Error creating file INTERSVR.EXE.") == 0);

    /* Re-encode via olnk_fxb_init_header and verify exact byte-for-byte parity */
    EXPECT_EQ_U32(olnk_fxb_init_header(&enc_hdr, (uint8_t)OLNK_FXB_OP_OPEN_FILE,
                                        "intersvr.exe", 0x20U, 43467U, 23930U, 37426UL, 0U),
                  OLNK_OK);
    EXPECT_EQ_U32(olnk_fxb_encode_header(&enc_hdr, enc, sizeof(enc), &enc_len), OLNK_OK);
    EXPECT_EQ_U32((uint32_t)enc_len, (uint32_t)OLNK_FXB_HEADER_SIZE);
    EXPECT_TRUE(memcmp(enc, k_fixture_payload, OLNK_FXB_HEADER_SIZE) == 0);

    len_and_payload[0] = (uint8_t)OLNK_FXB_HEADER_SIZE;
    memcpy(&len_and_payload[1], enc, OLNK_FXB_HEADER_SIZE);
    EXPECT_EQ_U32(olnk_crc16_genibus(len_and_payload, sizeof(len_and_payload)), 0x0FA5U);

    /* Encode WRITE_DATA, DONE, PING */
    EXPECT_EQ_U32(olnk_fxb_encode_write_data(&enc_hdr, chunk_sample, 5U, enc, sizeof(enc), &enc_len), OLNK_OK);
    EXPECT_EQ_U32((uint32_t)enc_len, (uint32_t)(OLNK_FXB_WRITE_DATA_HDR_SIZE + 5U));
    EXPECT_EQ_U32(enc[0], (uint32_t)OLNK_FXB_OP_WRITE_DATA);
    EXPECT_EQ_U32(olnk_read_u16_le(&enc[183]), 5U);
    EXPECT_TRUE(memcmp(&enc[185], chunk_sample, 5U) == 0);

    EXPECT_EQ_U32(olnk_fxb_encode_done(enc, sizeof(enc), &enc_len), OLNK_OK);
    EXPECT_EQ_U32((uint32_t)enc_len, 1U);
    EXPECT_EQ_U32(enc[0], (uint32_t)OLNK_FXB_OP_DONE);

    EXPECT_EQ_U32(olnk_fxb_encode_ping(NULL, enc, sizeof(enc), &enc_len), OLNK_OK);
    EXPECT_EQ_U32((uint32_t)enc_len, 2U);
    EXPECT_EQ_U32(enc[0], (uint32_t)OLNK_FXB_OP_PING);
    EXPECT_EQ_U32(enc[1], 0x00U);

    EXPECT_EQ_U32(olnk_fxb_encode_ping("OK", enc, sizeof(enc), &enc_len), OLNK_OK);
    EXPECT_EQ_U32((uint32_t)enc_len, 4U);
    EXPECT_EQ_U32(enc[0], (uint32_t)OLNK_FXB_OP_PING);
    EXPECT_TRUE(strcmp((const char *)&enc[1], "OK") == 0);

    /* Invalid / boundary arguments */
    EXPECT_EQ_U32(olnk_fxb_decode_header(k_fixture_payload, 10U, &dec), OLNK_ERR_INVALID_FRAME);
    EXPECT_EQ_U32(olnk_fxb_encode_header(&enc_hdr, enc, 10U, &enc_len), OLNK_ERR_BUFFER_OVERFLOW);
    EXPECT_EQ_U32(olnk_fxb_encode_write_data(&enc_hdr, chunk_sample, 9000U, enc, sizeof(enc), &enc_len),
                  OLNK_ERR_BUFFER_OVERFLOW);
}

typedef enum {
    SIM_SHELL_IDLE = 0,
    SIM_SHELL_COPY_COM1 = 1,
    SIM_FXB_WAIT_HDR = 2,
    SIM_FXB_WAIT_LEN_SHORT = 3,
    SIM_FXB_WAIT_LEN_LO = 4,
    SIM_FXB_WAIT_LEN_HI = 5,
    SIM_FXB_WAIT_BODY = 6
} sim_rcopy_state_t;

typedef struct {
    char filename[13];
    uint8_t attr;
    uint16_t dos_time;
    uint16_t dos_date;
    uint32_t expected_size;
    uint32_t received_size;
    bool closed;
    uint8_t data[6000];
} sim_rcopy_file_t;

typedef struct {
    lb_ring_t to_host;
    sim_rcopy_state_t state;
    uint32_t host_baud;
    uint32_t baud_history[8];
    size_t baud_history_count;

    /* Phase 1 COMMAND.COM state */
    char cmd_line[128];
    size_t cmd_len;
    uint8_t fxb_com_rx[1024];
    size_t fxb_com_len;
    bool echo_msg_seen;
    bool ctty_con_seen;
    uint32_t shell_overruns; /* bytes typed before the previous echo was read */
    uint32_t damage_uploads; /* drop one byte from this many FXB.COM uploads */
    bool upload_damaged;     /* current upload already lost its byte */
    uint32_t uploads;
    uint32_t readbacks;
    uint32_t deletes;

    /* Phase 2 FXB.COM receiver state */
    uint8_t expected_seq;
    uint8_t cur_hdr;
    bool cur_short;
    bool cur_echo;          /* header requested byte-by-byte echo (0x04) */
    bool reject_burst;      /* behave like a slow PC: burst frames overrun */
    uint32_t burst_rejects;
    uint16_t cur_len;
    uint8_t frame_buf[OLNK_FRAME_BUFFER_SIZE];
    size_t frame_pos;
    size_t frame_target;

    uint32_t ping_count;
    bool done_seen;
    sim_rcopy_file_t files[2];
    size_t file_count;
    int active_file_idx;
} sim_rcopy_target_t;

static void sim_push_str(sim_rcopy_target_t *t, const char *s) {
    lb_ring_push(&t->to_host, (const uint8_t *)s, strlen(s));
}

static void sim_handle_fxb_frame(sim_rcopy_target_t *t) {
    /* frame_buf[0..len_bytes + cur_len + 2 - 1] */
    size_t len_bytes = t->cur_short ? 1U : 2U;
    const uint8_t *payload = &t->frame_buf[len_bytes];
    uint8_t op;

    if (!olnk_crc16_check_residue(t->frame_buf, len_bytes + (size_t)t->cur_len + 2U)) {
        return; /* Silent drain on CRC error */
    }

    /* Send final_ack == hdr and advance seq */
    lb_ring_push(&t->to_host, &t->cur_hdr, 1U);
    t->expected_seq = (uint8_t)((t->expected_seq + 1U) & OLNK_HDR_SEQ_MASK);

    if (t->cur_len == 0U) {
        return;
    }
    op = payload[0];
    if (op == (uint8_t)OLNK_FXB_OP_PING) {
        t->ping_count += 1U;
    } else if (op == (uint8_t)OLNK_FXB_OP_OPEN_FILE) {
        olnk_fxb_header_t hdr;
        if ((olnk_fxb_decode_header(payload, t->cur_len, &hdr) == OLNK_OK) &&
            (t->file_count < 2U)) {
            sim_rcopy_file_t *f = &t->files[t->file_count];
            memset(f, 0, sizeof(*f));
            memcpy(f->filename, hdr.filename, sizeof(f->filename));
            f->attr = hdr.attr;
            f->dos_time = hdr.dos_time;
            f->dos_date = hdr.dos_date;
            f->expected_size = hdr.file_size;
            t->active_file_idx = (int)t->file_count;
            t->file_count += 1U;
        }
    } else if (op == (uint8_t)OLNK_FXB_OP_WRITE_DATA) {
        olnk_fxb_header_t hdr;
        if ((t->cur_len >= OLNK_FXB_WRITE_DATA_HDR_SIZE) &&
            (olnk_fxb_decode_header(payload, t->cur_len, &hdr) == OLNK_OK) &&
            (t->active_file_idx >= 0)) {
            uint16_t chunk_len = olnk_read_u16_le(&payload[OLNK_FXB_HEADER_SIZE]);
            sim_rcopy_file_t *f = &t->files[t->active_file_idx];
            if ((size_t)t->cur_len == (OLNK_FXB_WRITE_DATA_HDR_SIZE + (size_t)chunk_len)) {
                if ((f->received_size + (uint32_t)chunk_len) <= sizeof(f->data)) {
                    memcpy(&f->data[f->received_size],
                           &payload[OLNK_FXB_WRITE_DATA_HDR_SIZE],
                           (size_t)chunk_len);
                    f->received_size += (uint32_t)chunk_len;
                }
            }
        }
    } else if (op == (uint8_t)OLNK_FXB_OP_CLOSE_FILE) {
        if (t->active_file_idx >= 0) {
            t->files[t->active_file_idx].closed = true;
            t->active_file_idx = -1;
        }
    } else if (op == (uint8_t)OLNK_FXB_OP_DONE) {
        t->done_seen = true;
        t->state = SIM_SHELL_IDLE;
        sim_push_str(t, "\r\nC:\\>");
    }
}

static void sim_target_rx_byte(sim_rcopy_target_t *t, uint8_t b) {
    if (t->state == SIM_SHELL_IDLE) {
        if (b == (uint8_t)OLNK_FXB_CTRL_C) {
            t->cmd_len = 0U;
            sim_push_str(t, "^C\r\n\r\nC:\\>");
            return;
        }
        /* Like a real CTTY COM1 console (BIOS, no receive buffer): a byte
         * arriving while DOS still has output pending is lost. */
        if (t->to_host.count > 0U) {
            t->shell_overruns += 1U;
            return;
        }
        lb_ring_push(&t->to_host, &b, 1U); /* COMMAND.COM echo */
        if (b == (uint8_t)'\r') {
            t->cmd_line[t->cmd_len] = '\0';
            if (strcmp(t->cmd_line, "echo Loading bootstrap > CON") == 0) {
                t->echo_msg_seen = true;
                sim_push_str(t, "\r\nC:\\>");
            } else if (strcmp(t->cmd_line, "COPY COM1: FXB.COM") == 0) {
                t->fxb_com_len = 0U;
                t->uploads += 1U;
                t->upload_damaged = false;
                t->state = SIM_SHELL_COPY_COM1;
                sim_push_str(t, "\r\n");
            } else if (strcmp(t->cmd_line, "COPY /B FXB.COM COM1") == 0) {
                t->readbacks += 1U;
                sim_push_str(t, "\r\n");
                lb_ring_push(&t->to_host, t->fxb_com_rx, t->fxb_com_len);
                sim_push_str(t, "        1 file(s) copied\r\n\r\nC:\\>");
            } else if (strcmp(t->cmd_line, "DEL FXB.COM") == 0) {
                t->deletes += 1U;
                t->fxb_com_len = 0U;
                sim_push_str(t, "\r\n\r\nC:\\>");
            } else if (strcmp(t->cmd_line, "fxb") == 0) {
                t->expected_seq = 0U;
                t->state = SIM_FXB_WAIT_HDR;
                sim_push_str(t, "\r\n");
            } else if (strcmp(t->cmd_line, "ctty con") == 0) {
                t->ctty_con_seen = true;
                sim_push_str(t, "\r\n");
            } else {
                sim_push_str(t, "\r\nC:\\>");
            }
            t->cmd_len = 0U;
        } else if (t->cmd_len + 1U < sizeof(t->cmd_line)) {
            t->cmd_line[t->cmd_len++] = (char)b;
        }
        return;
    }

    if (t->state == SIM_SHELL_COPY_COM1) {
        /* Damaged upload model: byte 100 is lost (as on a too-fast stream) */
        if ((t->damage_uploads > 0U) && !t->upload_damaged && (t->fxb_com_len == 100U) &&
            (b != (uint8_t)OLNK_FXB_CTRL_Z)) {
            t->damage_uploads -= 1U;
            t->upload_damaged = true;
            return;
        }
        if (b == (uint8_t)OLNK_FXB_CTRL_Z) {
            t->state = SIM_SHELL_IDLE;
            sim_push_str(t, "        1 file(s) copied\r\nC:\\>");
        } else if (t->fxb_com_len < sizeof(t->fxb_com_rx)) {
            t->fxb_com_rx[t->fxb_com_len++] = b;
        }
        return;
    }

    if (t->state == SIM_FXB_WAIT_HDR) {
        if ((b & OLNK_HDR_SEQ_MASK) == t->expected_seq) {
            /* ack_hdr = ((~hdr) & 0xFB) | (hdr & 0x04), as FXB.COM does */
            uint8_t ack = (uint8_t)(((uint8_t)(~b) & 0xFBU) | (b & OLNK_HDR_ECHO_REQUEST));
            t->cur_hdr = b;
            t->cur_short = ((b & OLNK_HDR_SHORT_LEN) != 0U);
            t->cur_echo = ((b & OLNK_HDR_ECHO_REQUEST) != 0U);
            t->frame_pos = 0U;
            lb_ring_push(&t->to_host, &ack, 1U);
            t->state = t->cur_short ? SIM_FXB_WAIT_LEN_SHORT : SIM_FXB_WAIT_LEN_LO;
        }
        return;
    }

    /* Echo-paced frames: echo every byte except the last (crc_lo) */
    if (t->cur_echo && (t->state != SIM_FXB_WAIT_HDR) &&
        !((t->state == SIM_FXB_WAIT_BODY) && ((t->frame_pos + 1U) >= t->frame_target))) {
        lb_ring_push(&t->to_host, &b, 1U);
    }

    if (t->state == SIM_FXB_WAIT_LEN_SHORT) {
        t->frame_buf[0] = b;
        t->cur_len = (uint16_t)b;
        t->frame_pos = 1U;
        t->frame_target = 1U + (size_t)t->cur_len + 2U;
        t->state = SIM_FXB_WAIT_BODY;
        return;
    }

    if (t->state == SIM_FXB_WAIT_LEN_LO) {
        t->frame_buf[0] = b;
        t->frame_pos = 1U;
        t->state = SIM_FXB_WAIT_LEN_HI;
        return;
    }

    if (t->state == SIM_FXB_WAIT_LEN_HI) {
        t->frame_buf[1] = b;
        t->cur_len = olnk_read_u16_le(t->frame_buf);
        t->frame_pos = 2U;
        t->frame_target = 2U + (size_t)t->cur_len + 2U;
        t->state = SIM_FXB_WAIT_BODY;
        return;
    }

    if (t->state == SIM_FXB_WAIT_BODY) {
        if (t->frame_pos < sizeof(t->frame_buf)) {
            t->frame_buf[t->frame_pos++] = b;
        }
        if (t->frame_pos >= t->frame_target) {
            t->state = SIM_FXB_WAIT_HDR;
            /* Slow-PC model: a long burst frame overruns the UART and is
             * dropped without a final ACK (FXB.COM's bad_frame path). */
            if (t->reject_burst && !t->cur_echo && (t->cur_len > 16U)) {
                t->burst_rejects += 1U;
                return;
            }
            sim_handle_fxb_frame(t);
        }
    }
}

static int sim_rcopy_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    sim_rcopy_target_t *t = (sim_rcopy_target_t *)ud;
    (void)timeout_ms;
    return (int)lb_ring_pop(&t->to_host, buf, len);
}

static int sim_rcopy_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    sim_rcopy_target_t *t = (sim_rcopy_target_t *)ud;
    size_t i;
    (void)timeout_ms;
    for (i = 0U; i < len; ++i) {
        sim_target_rx_byte(t, buf[i]);
    }
    return (int)len;
}

static bool sim_rcopy_set_baud(uint32_t baudrate, void *ud) {
    sim_rcopy_target_t *t = (sim_rcopy_target_t *)ud;
    t->host_baud = baudrate;
    if (t->baud_history_count < 8U) {
        t->baud_history[t->baud_history_count++] = baudrate;
    }
    return true;
}

static void test_rcopy_loopback_phase1_to_phase3(void) {
    static sim_rcopy_target_t target;
    static olnk_rcopy_sender_t sender;
    static uint8_t fxb_com[784];
    static uint8_t file1_data[5000];
    static uint8_t file2_data[123];
    olnk_transport_t tr;
    size_t i;

    memset(&target, 0, sizeof(target));
    target.active_file_idx = -1;

    for (i = 0U; i < sizeof(fxb_com); ++i) {
        fxb_com[i] = (uint8_t)((i * 37U + 0xA5U) & 0xFFU);
    }
    /* Ensure no accidental 0x1A Ctrl-Z in synthetic FXB.COM payload */
    for (i = 0U; i < sizeof(fxb_com); ++i) {
        if (fxb_com[i] == (uint8_t)OLNK_FXB_CTRL_Z) {
            fxb_com[i] = 0x1BU;
        }
    }
    for (i = 0U; i < sizeof(file1_data); ++i) {
        file1_data[i] = (uint8_t)((i ^ (i >> 5U)) & 0xFFU);
    }
    for (i = 0U; i < sizeof(file2_data); ++i) {
        file2_data[i] = (uint8_t)('A' + (i % 26U));
    }

    tr.read = sim_rcopy_read;
    tr.write = sim_rcopy_write;
    tr.set_baud = sim_rcopy_set_baud;
    tr.user_data = &target;

    EXPECT_EQ_U32(olnk_rcopy_sender_init(&sender, tr), OLNK_OK);

    /* Phase 1: CTTY COM1 + COPY COM1: FXB.COM + fxb */
    EXPECT_EQ_U32(olnk_rcopy_phase1_bootstrap(&sender, fxb_com, sizeof(fxb_com)), OLNK_OK);
    EXPECT_TRUE(target.echo_msg_seen);
    EXPECT_EQ_U32(target.shell_overruns, 0U);
    EXPECT_EQ_U32(target.uploads, 1U);
    EXPECT_EQ_U32(target.readbacks, 1U);
    EXPECT_EQ_U32(target.deletes, 0U);
    EXPECT_EQ_U32((uint32_t)target.fxb_com_len, (uint32_t)sizeof(fxb_com));
    EXPECT_TRUE(memcmp(target.fxb_com_rx, fxb_com, sizeof(fxb_com)) == 0);

    /* Phase 2: 38400 bps Burst Mode FXB transfer */
    EXPECT_EQ_U32(olnk_rcopy_phase2_begin(&sender), OLNK_OK);
    EXPECT_EQ_U32(target.ping_count, 1U);

    EXPECT_EQ_U32(olnk_rcopy_send_file_mem(&sender, "INTERSVR.EXE", 0x20U, 0x1234U, 0x5678U,
                                          file1_data, sizeof(file1_data)), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_send_file_mem(&sender, "README.TXT", 0x01U, 0x4321U, 0x2100U,
                                          file2_data, sizeof(file2_data)), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_phase2_done(&sender), OLNK_OK);
    EXPECT_TRUE(target.done_seen);

    /* Phase 3: 2400 bps console restoration */
    EXPECT_EQ_U32(olnk_rcopy_phase3_restore(&sender), OLNK_OK);
    EXPECT_TRUE(target.ctty_con_seen);
    EXPECT_EQ_U32(target.shell_overruns, 0U);

    /* Verify exact file reconstruction and baud transitions */
    EXPECT_EQ_U32((uint32_t)target.file_count, 2U);
    EXPECT_TRUE(strcmp(target.files[0].filename, "INTERSVR.EXE") == 0);
    EXPECT_EQ_U32(target.files[0].attr, 0x20U);
    EXPECT_EQ_U32(target.files[0].dos_time, 0x1234U);
    EXPECT_EQ_U32(target.files[0].dos_date, 0x5678U);
    EXPECT_EQ_U32(target.files[0].expected_size, (uint32_t)sizeof(file1_data));
    EXPECT_EQ_U32(target.files[0].received_size, (uint32_t)sizeof(file1_data));
    EXPECT_TRUE(target.files[0].closed);
    EXPECT_TRUE(memcmp(target.files[0].data, file1_data, sizeof(file1_data)) == 0);

    EXPECT_TRUE(strcmp(target.files[1].filename, "README.TXT") == 0);
    EXPECT_EQ_U32(target.files[1].attr, 0x01U);
    EXPECT_EQ_U32(target.files[1].dos_time, 0x4321U);
    EXPECT_EQ_U32(target.files[1].dos_date, 0x2100U);
    EXPECT_EQ_U32(target.files[1].expected_size, (uint32_t)sizeof(file2_data));
    EXPECT_EQ_U32(target.files[1].received_size, (uint32_t)sizeof(file2_data));
    EXPECT_TRUE(target.files[1].closed);
    EXPECT_TRUE(memcmp(target.files[1].data, file2_data, sizeof(file2_data)) == 0);

    EXPECT_EQ_U32((uint32_t)target.baud_history_count, 3U);
    EXPECT_EQ_U32(target.baud_history[0], 2400UL);
    EXPECT_EQ_U32(target.baud_history[1], 38400UL);
    EXPECT_EQ_U32(target.baud_history[2], 2400UL);
}

/* Slow DOS PC (e.g. NEC V30 measured on real hardware): 38400 bps burst frames
 * overrun FXB.COM. The sender must fall back to echo pacing and keep going. */
static void test_rcopy_slow_pc_falls_back_to_echo(void) {
    static sim_rcopy_target_t target;
    static olnk_rcopy_sender_t sender;
    static uint8_t fxb_com[300];
    static uint8_t data[3000];
    olnk_transport_t tr;
    size_t i;

    memset(&target, 0, sizeof(target));
    target.active_file_idx = -1;
    target.reject_burst = true;
    for (i = 0U; i < sizeof(fxb_com); ++i) {
        fxb_com[i] = (uint8_t)(((i * 13U) & 0xFFU) == 0x1AU ? 0x1BU : ((i * 13U) & 0xFFU));
    }
    for (i = 0U; i < sizeof(data); ++i) {
        data[i] = (uint8_t)((i * 31U) & 0xFFU);
    }

    tr.read = sim_rcopy_read;
    tr.write = sim_rcopy_write;
    tr.set_baud = sim_rcopy_set_baud;
    tr.user_data = &target;

    EXPECT_EQ_U32(olnk_rcopy_sender_init(&sender, tr), OLNK_OK);
    EXPECT_TRUE(!sender.echo_pacing);
    EXPECT_EQ_U32(olnk_rcopy_phase1_bootstrap(&sender, fxb_com, sizeof(fxb_com)), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_phase2_begin(&sender), OLNK_OK);
    EXPECT_TRUE(!sender.echo_pacing); /* short ping frames pass in burst mode */

    EXPECT_EQ_U32(olnk_rcopy_send_file_mem(&sender, "SLOW.BIN", 0x20U, 0U, 0x21U,
                                          data, sizeof(data)), OLNK_OK);
    EXPECT_TRUE(sender.echo_pacing);
    EXPECT_EQ_U32(target.burst_rejects, 1U); /* only the first burst frame is lost */
    EXPECT_EQ_U32((uint32_t)target.file_count, 1U);
    EXPECT_EQ_U32(target.files[0].received_size, (uint32_t)sizeof(data));
    EXPECT_TRUE(target.files[0].closed);
    EXPECT_TRUE(memcmp(target.files[0].data, data, sizeof(data)) == 0);

    EXPECT_EQ_U32(olnk_rcopy_phase2_done(&sender), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_phase3_restore(&sender), OLNK_OK);
    EXPECT_TRUE(target.ctty_con_seen);
    EXPECT_EQ_U32(target.shell_overruns, 0U);
}

/* A damaged FXB.COM upload is caught by the read-back, deleted and re-sent;
 * after three damaged uploads Phase 1 gives up instead of starting it. */
static void test_rcopy_phase1_verifies_upload(void) {
    static sim_rcopy_target_t target;
    static olnk_rcopy_sender_t sender;
    static uint8_t fxb_com[300];
    olnk_transport_t tr;
    size_t i;

    for (i = 0U; i < sizeof(fxb_com); ++i) {
        fxb_com[i] = (uint8_t)(((i * 13U) & 0xFFU) == 0x1AU ? 0x1BU : ((i * 13U) & 0xFFU));
    }
    tr.read = sim_rcopy_read;
    tr.write = sim_rcopy_write;
    tr.set_baud = sim_rcopy_set_baud;
    tr.user_data = &target;

    memset(&target, 0, sizeof(target));
    target.active_file_idx = -1;
    target.damage_uploads = 2U;
    EXPECT_EQ_U32(olnk_rcopy_sender_init(&sender, tr), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_phase1_bootstrap(&sender, fxb_com, sizeof(fxb_com)), OLNK_OK);
    EXPECT_EQ_U32(target.uploads, 3U);
    EXPECT_EQ_U32(target.readbacks, 3U);
    EXPECT_EQ_U32(target.deletes, 2U);
    EXPECT_EQ_U32((uint32_t)target.fxb_com_len, (uint32_t)sizeof(fxb_com));
    EXPECT_TRUE(memcmp(target.fxb_com_rx, fxb_com, sizeof(fxb_com)) == 0);
    EXPECT_EQ_U32(target.state, SIM_FXB_WAIT_HDR); /* intact copy was started */
    EXPECT_EQ_U32(target.shell_overruns, 0U);

    memset(&target, 0, sizeof(target));
    target.active_file_idx = -1;
    target.damage_uploads = 3U;
    EXPECT_EQ_U32(olnk_rcopy_sender_init(&sender, tr), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_phase1_bootstrap(&sender, fxb_com, sizeof(fxb_com)),
                  OLNK_ERR_CHECKSUM_MISMATCH);
    EXPECT_EQ_U32(target.uploads, 3U);
    EXPECT_EQ_U32(target.deletes, 3U);
    EXPECT_EQ_U32(target.state, SIM_SHELL_IDLE); /* damaged copy never started */
}

/* =========================================================================
 * Test 10: LPT / BIOS Printer Redirection (0x0A..0x15, 0x19..0x1B)
 * ========================================================================= */

typedef struct {
    bool present[OLNK_MAX_LPTS];
    uint8_t buf[OLNK_MAX_LPTS][128];
    uint16_t len[OLNK_MAX_LPTS];
    uint32_t open_count[OLNK_MAX_LPTS];
    uint32_t close_count[OLNK_MAX_LPTS];
    uint32_t flush_count[OLNK_MAX_LPTS];
    uint32_t status_count[OLNK_MAX_LPTS];
    uint32_t bios_init_count[OLNK_MAX_LPTS];
} mock_printer_t;

static bool mock_prn_is_present(uint8_t lpt_index, void *ud) {
    const mock_printer_t *mp = (const mock_printer_t *)ud;
    return (mp != NULL) && (lpt_index < OLNK_MAX_LPTS) && mp->present[lpt_index];
}

static uint16_t mock_prn_write(
    uint8_t lpt_index,
    const uint8_t *data,
    uint16_t len,
    uint16_t *out_written,
    void *ud
) {
    mock_printer_t *mp = (mock_printer_t *)ud;
    uint16_t space;
    uint16_t take;
    if ((mp == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !mp->present[lpt_index]) {
        *out_written = 0U;
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    space = (uint16_t)(sizeof(mp->buf[lpt_index]) - mp->len[lpt_index]);
    take = (len < space) ? len : space;
    if (take > 0U) {
        memcpy(&mp->buf[lpt_index][mp->len[lpt_index]], data, (size_t)take);
        mp->len[lpt_index] = (uint16_t)(mp->len[lpt_index] + take);
    }
    *out_written = take;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t mock_prn_get_status(uint8_t lpt_index, uint8_t *out_bios_status, void *ud) {
    mock_printer_t *mp = (mock_printer_t *)ud;
    if ((mp == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !mp->present[lpt_index]) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    mp->status_count[lpt_index] += 1U;
    if (out_bios_status != NULL) {
        *out_bios_status = 0x90U;
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t mock_prn_open(uint8_t lpt_index, void *ud) {
    mock_printer_t *mp = (mock_printer_t *)ud;
    if ((mp == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !mp->present[lpt_index]) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    mp->open_count[lpt_index] += 1U;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t mock_prn_close(uint8_t lpt_index, void *ud) {
    mock_printer_t *mp = (mock_printer_t *)ud;
    if ((mp == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !mp->present[lpt_index]) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    mp->close_count[lpt_index] += 1U;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t mock_prn_flush(uint8_t lpt_index, void *ud) {
    mock_printer_t *mp = (mock_printer_t *)ud;
    if ((mp == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !mp->present[lpt_index]) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    mp->flush_count[lpt_index] += 1U;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t mock_prn_bios_init(uint8_t lpt_index, uint8_t *out_bios_status, void *ud) {
    mock_printer_t *mp = (mock_printer_t *)ud;
    if ((mp == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !mp->present[lpt_index]) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    mp->bios_init_count[lpt_index] += 1U;
    if (out_bios_status != NULL) {
        *out_bios_status = 0x90U;
    }
    return OLNK_DOS_STATUS_DONE;
}

static void test_lpt_printer_redirection(void) {
    static lb_bus_t bus;
    static olnk_ctx_t cli;
    static olnk_server_t srv;
    static olnk_mem_drive_t drv;
    static uint8_t disk_buf[OLNK_SECTOR_SIZE * 16U];
    static mock_printer_t mp;
    olnk_printer_t prn;
    uint8_t msg[256];
    size_t msg_len = 0U;
    uint16_t rx_len = 0U;
    bool more = false;

    memset(disk_buf, 0, sizeof(disk_buf));
    olnk_fat_build_synthetic_vbr(disk_buf, 16UL, 0xF0U, "LPT_TEST", 0x12345678UL);
    olnk_mem_drive_init(&drv, disk_buf, 16UL);
    lb_setup(&bus, &srv, &cli, olnk_mem_drive_ops(&drv));
    EXPECT_EQ_U32(olnk_link_connect_client(&cli), OLNK_OK);

    /* 1. Unconfigured printer preserves OLNK_MAP_NONE and returns UNKNOWN_UNIT / 0x29 */
    {
        olnk_map_config_req_t mreq;
        olnk_map_config_resp_t mresp;
        uint8_t bios_req[2] = { (uint8_t)OLNK_OP_BIOS_PRN_STATUS, 0U };

        memset(&mreq, 0, sizeof(mreq));
        mreq.opcode = OLNK_OP_MAP_CONFIG;
        mreq.client_proto_ver = OLNK_MAP_PROTO_VER;
        mreq.client_dos_minor = 22U;
        mreq.client_dos_major = 6U;
        mreq.max_client_drives = 1U;
        mreq.lpt_map_req[0] = 0U;
        mreq.lpt_map_req[1] = OLNK_MAP_AUTO;
        mreq.lpt_map_req[2] = OLNK_MAP_NONE;
        mreq.drive_map_req[0] = OLNK_MAP_AUTO;

        (void)olnk_encode_map_config_req(&mreq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_map_config_resp(msg, rx_len, &mresp), OLNK_OK);
        EXPECT_EQ_U32(mresp.lpt_map_resp[0], OLNK_MAP_NONE);
        EXPECT_EQ_U32(mresp.lpt_map_resp[1], OLNK_MAP_NONE);
        EXPECT_EQ_U32(mresp.lpt_map_resp[2], OLNK_MAP_NONE);

        EXPECT_EQ_U32(olnk_link_send_frame(&cli, bios_req, 2U, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, 1U);
        EXPECT_EQ_U32(msg[0], 0x29U);
    }

    /* 2. Configure LPT1 (idx 0) and LPT3 (idx 2); leave LPT2 (idx 1) absent */
    memset(&mp, 0, sizeof(mp));
    mp.present[0] = true;
    mp.present[2] = true;
    memset(&prn, 0, sizeof(prn));
    prn.is_present = mock_prn_is_present;
    prn.write = mock_prn_write;
    prn.get_status = mock_prn_get_status;
    prn.open = mock_prn_open;
    prn.close = mock_prn_close;
    prn.flush = mock_prn_flush;
    prn.bios_init = mock_prn_bios_init;
    prn.user_data = &mp;
    olnk_server_set_printer(&srv, prn);

    /* 3. Verify MAP_CONFIG maps explicit & AUTO LPT ports */
    {
        olnk_map_config_req_t mreq;
        olnk_map_config_resp_t mresp;
        memset(&mreq, 0, sizeof(mreq));
        mreq.opcode = OLNK_OP_MAP_CONFIG;
        mreq.client_proto_ver = OLNK_MAP_PROTO_VER;
        mreq.client_dos_minor = 22U;
        mreq.client_dos_major = 6U;
        mreq.max_client_drives = 1U;
        mreq.lpt_map_req[0] = 0U;
        mreq.lpt_map_req[1] = 1U;
        mreq.lpt_map_req[2] = OLNK_MAP_AUTO;
        mreq.drive_map_req[0] = OLNK_MAP_AUTO;

        (void)olnk_encode_map_config_req(&mreq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_map_config_resp(msg, rx_len, &mresp), OLNK_OK);
        EXPECT_EQ_U32(mresp.lpt_map_resp[0], 0U);
        EXPECT_EQ_U32(mresp.lpt_map_resp[1], OLNK_MAP_NONE);
        EXPECT_EQ_U32(mresp.lpt_map_resp[2], 2U);
    }

    /* 4. Open / Status / Flush / Close */
    {
        static const uint8_t ctrl_ops[4] = {
            (uint8_t)OLNK_OP_LPT_DEVICE_OPEN,
            (uint8_t)OLNK_OP_LPT_OUTPUT_STATUS,
            (uint8_t)OLNK_OP_LPT_OUTPUT_FLUSH,
            (uint8_t)OLNK_OP_LPT_DEVICE_CLOSE
        };
        size_t k;
        for (k = 0U; k < 4U; ++k) {
            olnk_unit_ctrl_req_t creq;
            uint16_t st = 0U;
            creq.opcode = ctrl_ops[k];
            creq.unit = 0U;
            (void)olnk_encode_unit_ctrl_req(&creq, msg, sizeof(msg), &msg_len);
            EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
            EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
            EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
            EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
            EXPECT_EQ_U32(olnk_decode_status_only_resp(msg, rx_len, &st), OLNK_OK);
            EXPECT_EQ_U32(st, OLNK_DOS_STATUS_DONE);
        }
        EXPECT_EQ_U32(mp.open_count[0], 1U);
        EXPECT_EQ_U32(mp.status_count[0], 1U);
        EXPECT_EQ_U32(mp.flush_count[0], 1U);
        EXPECT_EQ_U32(mp.close_count[0], 1U);
    }

    /* 5. Single-byte inline writes across 0x0A, 0x0B, 0x14, 0x15 */
    {
        static const uint8_t wr_ops[4] = {
            (uint8_t)OLNK_OP_LPT_WRITE,
            (uint8_t)OLNK_OP_LPT_WRITE_VERIFY,
            (uint8_t)OLNK_OP_LPT_AUX_WRITE,
            (uint8_t)OLNK_OP_LPT_OUTPUT_BUSY
        };
        size_t k;
        for (k = 0U; k < 4U; ++k) {
            olnk_lpt_write_req_t wreq;
            olnk_lpt_write_resp_t wresp;
            wreq.opcode = wr_ops[k];
            wreq.lpt_index = 0U;
            wreq.byte_count = 1U;
            wreq.inline_byte = (uint8_t)('A' + k);
            (void)olnk_encode_lpt_write_req(&wreq, msg, sizeof(msg), &msg_len);
            EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
            EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
            EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
            EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
            EXPECT_EQ_U32(olnk_decode_lpt_write_resp(msg, rx_len, &wresp), OLNK_OK);
            EXPECT_EQ_U32(wresp.status, OLNK_DOS_STATUS_DONE);
            EXPECT_EQ_U32(wresp.bytes_written, 1U);
        }
        EXPECT_EQ_U32(mp.len[0], 4U);
        EXPECT_TRUE(memcmp(mp.buf[0], "ABCD", 4U) == 0);
    }

    /* 6. Multi-byte fragmented LPT write to LPT3 (index 2) */
    {
        olnk_lpt_write_req_t wreq;
        olnk_lpt_write_resp_t wresp;
        wreq.opcode = (uint8_t)OLNK_OP_LPT_WRITE;
        wreq.lpt_index = 2U;
        wreq.byte_count = 11U;
        wreq.inline_byte = 0U;
        (void)olnk_encode_lpt_write_req(&wreq, msg, sizeof(msg), &msg_len);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, msg, (uint16_t)msg_len, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, (const uint8_t *)"Hello ", 6U, true), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_frame(&cli, (const uint8_t *)"World", 5U, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_decode_lpt_write_resp(msg, rx_len, &wresp), OLNK_OK);
        EXPECT_EQ_U32(wresp.status, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(wresp.bytes_written, 11U);
        EXPECT_EQ_U32(mp.len[2], 11U);
        EXPECT_TRUE(memcmp(mp.buf[2], "Hello World", 11U) == 0);
    }

    /* 7. BIOS PRN opcodes (0x19 Write, 0x1A Init, 0x1B Status) */
    {
        uint8_t init_req[2] = { (uint8_t)OLNK_OP_BIOS_PRN_INIT, 0U };
        uint8_t stat_req[2] = { (uint8_t)OLNK_OP_BIOS_PRN_STATUS, 0U };
        uint8_t write_req[3] = { (uint8_t)OLNK_OP_BIOS_PRN_WRITE, 0U, (uint8_t)'!' };
        uint8_t absent_req[2] = { (uint8_t)OLNK_OP_BIOS_PRN_STATUS, 1U };

        EXPECT_EQ_U32(olnk_link_send_frame(&cli, init_req, 2U, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, 1U);
        EXPECT_EQ_U32(msg[0], 0x90U);
        EXPECT_EQ_U32(mp.bios_init_count[0], 1U);

        EXPECT_EQ_U32(olnk_link_send_frame(&cli, stat_req, 2U, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, 1U);
        EXPECT_EQ_U32(msg[0], 0x90U);
        EXPECT_EQ_U32(mp.status_count[0], 2U);

        EXPECT_EQ_U32(olnk_link_send_frame(&cli, write_req, 3U, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, 1U);
        EXPECT_EQ_U32(msg[0], 0x90U);
        EXPECT_EQ_U32(mp.len[0], 5U);
        EXPECT_TRUE(memcmp(mp.buf[0], "ABCD!", 5U) == 0);

        EXPECT_EQ_U32(olnk_link_send_frame(&cli, absent_req, 2U, false), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_send_turnaround(&cli), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_recv_frame(&cli, msg, sizeof(msg), &rx_len, &more, 500U), OLNK_OK);
        EXPECT_EQ_U32(olnk_link_wait_turnaround(&cli, 500U), OLNK_OK);
        EXPECT_EQ_U32(rx_len, 1U);
        EXPECT_EQ_U32(msg[0], 0x29U);
    }
}

typedef struct {
    int attempt;
    int state;
    uint8_t hdr;
    uint8_t ack[4];
    size_t ack_len;
    uint8_t wire[OLNK_FXB_FRAME_BUF_SIZE];
    size_t wire_len;
} retry_fake_t;

static int retry_fake_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    retry_fake_t *f = (retry_fake_t *)ud;
    (void)timeout_ms;
    if ((f->ack_len == 0U) || (len == 0U)) {
        return 0;
    }
    buf[0] = f->ack[0];
    f->ack[0] = f->ack[1];
    f->ack[1] = f->ack[2];
    f->ack_len--;
    return 1;
}

static int retry_fake_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    retry_fake_t *f = (retry_fake_t *)ud;
    (void)timeout_ms;
    if (f->state == 0) {
        f->attempt++;
        f->hdr = buf[0];
        /* attempt 1: wrong header ACK; attempt 2: valid burst-mode ACK */
        f->ack[0] = (f->attempt == 1) ? f->hdr : (uint8_t)(~f->hdr & 0xFBU);
        f->ack_len = 1U;
        f->state = (f->attempt == 1) ? 0 : 1;
    } else {
        memcpy(f->wire, buf, len);
        f->wire_len = len;
        f->ack[0] = f->hdr;
        f->ack_len = 1U;
        f->state = 2;
    }
    return (int)len;
}

static void rcopy_retry_check(uint16_t chunk) {
    static retry_fake_t fake;
    static olnk_rcopy_sender_t sender;
    static uint8_t data[1024];
    uint8_t expect[OLNK_FXB_HEADER_SIZE + 1024U];
    size_t expect_len = 0U;
    size_t len_bytes;
    olnk_transport_t tr;
    olnk_fxb_header_t hdr;
    size_t i;

    memset(&fake, 0, sizeof(fake));
    for (i = 0U; i < sizeof(data); ++i) {
        data[i] = (uint8_t)(i * 7U + 3U);
    }
    tr.read = retry_fake_read;
    tr.write = retry_fake_write;
    tr.set_baud = NULL;
    tr.user_data = &fake;
    EXPECT_EQ_U32(olnk_rcopy_sender_init(&sender, tr), OLNK_OK);
    sender.frame_timeout_ms = 1UL;
    EXPECT_EQ_U32(olnk_fxb_init_header(&hdr, (uint8_t)OLNK_FXB_OP_WRITE_DATA, "T.BIN",
                                        0x20U, 1U, 1U, 5000UL, 0U), OLNK_OK);
    EXPECT_EQ_U32(olnk_rcopy_send_file_chunk(&sender, &hdr, data, chunk, 0UL), OLNK_OK);
    EXPECT_EQ_U32((uint32_t)fake.attempt, 2U);
    EXPECT_EQ_U32(olnk_fxb_encode_write_data(&hdr, data, chunk, expect, sizeof(expect), &expect_len), OLNK_OK);

    len_bytes = (expect_len <= 255U) ? 1U : 2U;
    EXPECT_EQ_U32((uint32_t)fake.wire_len, (uint32_t)(len_bytes + expect_len + 2U));
    EXPECT_TRUE(memcmp(&fake.wire[len_bytes], expect, expect_len) == 0);
    EXPECT_EQ_U32(olnk_crc16_genibus(fake.wire, fake.wire_len - 2U),
                  (uint32_t)(((uint32_t)fake.wire[fake.wire_len - 2U] << 8) | fake.wire[fake.wire_len - 1U]));
}

static void test_rcopy_retry_resends_identical_payload(void) {
    rcopy_retry_check(50U);  /* short frame (payload <= 255) */
    rcopy_retry_check(500U); /* long frame */
}

/* Storage wrapper: fails (READ_FAULT) from the Nth read_sectors call onward. */
typedef struct {
    olnk_mem_drive_t drv; /* must stay first: other mem-drive ops get user_data == ctx */
    olnk_storage_ops_t inner;
    uint16_t calls;
    uint16_t fail_from;
} fail_read_ctx_t;

static uint16_t fail_read_sectors(
    uint8_t unit, uint32_t lba, uint16_t count, uint8_t *buf, uint16_t *xfer, void *ud
) {
    fail_read_ctx_t *c = (fail_read_ctx_t *)ud;
    c->calls++;
    if (c->calls >= c->fail_from) {
        if (xfer != NULL) {
            *xfer = 0U;
        }
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_READ_FAULT);
    }
    return c->inner.read_sectors(unit, lba, count, buf, xfer, c->inner.user_data);
}

static void test_read_failure_after_first_chunk_is_not_success(void) {
    static olnk_server_t srv;
    static olnk_client_t cli;
    static lb_bus_t bus;
    static uint8_t disk[OLNK_SECTOR_SIZE * 48U];
    static uint8_t rx_buf[OLNK_SECTOR_SIZE * 32U];
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_storage_ops_t ops;
    fail_read_ctx_t fctx;
    olnk_sector_io_resp_t ior;
    olnk_status_t st;
    size_t i;

    memset(disk, 0, sizeof(disk));
    olnk_fat_build_synthetic_vbr(disk, 48UL, 0xF8U, "FAILREAD", 0x11112222UL);
    for (i = OLNK_SECTOR_SIZE; i < sizeof(disk); ++i) {
        disk[i] = 0xA5U;
    }
    memset(&fctx, 0, sizeof(fctx));
    olnk_mem_drive_init(&fctx.drv, disk, 48UL);
    fctx.inner = olnk_mem_drive_ops(&fctx.drv);
    fctx.fail_from = 2U;
    ops = fctx.inner;
    ops.read_sectors = fail_read_sectors;
    ops.user_data = &fctx;

    memset(&bus, 0, sizeof(bus));
    bus.srv = &srv;
    bus.cli_baud = 9600UL;
    bus.srv_baud = 9600UL;
    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = lb_srv_write;
    srv_tr.set_baud = lb_srv_set_baud;
    srv_tr.user_data = &bus;
    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = lb_cli_read;
    cli_tr.write = lb_cli_write;
    cli_tr.set_baud = lb_cli_set_baud;
    cli_tr.user_data = &bus;
    EXPECT_EQ_U32(olnk_server_init(&srv, srv_tr, ops), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_init(&cli, cli_tr), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_connect(&cli, 3U), OLNK_OK);

    memset(rx_buf, 0, sizeof(rx_buf));
    memset(&ior, 0, sizeof(ior));
    st = olnk_client_read_sectors(&cli, 0U, 0xF8U, 8UL, 32U, 512U, rx_buf, (uint32_t)sizeof(rx_buf), &ior);
    EXPECT_TRUE(st != OLNK_OK);
    EXPECT_TRUE(fctx.calls >= 2U);
    EXPECT_EQ_U32(srv.read_sectors_remaining, 0U);
    EXPECT_TRUE(!srv.read_prefetched_valid);
    EXPECT_EQ_U32(srv.srv_state, OLNK_SRV_SYNC_WAIT_AA);
    EXPECT_EQ_U32(srv.resp_phase, OLNK_RESP_NONE);

    /* Server recovers: client can reconnect and read once storage is healthy */
    fctx.fail_from = 0xFFFFU;
    olnk_client_disconnect(&cli);
    EXPECT_EQ_U32(olnk_client_connect(&cli, 3U), OLNK_OK);
    st = olnk_client_read_sectors(&cli, 0U, 0xF8U, 8UL, 32U, 512U, rx_buf, (uint32_t)sizeof(rx_buf), &ior);
    EXPECT_EQ_U32(st, OLNK_OK);
    EXPECT_EQ_U32(ior.sectors_transferred, 32U);
}

typedef struct {
    uint16_t bps;
    uint16_t short_by; /* report this many fewer sectors than written, without error */
    uint16_t calls;
    uint32_t first_lba;
    uint32_t total_sectors_seen;
    uint8_t data[8192U * 3U];
    uint32_t data_len;
} bigsec_ctx_t;

static uint8_t bigsec_drive_count(void *ud) {
    (void)ud;
    return 1U;
}

static uint16_t bigsec_get_drive_info(uint8_t unit, olnk_drive_info_t *info, void *ud) {
    bigsec_ctx_t *c = (bigsec_ctx_t *)ud;
    (void)unit;
    memset(info, 0, sizeof(*info));
    info->present = true;
    info->ready = true;
    info->total_sectors = 64UL;
    info->bpb.bytes_per_sector = c->bps;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t bigsec_write_sectors(
    uint8_t unit, uint32_t lba, uint16_t count, const uint8_t *buf, uint16_t *xfer, bool verify, void *ud
) {
    bigsec_ctx_t *c = (bigsec_ctx_t *)ud;
    size_t n = (size_t)count * c->bps;
    (void)unit;
    (void)verify;
    if (c->calls == 0U) {
        c->first_lba = lba;
    }
    c->calls++;
    if (c->data_len + n <= sizeof(c->data)) {
        memcpy(&c->data[c->data_len], buf, n);
    }
    c->data_len += (uint32_t)n;
    c->total_sectors_seen += count;
    *xfer = (uint16_t)(count - ((c->short_by < count) ? c->short_by : 0U));
    return OLNK_DOS_STATUS_DONE;
}

static void bigsec_run(uint16_t bps, uint16_t short_by, uint16_t nsec) {
    static olnk_server_t srv;
    static olnk_client_t cli;
    static lb_bus_t bus;
    static bigsec_ctx_t ctx;
    static uint8_t tx[8192U * 3U];
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_storage_ops_t ops;
    olnk_sector_io_resp_t ior;
    olnk_status_t st;
    size_t i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.bps = bps;
    ctx.short_by = short_by;
    memset(&ops, 0, sizeof(ops));
    ops.drive_count = bigsec_drive_count;
    ops.get_drive_info = bigsec_get_drive_info;
    ops.write_sectors = bigsec_write_sectors;
    ops.user_data = &ctx;
    for (i = 0U; i < sizeof(tx); ++i) {
        tx[i] = (uint8_t)((i * 7U + 1U) & 0xFFU);
    }

    memset(&bus, 0, sizeof(bus));
    bus.srv = &srv;
    bus.cli_baud = 9600UL;
    bus.srv_baud = 9600UL;
    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = lb_srv_write;
    srv_tr.set_baud = lb_srv_set_baud;
    srv_tr.user_data = &bus;
    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = lb_cli_read;
    cli_tr.write = lb_cli_write;
    cli_tr.set_baud = lb_cli_set_baud;
    cli_tr.user_data = &bus;
    EXPECT_EQ_U32(olnk_server_init(&srv, srv_tr, ops), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_init(&cli, cli_tr), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_connect(&cli, 3U), OLNK_OK);

    memset(&ior, 0, sizeof(ior));
    st = olnk_client_write_sectors(&cli, 0U, 0xF8U, 5UL, nsec, bps, tx, false, &ior);
    if (short_by == 0U) {
        EXPECT_EQ_U32(st, OLNK_OK);
        EXPECT_EQ_U32(ior.status, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(ior.sectors_transferred, nsec);
        EXPECT_EQ_U32(ctx.first_lba, 5UL);
        EXPECT_EQ_U32(ctx.data_len, (uint32_t)nsec * bps);
        EXPECT_TRUE(memcmp(ctx.data, tx, (size_t)nsec * bps) == 0);
    } else {
        /* Never DONE when fewer sectors than requested were written */
        EXPECT_TRUE((st != OLNK_OK) || ((ior.status & OLNK_DOS_STATUS_ERROR) != 0U));
        EXPECT_TRUE(ior.status != OLNK_DOS_STATUS_DONE);
    }
}

static void test_write_with_large_sector_size(void) {
    bigsec_run(1024U, 0U, 4U);
    bigsec_run(1024U, 0U, 20U); /* multi-fragment */
    bigsec_run(2048U, 0U, 3U);
    bigsec_run(2048U, 0U, 10U); /* multi-fragment */
    bigsec_run(4096U, 0U, 6U);
    bigsec_run(512U, 1U, 4U); /* storage reports fewer sectors than requested */
    bigsec_run(1024U, 1U, 4U);
}

/* Raw WRITE: announce `announced` sectors, send a 512-byte first fragment if `first` is set,
 * then one final fragment of `data_len` bytes. */
static void overrun_run(uint16_t announced, bool first, uint16_t data_len) {
    static olnk_server_t srv;
    static olnk_client_t cli;
    static lb_bus_t bus;
    static bigsec_ctx_t ctx;
    static uint8_t data[8192U * 3U];
    uint8_t hdr[OLNK_LEN_SECTOR_IO_REQ];
    uint8_t resp_buf[64];
    uint16_t resp_len = 0U;
    bool more = false;
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_storage_ops_t ops;
    olnk_sector_io_resp_t ior;

    memset(&ctx, 0, sizeof(ctx));
    ctx.bps = 512U;
    memset(&ops, 0, sizeof(ops));
    ops.drive_count = bigsec_drive_count;
    ops.get_drive_info = bigsec_get_drive_info;
    ops.write_sectors = bigsec_write_sectors;
    ops.user_data = &ctx;
    memset(data, 0x5A, sizeof(data));

    memset(&bus, 0, sizeof(bus));
    bus.srv = &srv;
    bus.cli_baud = 9600UL;
    bus.srv_baud = 9600UL;
    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = lb_srv_write;
    srv_tr.set_baud = lb_srv_set_baud;
    srv_tr.user_data = &bus;
    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = lb_cli_read;
    cli_tr.write = lb_cli_write;
    cli_tr.set_baud = lb_cli_set_baud;
    cli_tr.user_data = &bus;
    EXPECT_EQ_U32(olnk_server_init(&srv, srv_tr, ops), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_init(&cli, cli_tr), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_connect(&cli, 3U), OLNK_OK);

    hdr[0] = (uint8_t)OLNK_OP_WRITE_SECTORS;
    hdr[1] = 0U;
    hdr[2] = 0xF8U;
    olnk_write_u16_le(&hdr[3], announced);
    olnk_write_u16_le(&hdr[5], 10U);
    olnk_write_u32_le(&hdr[7], 10UL);
    EXPECT_EQ_U32(olnk_link_send_frame(&cli.link, hdr, OLNK_LEN_SECTOR_IO_REQ, false), OLNK_OK);
    if (first) {
        EXPECT_EQ_U32(olnk_link_send_frame(&cli.link, data, 512U, true), OLNK_OK);
    }
    EXPECT_EQ_U32(olnk_link_send_frame(&cli.link, data, data_len, false), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_send_turnaround(&cli.link), OLNK_OK);
    EXPECT_EQ_U32(olnk_link_recv_frame(&cli.link, resp_buf, sizeof(resp_buf), &resp_len, &more, 1000UL), OLNK_OK);
    EXPECT_EQ_U32(olnk_decode_sector_io_resp(resp_buf, resp_len, &ior), OLNK_OK);

    EXPECT_EQ_U32(ctx.total_sectors_seen, announced);
    EXPECT_EQ_U32(ctx.first_lba, 10UL);
    EXPECT_EQ_U32(ior.status, OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT));
    EXPECT_TRUE(ior.sectors_transferred <= announced);
}

static void test_write_data_beyond_announced_count(void) {
    overrun_run(1U, false, 8192U); /* one oversized frame */
    overrun_run(2U, true, 8192U);  /* oversized frame after an earlier fragment */
    overrun_run(3U, false, 8192U);
}

/* Backend that reports fewer sectors than requested on the first chunk without an error. */
static uint16_t short_first_read_sectors(
    uint8_t unit, uint32_t lba, uint16_t count, uint8_t *buf, uint16_t *xfer, void *ud
) {
    (void)unit;
    (void)lba;
    (void)ud;
    memset(buf, 0xEE, (size_t)count * 512U);
    *xfer = (uint16_t)(count - 1U);
    return OLNK_DOS_STATUS_DONE;
}

static void test_short_first_read_chunk_is_error(void) {
    static olnk_server_t srv;
    static olnk_client_t cli;
    static lb_bus_t bus;
    static bigsec_ctx_t ctx;
    static uint8_t rx[8192U];
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_storage_ops_t ops;
    olnk_sector_io_resp_t ior;
    olnk_status_t st;

    memset(&ctx, 0, sizeof(ctx));
    ctx.bps = 512U;
    memset(&ops, 0, sizeof(ops));
    ops.drive_count = bigsec_drive_count;
    ops.get_drive_info = bigsec_get_drive_info;
    ops.read_sectors = short_first_read_sectors;
    ops.user_data = &ctx;
    memset(&bus, 0, sizeof(bus));
    bus.srv = &srv;
    bus.cli_baud = 9600UL;
    bus.srv_baud = 9600UL;
    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = lb_srv_write;
    srv_tr.set_baud = lb_srv_set_baud;
    srv_tr.user_data = &bus;
    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = lb_cli_read;
    cli_tr.write = lb_cli_write;
    cli_tr.set_baud = lb_cli_set_baud;
    cli_tr.user_data = &bus;
    EXPECT_EQ_U32(olnk_server_init(&srv, srv_tr, ops), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_init(&cli, cli_tr), OLNK_OK);
    EXPECT_EQ_U32(olnk_client_connect(&cli, 3U), OLNK_OK);

    memset(&ior, 0, sizeof(ior));
    st = olnk_client_read_sectors(&cli, 0U, 0xF8U, 0UL, 4U, 512U, rx, (uint32_t)sizeof(rx), &ior);
    EXPECT_TRUE((st != OLNK_OK) || ((ior.status & OLNK_DOS_STATUS_ERROR) != 0U));
    EXPECT_TRUE(ior.status != OLNK_DOS_STATUS_DONE);
}

int main(void) {
    test_crc16_genibus_and_residue();
    test_protocol_tokens_and_wire_framing();
    test_streaming_parser_and_faults();
    test_sync_and_baud_negotiation_and_fallback();
    test_echo_vs_burst_and_error_recovery();
    test_end_to_end_rpc_and_session_resumption();
    test_storage_helpers();
    test_high_level_client_rpc_engine();
    test_serial_burst_wire_timeout_and_resync_recovery();
    test_fxb_codec_and_fixture_parity();
    test_rcopy_loopback_phase1_to_phase3();
    test_rcopy_slow_pc_falls_back_to_echo();
    test_rcopy_retry_resends_identical_payload();
    test_rcopy_phase1_verifies_upload();
    test_lpt_printer_redirection();
    test_read_failure_after_first_chunk_is_not_success();
    test_write_with_large_sector_size();
    test_write_data_beyond_announced_count();
    test_short_first_read_chunk_is_error();

    if (g_failures == 0) {
        printf("All libopenlnk C99 MS-DOS 6.22 protocol tests PASSED.\n");
        return 0;
    }
    fprintf(stderr, "%d test assertion(s) FAILED.\n", g_failures);
    return 1;
}
