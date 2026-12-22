/* cleanroom/desktop/main_client.c
 *
 * Clean-room MS-DOS 6.22 INTERLNK-compatible client CLI (openlnk) built on
 * libopenlnk (zero-alloc C99 core).
 *
 * Interoperates directly with original MS-DOS 6.22 INTERSVR.EXE (e.g. in 86Box)
 * as well as clean-room opensvr over POSIX serial ports (--port), 86Box Named
 * Pipes (--pipe), or host-to-host peer pipes (--peer-pipe).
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

#include "openlnk/client.h"
#include "openlnk/server.h"
#include "openlnk/storage.h"
#include "desktop_hal.h"
#include "client_fat.h"
#include "cli_out.h"
#include "cli_progress.h"
#include "cli_xfer.h"
#include "cli_tree.h"
#include "client_help.h"
#include "client_view.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <conio.h>
#else
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Self-Test: Full Client <-> Server In-Memory Loopback via olnk_client_*
 * ========================================================================= */

#define CLI_ST_RING_CAP 20480U

typedef struct {
    uint8_t buf[CLI_ST_RING_CAP];
    size_t head;
    size_t tail;
    size_t count;
} cli_ring_t;

typedef struct {
    cli_ring_t s2c;
    olnk_server_t *srv;
    uint32_t cli_baud;
    uint32_t srv_baud;
} cli_loopback_t;

static void cli_ring_push(cli_ring_t *r, const uint8_t *data, size_t len) {
    size_t i;
    for (i = 0U; i < len; ++i) {
        if (r->count < CLI_ST_RING_CAP) {
            r->buf[r->tail] = data[i];
            r->tail = (r->tail + 1U) % CLI_ST_RING_CAP;
            r->count += 1U;
        }
    }
}

static size_t cli_ring_pop(cli_ring_t *r, uint8_t *out, size_t len) {
    size_t n = 0U;
    while ((n < len) && (r->count > 0U)) {
        out[n++] = r->buf[r->head];
        r->head = (r->head + 1U) % CLI_ST_RING_CAP;
        r->count -= 1U;
    }
    return n;
}

static int cli_st_srv_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    cli_loopback_t *lb = (cli_loopback_t *)ud;
    (void)timeout_ms;
    cli_ring_push(&lb->s2c, buf, len);
    return (int)len;
}

static bool cli_st_srv_set_baud(uint32_t baud, void *ud) {
    cli_loopback_t *lb = (cli_loopback_t *)ud;
    lb->srv_baud = baud;
    return true;
}

static int cli_st_cli_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    cli_loopback_t *lb = (cli_loopback_t *)ud;
    (void)timeout_ms;
    if (lb->cli_baud == lb->srv_baud) {
        olnk_server_feed_bytes(lb->srv, buf, len);
    }
    return (int)len;
}

static int cli_st_cli_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    cli_loopback_t *lb = (cli_loopback_t *)ud;
    size_t n = cli_ring_pop(&lb->s2c, buf, len);
    if ((n == 0U) && (timeout_ms > 0U)) {
        olnk_server_tick(lb->srv, timeout_ms);
        n = cli_ring_pop(&lb->s2c, buf, len);
    }
    return (int)n;
}

static bool cli_st_cli_set_baud(uint32_t baud, void *ud) {
    cli_loopback_t *lb = (cli_loopback_t *)ud;
    lb->cli_baud = baud;
    return true;
}

static int run_self_test(void);

/* Ctrl-C or SIGTERM: stops the running command. g_terminate (SIGTERM only) also ends the shell;
 * Ctrl-C in the shell only aborts the command that is running. */
static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_terminate = 0;

/* Reports Ctrl-C (once) as an error; true if a transfer must stop. */
static bool stop_requested_error(void) {
    if (g_stop_requested) {
        cli_error("interrupted");
        return true;
    }
    return false;
}

/* =========================================================================
 * Desktop Transport (POSIX & Win32) & Remote FAT12/FAT16 Client Commands
 * ========================================================================= */

static void handle_signal(int sig) {
#if defined(_WIN32)
    /* The Microsoft C runtime resets the handler to SIG_DFL before calling it:
     * install it again so a second Ctrl-C does not kill the program. */
    (void)signal(sig, handle_signal);
#endif
    if (sig == SIGTERM) {
        g_terminate = 1;
    }
    g_stop_requested = 1;
}

/* The handler must stay installed after the first signal: in strict ISO C mode signal() can
 * reset it, which would make the second Ctrl-C of a shell session kill the program. */
static void install_signal_handlers(void) {
#if defined(_WIN32)
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
#endif
}

static bool select_default_unit(olnk_client_t *cli, uint8_t *out_unit) {
    size_t i;
    uint8_t first_mapped = 0xFFU;

    if (!cli->has_map) {
        *out_unit = 0U;
        return true;
    }

    for (i = 0U; i < OLNK_MAX_DRIVES; ++i) {
        uint8_t entry = cli->map.drive_map_resp[i];
        if ((entry == OLNK_MAP_AUTO) || (entry == OLNK_MAP_NONE)) {
            continue;
        }
        {
            uint8_t u = (uint8_t)(entry & 0x7FU);
            olnk_build_bpb_resp_t bpb;
            if (first_mapped == 0xFFU) {
                first_mapped = u;
            }
            if ((olnk_client_build_bpb(cli, u, 0xF8U, &bpb) == OLNK_OK) &&
                ((bpb.status & OLNK_DOS_STATUS_ERROR) == 0U) && bpb.has_bpb) {
                *out_unit = u;
                return true;
            }
        }
    }

    if (first_mapped != 0xFFU) {
        *out_unit = first_mapped;
        return true;
    }
    return false;
}

/* =========================================================================
 * High-Level Client Commands (info, ls, get, cat, put, mkdir, rm, dump, write-sector)
 * ========================================================================= */

/* Where the link goes, for the first line of `info` ("/dev/ttyUSB0", "pipe /tmp/x"). Set by main(). */
static char g_link_desc[256] = "the serial port";

/* Seconds the transfer of `bytes` takes at `baud` (10 bits on the wire per byte). */
static double link_seconds(uint64_t bytes, unsigned long baud) {
    return (baud != 0UL) ? ((double)bytes * 10.0 / (double)baud) : 0.0;
}

/* Volume label from the server, without the padding. */
static void drive_label(olnk_client_t *cli, uint8_t unit, char out[16]) {
    olnk_get_drive_info_resp_t ginfo;
    size_t n;

    memset(&ginfo, 0, sizeof(ginfo));
    out[0] = '\0';
    if (olnk_client_get_drive_info(cli, unit, &ginfo) != OLNK_OK) {
        return;
    }
    ginfo.volume_label[sizeof(ginfo.volume_label) - 1U] = '\0';
    (void)snprintf(out, 16U, "%s", ginfo.volume_label);
    n = strlen(out);
    while ((n > 0U) && (out[n - 1U] == ' ')) {
        --n;
    }
    out[n] = '\0'; /* n < 16: strlen of a 16-byte buffer written by snprintf */
}

static int lost_link_error(char letter) {
    cli_error_code(CLI_EXIT_CONNECT, "lost contact with the server while reading drive %c:", letter);
    cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
    return cli_fail();
}

/* force_free: always read the free space; otherwise only when that takes about 2 s or less. */
static int cmd_info(olnk_client_t *cli, bool force_free) {
    view_drive_t drives[OLNK_MAX_DRIVES];
    view_info_t info;
    size_t i;
    size_t nd = 0U;
    size_t skipped = 0U;
    bool link_degraded = false;
    unsigned long baud = (unsigned long)olnk_baud_index_to_bps(cli->link.current_baud_idx);
    char *text;

    memset(drives, 0, sizeof(drives));
    for (i = 0U; i < OLNK_MAX_DRIVES; ++i) {
        uint8_t entry = cli->map.drive_map_resp[i];
        uint8_t u;
        view_drive_t *d;
        olnk_media_check_resp_t mchk;
        olnk_build_bpb_resp_t bpb;
        olnk_generic_ioctl_mid_t mid;
        uint16_t mid_st = OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_COMMAND);

        if ((entry == OLNK_MAP_AUTO) || (entry == OLNK_MAP_NONE)) {
            continue;
        }
        u = (uint8_t)(entry & 0x7FU);
        d = &drives[nd++];
        memset(&mchk, 0, sizeof(mchk));
        memset(&bpb, 0, sizeof(bpb));
        memset(&mid, 0, sizeof(mid));

        d->letter = (char)('A' + (char)u);
        d->unit = (unsigned int)u;
        d->slot = (unsigned int)i;
        d->attr = (unsigned int)cli->map.server_drive_attrs[u];
        d->read_only = ((entry & OLNK_MAP_READONLY_BIT) != 0U);
        d->free_bytes = -1;

        if (link_degraded) {
            continue; /* link already disturbed by an earlier drive (e.g. nested INTERLNK) */
        }
        {
            uint32_t err_before = cli->link.frames_rx_err;
            olnk_status_t mst = olnk_client_media_check(cli, u, 0xF8U, &mchk);
            cli_debug("info %c: (unit %u) media_check st=%d dos=0x%04X ms=0x%02X rx_err=+%lu",
                      d->letter, (unsigned int)u, (int)mst,
                      (unsigned int)mchk.status, (unsigned int)mchk.media_status,
                      (unsigned long)(cli->link.frames_rx_err - err_before));
            if (mst == OLNK_ERR_HAL_IO) {
                return lost_link_error(d->letter);
            }
            if (mst != OLNK_OK) {
                link_degraded = true;
                continue;
            }
            if ((mchk.status & OLNK_DOS_STATUS_ERROR) != 0U) {
                continue; /* shown as "not ready" without a redundant BUILD_BPB probe */
            }
        }
        {
            olnk_status_t bst = olnk_client_build_bpb(cli, u, 0xF8U, &bpb);
            cli_debug("info %c: (unit %u) build_bpb st=%d dos=0x%04X has_bpb=%u",
                      d->letter, (unsigned int)u, (int)bst,
                      (unsigned int)bpb.status, bpb.has_bpb ? 1U : 0U);
            if (bst == OLNK_ERR_HAL_IO) {
                return lost_link_error(d->letter);
            }
            if (bst != OLNK_OK) {
                link_degraded = true;
                continue;
            }
            if (((bpb.status & OLNK_DOS_STATUS_ERROR) != 0U) || !bpb.has_bpb) {
                continue; /* shown as "not ready" */
            }
        }
        {
            remote_fat_vol_t *vol = (remote_fat_vol_t *)malloc(sizeof(*vol));
            bool mounted;
            bool free_ok = true;
            if (vol == NULL) {
                cli_error("out of memory");
                return cli_fail();
            }
            /* A drive that cannot be read is shown as such; only a lost link ends the command. */
            cli_set_muted(1);
            mounted = remote_fat_init_from_bpb(u, &bpb.bpb, vol);
            if (!mounted) {
                cli_set_muted(0);
                free(vol);
                (void)snprintf(d->problem, sizeof(d->problem), "unsupported format");
                continue;
            }
            d->ready = 1;
            d->fat_bits = vol->is_fat12 ? 12 : 16;
            d->total_bytes = (uint64_t)vol->total_sectors * (uint64_t)vol->bps;
            d->sector_size = (unsigned int)vol->bps;
            d->sectors_per_cluster = (unsigned int)vol->bpb.sectors_per_cluster;
            d->reserved_sectors = (unsigned int)vol->bpb.reserved_sectors;
            d->num_fats = (unsigned int)vol->bpb.num_fats;
            d->root_entries = (unsigned int)vol->bpb.root_entries;
            d->sectors_per_fat = (unsigned int)vol->bpb.sectors_per_fat;
            d->media_id = (unsigned int)vol->bpb.media_descriptor;
            d->total_sectors = vol->total_sectors;
            if (force_free ||
                (link_seconds((uint64_t)vol->bpb.sectors_per_fat * (uint64_t)vol->bps, baud) <= 2.0)) {
                free_ok = remote_fat_free_bytes(cli, vol, &d->free_bytes);
            } else {
                skipped += 1U;
            }
            cli_set_muted(0);
            free(vol);
            if (!free_ok) {
                int code = cli_fail();
                d->free_bytes = -1;
                if (code == (int)CLI_EXIT_CONNECT) {
                    return lost_link_error(d->letter);
                }
                /* A read error in the FAT: the drive is listed without its free space. */
            }
        }
        drive_label(cli, u, d->label);
        {
            olnk_status_t gmt = olnk_client_get_media_id(cli, u, &mid_st, &mid);
            cli_debug("info %c: (unit %u) get_media_id st=%d dos=0x%04X",
                      d->letter, (unsigned int)u, (int)gmt, (unsigned int)mid_st);
        }
        if ((mid_st & OLNK_DOS_STATUS_ERROR) == 0U) {
            d->has_serial = 1;
            d->serial = mid.serial_number;
        }
    }

    memset(&info, 0, sizeof(info));
    info.link = g_link_desc;
    info.baud = baud;
    info.server_id = cli->link.server_id;
    info.max_block = (unsigned int)cli->link.max_block_size;
    info.dos_major = (unsigned int)cli->map.server_dos_major;
    info.dos_minor = (unsigned int)cli->map.server_dos_minor;
    info.proto_major = (unsigned int)cli->map.server_proto_major;
    info.proto_minor = (unsigned int)cli->map.server_proto_minor;
    info.drives = drives;
    info.drive_count = nd;
    text = view_info(&info, cli_verbosity() >= CLI_VERBOSE);
    if (text == NULL) {
        cli_error("out of memory");
        return cli_fail();
    }
    fputs(text, stdout);
    free(text);
    if (skipped > 0U) {
        cli_info("use 'info --free' to show the free space of all drives");
    }
    return 0;
}

/* `ls`: exact_bytes = sizes in plain bytes (-l/--bytes). */
static int cmd_ls(olnk_client_t *cli, uint8_t unit, const char *subdir, bool exact_bytes) {
    remote_fat_vol_t *vol = (remote_fat_vol_t *)malloc(sizeof(*vol));
    fat_dirent_t dir;
    view_list_t list = { NULL, 0U, 0U };
    view_ls_opts_t vo;
    char path[200];
    char label[16];
    char *text;
    size_t n;
    size_t k;
    bool ok;

    if (vol == NULL) {
        cli_error("out of memory");
        return cli_fail();
    }
    subdir = split_drive(subdir, &unit);
    if (!remote_fat_mount(cli, unit, vol)) {
        free(vol);
        return cli_fail();
    }

    memset(&dir, 0, sizeof(dir));
    if ((subdir != NULL) && (subdir[0] != '\0')) {
        if (!resolve_fat_path(cli, vol, subdir, &dir) || (!dir.is_dir)) {
            if (!cli_pending()) {
                cli_error_code(CLI_EXIT_NOT_FOUND, "directory not found: %s", subdir);
            }
            free(vol);
            return cli_fail();
        }
    }
    /* "C:\GAMES": backslashes, no trailing separator. */
    (void)snprintf(path, sizeof(path), "%c:\\%s", (char)('A' + (char)unit),
                   ((subdir != NULL) ? subdir : ""));
    for (k = 0U; path[k] != '\0'; ++k) {
        path[k] = (path[k] == '/') ? '\\' : (char)toupper((unsigned char)path[k]);
    }
    n = strlen(path);
    while ((n > 3U) && (path[n - 1U] == '\\')) {
        path[--n] = '\0';
    }

    ok = scan_dir_impl(cli, vol, dir.start_cluster, NULL, NULL, &list);
    free(vol);
    if (!ok) {
        view_list_free(&list);
        return cli_fail();
    }
    drive_label(cli, unit, label);
    vo.path = path;
    vo.label = label;
    vo.exact_bytes = exact_bytes ? 1 : 0;
    vo.show_attrs = (cli_verbosity() >= CLI_VERBOSE) ? 1 : 0;
    text = view_listing(&list, &vo);
    view_list_free(&list);
    if (text == NULL) {
        cli_error("out of memory");
        return cli_fail();
    }
    fputs(text, stdout);
    free(text);
    return 0;
}

/* Last path component of a remote (DOS or POSIX style) path, for messages. */
static const char *remote_base_name(const char *path) {
    return cli_xfer_base_name(path);
}

typedef struct {
    cli_xfer_sink_t sink;
    const char *local; /* destination argument, NULL = current directory */
    int force;
    int code;          /* exit code when prepare failed */
    int no_display;    /* the caller shows the progress (folder transfer) */
} get_ctx_t;

static bool get_sink_writer(const uint8_t *src, size_t len, void *ud) {
    return fwrite(src, 1U, len, ((get_ctx_t *)ud)->sink.fp) == len;
}

static int get_prepare(const fat_dirent_t *ent, void *ud) {
    get_ctx_t *ctx = (get_ctx_t *)ud;
    ctx->code = cli_xfer_sink_open(&ctx->sink, ctx->local, ent->name, ctx->force);
    if (ctx->code != 0) {
        return 0;
    }
    {
        view_entry_t ve;
        time_t mt;
        memset(&ve, 0, sizeof(ve));
        view_entry_set_dos_time(&ve, ent->dos_date, ent->dos_time);
        mt = cli_xfer_dos_time(ve.year, ve.month, ve.day, ve.hour, ve.minute);
        if ((mt != (time_t)-1) && !ctx->sink.to_stdout) {
            ctx->sink.has_mtime = 1;
            ctx->sink.mtime = mt;
        }
    }
    if (ctx->no_display) {
        return 2;
    }
    /* Data going to a terminal on stdout must not be mixed with the progress line. */
    return cli_progress_file_is_tty(ctx->sink.fp) ? 2 : 1;
}

/* local_arg: NULL = file of the same name in the current directory, "-" = stdout,
 * a folder = inside it, otherwise the file name to write. */
static int cmd_get(olnk_client_t *cli, uint8_t unit, const char *remote_path,
                   const char *local_arg, bool force) {
    get_ctx_t ctx;
    uint32_t fsize = 0UL;
    double secs;
    bool ok;

    memset(&ctx, 0, sizeof(ctx));
    ctx.local = local_arg;
    ctx.force = force ? 1 : 0;
    remote_path = split_drive(remote_path, &unit);

    ok = fat_get_impl(cli, unit, remote_path, get_sink_writer, &ctx, &fsize, get_prepare, true);
    secs = cli_progress_end(ok ? 1 : 0);
    if (ctx.sink.fp == NULL) {
        return ok ? 0 : cli_fail(); /* nothing was opened: failed before the transfer */
    }
    ok = cli_xfer_sink_close(&ctx.sink, ok ? 1 : 0) ? true : false;
    if (ok && !ctx.sink.to_stdout) {
        char sz[192];
        cli_progress_format_result(sz, sizeof(sz), (uint64_t)fsize, secs);
        cli_info("Downloaded %s (%s) to %s", remote_base_name(remote_path), sz, ctx.sink.dest);
    }
    return ok ? 0 : cli_fail();
}

/* remote_arg: NULL = into default_dir under the local file's DOS name; an
 * existing folder (or a name ending in / or \) = inside it; otherwise the
 * remote file name. default_dir is "X:\FOLDER" (the shell's current folder)
 * or NULL for the root folder of `unit`. */
static int cmd_put(
    olnk_client_t *cli,
    uint8_t unit,
    const char *local_path,
    const char *remote_arg,
    const char *default_dir,
    bool force
) {
    FILE *fp;
    long sz;
    char target_buf[256];
    const char *target;
    char name83[16];
    char final_path[160];
    const char *label;
    double secs;
    bool ok;

    if (remote_arg != NULL) {
        (void)snprintf(target_buf, sizeof(target_buf), "%s", remote_arg);
    } else {
        (void)snprintf(target_buf, sizeof(target_buf), "%s\\", (default_dir != NULL) ? default_dir : "");
    }
    target = split_drive(target_buf, &unit);
    if (!cli_xfer_local_to_83(local_path, name83, sizeof(name83))) {
        name83[0] = '\0'; /* only a problem if the name is needed (folder target) */
    }

    fp = fopen(local_path, "rb");
    if (fp == NULL) {
        if (errno == ENOENT) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "local file not found: %s", local_path);
        } else {
            cli_error("cannot open '%s' for reading: %s", local_path, strerror(errno));
        }
        return cli_fail();
    }
    if ((fseek(fp, 0L, SEEK_END) != 0) || ((sz = ftell(fp)) < 0L)) {
        fclose(fp);
        cli_error("cannot determine size of '%s'", local_path);
        return cli_fail();
    }
    if ((unsigned long)sz > 0xFFFFFFFFUL) {
        fclose(fp);
        cli_error("file too large for FAT12/FAT16: '%s'", local_path);
        return cli_fail();
    }
    rewind(fp);

    {
        const char *tb = cli_xfer_base_name(target);
        label = ((tb[0] != '\0') && !cli_xfer_ends_with_sep(target)) ? tb
                : (name83[0] != '\0') ? name83 : cli_xfer_base_name(local_path);
    }
    ok = fat_put_impl(cli, unit, fat_put_fp_reader, fp, (uint32_t)sz, target,
                      local_path, force, final_path, sizeof(final_path),
                      label);
    secs = cli_progress_end(ok ? 1 : 0);
    fclose(fp);
    if (ok) {
        char szs[192];
        cli_progress_format_result(szs, sizeof(szs), (uint64_t)sz, secs);
        cli_info("Uploaded %s (%s) to %c:\\%s", local_path, szs, (char)('A' + (char)unit), final_path);
    }
    return ok ? 0 : cli_fail();
}

static int mkdir_impl(olnk_client_t *cli, uint8_t unit, const char *remote_path, bool announce,
                      uint16_t *out_cluster) {
    remote_fat_vol_t vol;
    uint16_t parent_cluster = 0U;
    uint8_t pat83[11];
    char leaf_name[16];
    fat_dirent_t existing;
    uint32_t slot_sec = 0UL;
    uint16_t new_cluster = 0U;


    remote_path = split_drive(remote_path, &unit);
    if (!remote_fat_mount(cli, unit, &vol)) {
        return cli_fail();
    }
    if (!resolve_parent_dir(cli, &vol, remote_path, &parent_cluster, pat83, leaf_name)) {
        if (!cli_pending()) {
            cli_error_code(CLI_EXIT_USAGE, "invalid directory path: %s", remote_path);
            cli_hint("directory names must be DOS 8.3 names (up to 8 characters, a dot, up to 3)");
        }
        return cli_fail();
    }
    if (!scan_dir_entries(cli, &vol, parent_cluster, pat83, &existing)) {
        return cli_fail();
    }
    if (existing.found) {
        cli_error("already exists: %s", remote_path);
        return cli_fail();
    }
    if (!fat_make_dir(cli, &vol, parent_cluster, pat83, &slot_sec, &new_cluster)) {
        return cli_fail();
    }
    if (out_cluster != NULL) {
        *out_cluster = new_cluster;
    }
    if (announce) {
        cli_info("Created directory %c:\\%s", (char)('A' + (char)unit), remote_path);
    }
    return 0;
}

static int cmd_mkdir(olnk_client_t *cli, uint8_t unit, const char *remote_path) {
    return mkdir_impl(cli, unit, remote_path, true, NULL);
}

/* =========================================================================
 * Folder transfers: get -r and put -r (tree walking is in cli_tree.c)
 * ========================================================================= */

typedef struct {
    olnk_client_t *cli;
    remote_fat_vol_t *vol;
} tree_list_ctx_t;

/* cli_tree stop check: Ctrl-C during the walk of a folder. */
static int tree_stop_check(void) {
    return stop_requested_error() ? 1 : 0;
}

/* cli_tree_list_fn: lists one folder of the DOS PC. */
static int tree_list_cb(void *ud, uint16_t dir_cluster, view_list_t *out) {
    tree_list_ctx_t *c = (tree_list_ctx_t *)ud;
    return scan_dir_impl(c->cli, c->vol, dir_cluster, NULL, NULL, out) ? 0 : -1;
}

/* 1 = found (in *ent), 0 = not there, -1 = error (reported). */
static int remote_lookup(olnk_client_t *cli, remote_fat_vol_t *vol, const char *path, fat_dirent_t *ent) {
    memset(ent, 0, sizeof(*ent));
    if (resolve_fat_path(cli, vol, path, ent)) {
        return 1;
    }
    return cli_pending() ? -1 : 0;
}

/* "12 files, 3 folders, 1.2 MB in 14 s, 85 KB/s" */
static void tree_summary(char *out, size_t cap, const cli_tree_t *t, double secs) {
    char sz[192];
    cli_progress_format_result(sz, sizeof(sz), t->total_bytes, secs);
    if (t->dirs > 0UL) {
        (void)snprintf(out, cap, "%lu %s, %lu %s, %s", t->files, view_plural(t->files, "file", "files"),
                       t->dirs, view_plural(t->dirs, "folder", "folders"), sz);
    } else {
        (void)snprintf(out, cap, "%lu %s, %s", t->files, view_plural(t->files, "file", "files"), sz);
    }
}

/* Local folder that receives the tree. name == NULL: the root of a drive. Returns 0 or an exit code (reported). */
static int get_tree_root(const char *local, const char *name, char *out, size_t cap) {
    int n;
    int kind;

    if ((local != NULL) && (strcmp(local, "-") == 0)) {
        cli_error_code(CLI_EXIT_USAGE, "a folder cannot be written to standard output");
        return (int)CLI_EXIT_USAGE;
    }
    if (local == NULL) {
        if (name == NULL) {
            cli_error_code(CLI_EXIT_USAGE, "give a local folder to download a whole drive into");
            cli_hint("for example: get -r / mydrive");
            return (int)CLI_EXIT_USAGE;
        }
        n = snprintf(out, cap, "./%s", name);
    } else {
        kind = cli_xfer_local_kind(local);
        if (cli_xfer_ends_with_sep(local) && (kind != 2)) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "folder not found: %s", local);
            return (int)CLI_EXIT_NOT_FOUND;
        }
        if ((kind == 2) && (name != NULL)) {
            n = cli_xfer_ends_with_sep(local) ? snprintf(out, cap, "%s%s", local, name)
                                              : snprintf(out, cap, "%s/%s", local, name);
        } else {
            n = snprintf(out, cap, "%s", local);
        }
    }
    if ((n < 0) || ((size_t)n >= cap)) {
        cli_error("path too long");
        return (int)CLI_EXIT_FAILURE;
    }
    kind = cli_xfer_local_kind(out);
    if ((kind != 0) && (kind != 2)) {
        cli_error("'%s' exists and is not a folder", out);
        return (int)CLI_EXIT_FAILURE;
    }
    return 0;
}

/* Creates a local folder; an existing one is fine. Returns 0 or an exit code (reported). */
static int get_tree_make_dir(const char *path) {
    int e;
    if (cli_xfer_local_kind(path) == 2) {
        return 0;
    }
    e = cli_xfer_make_dir(path);
    if (e == 0) {
        return 0;
    }
    if (e == ENOENT) {
        cli_error_code(CLI_EXIT_NOT_FOUND, "cannot create '%s': the folder above it does not exist", path);
        return (int)CLI_EXIT_NOT_FOUND;
    }
    cli_error("cannot create folder '%s': %s", path, strerror(e));
    return (int)CLI_EXIT_FAILURE;
}

/* Reports a stop in the middle of a folder transfer; returns the exit code of the error that caused it. */
static int tree_stopped(const char *verb_done, const char *where, unsigned long completed, unsigned long total,
                        int remains) {
    int code;
    (void)cli_progress_end(0);
    code = cli_fail();
    cli_error("stopped at %s: %lu of %lu %s %s", where, completed, total, view_plural(total, "file", "files"),
              verb_done);
    if (remains) {
        cli_hint("what was %s before this stays on the DOS PC, including the folders that were created", verb_done);
    }
    cli_reset();
    return code;
}

/* get -r: a folder with everything in it. A plain file is downloaded like `get`. */
static int cmd_get_tree(olnk_client_t *cli, uint8_t unit, const char *remote_arg, const char *local_arg, bool force) {
    remote_fat_vol_t *vol = (remote_fat_vol_t *)malloc(sizeof(*vol));
    const char *remote_path = split_drive(remote_arg, &unit);
    fat_dirent_t rent;
    tree_list_ctx_t lc;
    cli_tree_t tree;
    cli_tree_issues_t exists;
    cli_tree_issues_t mismatch;
    cli_tree_issues_t bad;
    char root[1024];
    char path[1400];
    char label[200];
    char summary[320];
    const char *drive_name;
    uint64_t done = 0U;
    unsigned long completed = 0UL;
    size_t k;
    int rc;
    double secs;

    if (vol == NULL) {
        cli_error("out of memory");
        return cli_fail();
    }
    memset(&tree, 0, sizeof(tree));
    if (!remote_fat_mount(cli, unit, vol)) {
        free(vol);
        return cli_fail();
    }
    if (remote_lookup(cli, vol, remote_path, &rent) != 1) {
        free(vol);
        if (!cli_pending()) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "folder not found: %s", remote_arg);
        }
        return cli_fail();
    }
    if (!rent.is_dir) {
        free(vol);
        return cmd_get(cli, unit, remote_path, local_arg, force);
    }
    drive_name = (strcmp(rent.name, "/") == 0) ? NULL : rent.name;
    rc = get_tree_root(local_arg, drive_name, root, sizeof(root));
    if (rc != 0) {
        free(vol);
        return cli_fail();
    }

    /* Read the whole tree first; names that cannot be used here are found now, not halfway. */
    lc.cli = cli;
    lc.vol = vol;
    cli_tree_set_stop_check(tree_stop_check);
    cli_tree_issues_init(&bad);
    rc = cli_tree_scan_remote(tree_list_cb, &lc, rent.start_cluster,
                              (remote_path[0] != '\0') ? remote_path : "/", &tree, &bad);
    if (rc != 0) {
        free(vol);
        return cli_fail();
    }
    if (bad.total > 0UL) {
        cli_error_code(CLI_EXIT_USAGE, "cannot download '%s': %lu %s cannot be used as %s on this computer",
                       remote_arg, bad.total, view_plural(bad.total, "name", "names"),
                       (bad.total == 1UL) ? "a file name" : "file names");
        cli_tree_issues_print(&bad, CLI_TREE_REPORT_LINES);
        cli_hint("nothing has been downloaded; rename these on the DOS PC, or copy the other files one by one with 'get'");
        rc = cli_fail();
        goto out;
    }

    /* Everything that could go wrong locally is found before the first byte is transferred. */
    cli_tree_issues_init(&exists);
    cli_tree_issues_init(&mismatch);
    for (k = 0U; k < tree.count; ++k) {
        const cli_tree_item_t *it = &tree.items[k];
        int kind;
        if (stop_requested_error()) {
            rc = cli_fail();
            goto out;
        }
        if (!cli_tree_join(path, sizeof(path), root, it->rel)) {
            cli_error("path too long: %s/%s", root, it->rel);
            rc = cli_fail();
            goto out;
        }
        kind = cli_xfer_local_kind(path);
        if (it->is_dir) {
            if ((kind == 1) || (kind == 3)) {
                cli_tree_issues_add(&mismatch, "%s  (is a file, a folder is needed)", path);
            }
        } else if (kind == 2) {
            cli_tree_issues_add(&mismatch, "%s  (is a folder, a file is needed)", path);
        } else if (kind == 3) {
            cli_tree_issues_add(&mismatch, "%s  (is not a regular file)", path);
        } else if ((kind != 0) && !force) {
            cli_tree_issues_add(&exists, "%s", path);
        }
    }
    if (mismatch.total > 0UL) {
        cli_error("cannot download into '%s': %lu %s the wrong kind", root, mismatch.total,
                  (mismatch.total == 1UL) ? "name is of" : "names are of");
        cli_tree_issues_print(&mismatch, 5U);
        rc = cli_fail();
        goto out;
    }
    if (exists.total > 0UL) {
        cli_error("%lu %s already %s in '%s'", exists.total, view_plural(exists.total, "file", "files"),
                  (exists.total == 1UL) ? "exists" : "exist", root);
        cli_tree_issues_print(&exists, 5U);
        cli_hint("use -f to overwrite them (nothing has been downloaded)");
        rc = cli_fail();
        goto out;
    }

    rc = get_tree_make_dir(root);
    for (k = 0U; (rc == 0) && (k < tree.count); ++k) {
        if (stop_requested_error()) {
            rc = (int)CLI_EXIT_FAILURE;
            break;
        }
        if (tree.items[k].is_dir && cli_tree_join(path, sizeof(path), root, tree.items[k].rel)) {
            rc = get_tree_make_dir(path);
        }
    }
    if (rc != 0) {
        rc = cli_fail();
        goto out;
    }

    if (tree.total_bytes > 0U) {
        cli_progress_begin("", tree.total_bytes);
    }
    for (k = 0U; k < tree.count; ++k) {
        const cli_tree_item_t *it = &tree.items[k];
        const char *shown = cli_tree_dos_rel(it);
        get_ctx_t ctx;
        fat_dirent_t fe;
        uint32_t fsize = 0UL;
        bool ok;

        if (it->is_dir) {
            continue;
        }
        if (stop_requested_error()) {
            rc = tree_stopped("downloaded", shown, completed, tree.files, 0);
            goto out;
        }
        (void)cli_tree_join(path, sizeof(path), root, it->rel);
        (void)snprintf(label, sizeof(label), "(%lu/%lu) %s", completed + 1UL, tree.files, it->rel);
        cli_progress_set_label(label);
        client_fat_set_progress_base(done);
        memset(&ctx, 0, sizeof(ctx));
        ctx.local = path;
        ctx.force = force ? 1 : 0;
        ctx.no_display = 1;
        /* The entry is known from the scan: no need to find it again from the root. */
        memset(&fe, 0, sizeof(fe));
        fe.found = true;
        fe.start_cluster = it->cluster;
        fe.file_size = it->size;
        fe.dos_date = it->dos_date;
        fe.dos_time = it->dos_time;
        (void)snprintf(fe.name, sizeof(fe.name), "%s", cli_xfer_base_name(shown));
        ok = fat_get_stream(cli, vol, &fe, shown, get_sink_writer, &ctx, &fsize, get_prepare);
        if (ctx.sink.fp != NULL) {
            ok = cli_xfer_sink_close(&ctx.sink, ok ? 1 : 0) ? true : false;
        }
        client_fat_set_progress_base(0U);
        if (!ok) {
            rc = tree_stopped("downloaded", shown, completed, tree.files, 0);
            goto out;
        }
        done += (uint64_t)fsize;
        completed += 1UL;
        if (cli_verbosity() >= CLI_VERBOSE) {
            char szs[32];
            cli_progress_format_bytes(szs, sizeof(szs), (uint64_t)fsize);
            cli_verbose("  %s (%s)", path, szs);
        }
    }
    secs = cli_progress_end(1);
    tree_summary(summary, sizeof(summary), &tree, secs);
    cli_info("Downloaded %s (%s) to %s", (drive_name == NULL) ? "drive" : rent.name, summary, root);
    rc = 0;
out:
    cli_tree_free(&tree);
    free(vol);
    return rc;
}

/* "BASE\REL" with backslashes (BASE may be empty). */
static void dos_join(char *out, size_t cap, const char *base, const char *rel) {
    size_t k;
    if (base[0] != '\0') {
        (void)snprintf(out, cap, "%s\\%s", base, rel);
    } else {
        (void)snprintf(out, cap, "%s", rel);
    }
    for (k = 0U; out[k] != '\0'; ++k) {
        if (out[k] == '/') {
            out[k] = '\\';
        }
    }
}

/* put -r pre-check of one existing folder of the DOS PC: finds which of the items that go into it
 * are already there. d = index of the folder item (CLI_TREE_NO_PARENT: the target folder itself). */
static int put_check_dir(olnk_client_t *cli, remote_fat_vol_t *vol, cli_tree_t *tree, size_t d, uint16_t cluster,
                         const char *shown_dir, bool force, cli_tree_issues_t *exists, cli_tree_issues_t *mismatch) {
    view_list_t l = { NULL, 0U, 0U };
    size_t first = (d == CLI_TREE_NO_PARENT) ? 0U : (d + 1U);
    size_t j;
    size_t e;

    if (!scan_dir_impl(cli, vol, cluster, NULL, NULL, &l)) {
        view_list_free(&l);
        return -1;
    }
    for (j = first; j < tree->count; ++j) {
        cli_tree_item_t *it = &tree->items[j];
        const char *rel = cli_tree_dos_rel(it);
        const char *leaf = cli_xfer_base_name(rel);
        uint8_t pat[11];
        char rp[600];

        if (stop_requested_error()) {
            view_list_free(&l);
            return -1;
        }
        if (d != CLI_TREE_NO_PARENT) {
            const char *dr = cli_tree_dos_rel(&tree->items[d]);
            size_t dl = strlen(dr);
            if (!((strncmp(rel, dr, dl) == 0) && (rel[dl] == '/'))) {
                break; /* left the subtree of d */
            }
        }
        if (it->parent != d) {
            continue;
        }
        make_83_pattern(leaf, pat);
        dos_join(rp, sizeof(rp), shown_dir, leaf);
        for (e = 0U; e < l.count; ++e) {
            if (memcmp(l.items[e].raw83, pat, 11U) == 0) {
                break;
            }
        }
        if (e == l.count) {
            continue; /* not there yet */
        }
        if (it->is_dir) {
            if (l.items[e].is_dir) {
                it->flag = 1;
                it->cluster = l.items[e].cluster;
            } else {
                cli_tree_issues_add(mismatch, "%s  (is a file, a folder is needed)", rp);
            }
        } else if (l.items[e].is_dir) {
            cli_tree_issues_add(mismatch, "%s  (is a folder, a file is needed)", rp);
        } else if (!force) {
            cli_tree_issues_add(exists, "%s", rp);
        } else {
            it->flag = 1;
            it->cluster = l.items[e].cluster;
            it->aux_lba = l.items[e].entry_lba;
            it->aux_off = l.items[e].entry_off;
        }
    }
    view_list_free(&l);
    return 0;
}

/* put -r: remote_arg / default_dir as for cmd_put. A plain file is uploaded like `put`. */
static int cmd_put_tree(
    olnk_client_t *cli,
    uint8_t unit,
    const char *local_arg,
    const char *remote_arg,
    const char *default_dir,
    bool force
) {
    remote_fat_vol_t *vol;
    cli_tree_t tree;
    cli_tree_issues_t bad;
    cli_tree_issues_t exists;
    cli_tree_issues_t mismatch;
    fat_dirent_t ent = {0};
    char lroot[1024];
    char target_buf[256];
    char base[400];
    char path[1400];
    char rpath[400];
    char label[200];
    char summary[320];
    const char *target;
    const char *lname;
    char name83[16];
    uint32_t *slot_sec = NULL;
    uint16_t base_cluster = 0U;
    int base_exists = 0;
    int into_dir;
    int r;
    int rc;
    size_t k;
    size_t len;
    uint64_t done = 0U;
    unsigned long completed = 0UL;
    double secs;

    (void)snprintf(lroot, sizeof(lroot), "%s", local_arg);
    len = strlen(lroot);
    while ((len > 1U) && ((lroot[len - 1U] == '/') || (lroot[len - 1U] == '\\'))) {
        lroot[--len] = '\0';
    }
    r = cli_xfer_local_kind(lroot);
    if (r == 0) {
        cli_error_code(CLI_EXIT_NOT_FOUND, "local folder not found: %s", local_arg);
        return cli_fail();
    }
    if (r != 2) {
        return cmd_put(cli, unit, local_arg, remote_arg, default_dir, force);
    }
    lname = cli_xfer_base_name(lroot);

    if (remote_arg != NULL) {
        (void)snprintf(target_buf, sizeof(target_buf), "%s", remote_arg);
    } else {
        (void)snprintf(target_buf, sizeof(target_buf), "%s\\", (default_dir != NULL) ? default_dir : "");
    }
    target = split_drive(target_buf, &unit);
    into_dir = (target[0] == '\0') || cli_xfer_ends_with_sep(target);

    memset(&tree, 0, sizeof(tree));
    vol = (remote_fat_vol_t *)malloc(sizeof(*vol));
    if (vol == NULL) {
        cli_error("out of memory");
        return cli_fail();
    }
    if (!remote_fat_mount(cli, unit, vol)) {
        free(vol);
        return cli_fail();
    }

    /* Where the tree goes: `base` (DOS path without drive and outer backslashes). */
    (void)snprintf(base, sizeof(base), "%s", target);
    len = strlen(base);
    while ((len > 0U) && ((base[len - 1U] == '/') || (base[len - 1U] == '\\'))) {
        base[--len] = '\0';
    }
    for (k = 0U; k < len; ++k) {
        if (base[k] == '/') {
            base[k] = '\\';
        }
    }
    r = (len == 0U) ? 1 : remote_lookup(cli, vol, base, &ent);
    if (len == 0U) {
        memset(&ent, 0, sizeof(ent));
        ent.is_dir = true;
    }
    if (r < 0) {
        rc = cli_fail();
        goto out;
    }
    if ((r == 1) && (len > 0U) && !ent.is_dir) {
        cli_error("'%s' is a file on the DOS PC, a folder is needed", base);
        rc = cli_fail();
        goto out;
    }
    if ((r == 0) && into_dir) {
        cli_error_code(CLI_EXIT_NOT_FOUND, "folder not found: %s", base);
        rc = cli_fail();
        goto out;
    }
    if (r == 1) { /* an existing folder: the tree goes inside it, under the DOS name of the local folder */
        if ((strcmp(lname, ".") == 0) || (strcmp(lname, "..") == 0) || !cli_xfer_local_to_83(lname, name83, sizeof(name83))) {
            cli_error_code(CLI_EXIT_USAGE, "'%s' is not a valid DOS folder name", lname);
            cli_hint("give the remote folder name yourself, e.g. put -r %s NAME", local_arg);
            rc = cli_fail();
            goto out;
        }
        (void)snprintf(rpath, sizeof(rpath), "%s%s%s", base, (len > 0U) ? "\\" : "", name83);
        (void)snprintf(base, sizeof(base), "%s", rpath);
        r = remote_lookup(cli, vol, base, &ent);
        if (r < 0) {
            rc = cli_fail();
            goto out;
        }
        if ((r == 1) && !ent.is_dir) {
            cli_error("'%s' is a file on the DOS PC, a folder is needed", base);
            rc = cli_fail();
            goto out;
        }
    }
    base_exists = (r == 1);
    if (base_exists) {
        base_cluster = ent.start_cluster;
    }

    /* Check everything before anything is written. */
    cli_tree_issues_init(&bad);
    if (cli_tree_scan_local(lroot, &tree, &bad) != 0) {
        rc = cli_fail();
        goto out;
    }
    cli_tree_check_dos_paths(&tree, lroot, base, &bad);
    if (bad.total > 0UL) {
        cli_error_code(CLI_EXIT_USAGE, "cannot upload '%s': %lu %s cannot be used on the DOS PC", local_arg, bad.total,
                       view_plural(bad.total, "name", "names"));
        cli_tree_issues_print(&bad, CLI_TREE_REPORT_LINES);
        cli_hint("DOS names have up to 8 characters, a dot and up to 3 more, no spaces, and a whole path has up to %d characters",
                 CLI_TREE_DOS_PATH_MAX);
        cli_hint("rename these files or folders and run the command again; nothing has been uploaded");
        rc = cli_fail();
        goto out;
    }

    cli_tree_issues_init(&exists);
    cli_tree_issues_init(&mismatch);
    if (base_exists) {
        r = put_check_dir(cli, vol, &tree, CLI_TREE_NO_PARENT, base_cluster, base, force, &exists, &mismatch);
        for (k = 0U; (r == 0) && (k < tree.count); ++k) {
            if (tree.items[k].is_dir && (tree.items[k].flag == 1)) {
                dos_join(rpath, sizeof(rpath), base, cli_tree_dos_rel(&tree.items[k]));
                r = put_check_dir(cli, vol, &tree, k, tree.items[k].cluster, rpath, force, &exists, &mismatch);
            }
        }
        if (r != 0) {
            rc = cli_fail();
            goto out;
        }
    }
    if (mismatch.total > 0UL) {
        cli_error("cannot upload to \\%s: %lu %s of the wrong kind on the DOS PC", base, mismatch.total,
                  (mismatch.total == 1UL) ? "name is" : "names are");
        cli_tree_issues_print(&mismatch, 5U);
        rc = cli_fail();
        goto out;
    }
    if (exists.total > 0UL) {
        cli_error("%lu %s already %s on the DOS PC", exists.total, view_plural(exists.total, "file", "files"),
                  (exists.total == 1UL) ? "exists" : "exist");
        cli_tree_issues_print(&exists, 5U);
        cli_hint("use -f to overwrite them (nothing has been uploaded)");
        rc = cli_fail();
        goto out;
    }

    /* Transfer. The drive is mounted once; every folder remembers where its next free entry is. */
    slot_sec = (uint32_t *)calloc(tree.count + 1U, sizeof(*slot_sec));
    if (slot_sec == NULL) {
        cli_error("out of memory");
        rc = cli_fail();
        goto out;
    }
    if (!base_exists && (base[0] != '\0')) {
        if (mkdir_impl(cli, unit, base, false, &base_cluster) != 0) {
            rc = cli_fail();
            goto out;
        }
        vol->fat_cache_secs = 0U; /* the folder was made through another view of the drive */
    }
    if (tree.total_bytes > 0U) {
        cli_progress_begin("", tree.total_bytes);
    }
    for (k = 0U; k < tree.count; ++k) {
        cli_tree_item_t *it = &tree.items[k];
        const char *rel = cli_tree_dos_rel(it);
        const char *leaf = cli_xfer_base_name(rel);
        uint16_t pc = (it->parent == CLI_TREE_NO_PARENT) ? base_cluster : tree.items[it->parent].cluster;
        size_t ds = (it->parent == CLI_TREE_NO_PARENT) ? 0U : (it->parent + 1U);
        uint8_t pat[11];
        FILE *fp;
        bool ok;

        if (stop_requested_error()) {
            rc = tree_stopped("uploaded", rel, completed, tree.files, 1);
            goto out;
        }
        make_83_pattern(leaf, pat);
        if (it->is_dir) {
            if (it->flag == 0) {
                uint16_t nc = 0U;
                if (!fat_make_dir(cli, vol, pc, pat, &slot_sec[ds], &nc)) {
                    rc = tree_stopped("uploaded", rel, completed, tree.files, 1);
                    goto out;
                }
                it->cluster = nc;
            }
            continue;
        }
        dos_join(rpath, sizeof(rpath), base, rel);
        (void)cli_tree_join(path, sizeof(path), lroot, it->rel);
        (void)snprintf(label, sizeof(label), "(%lu/%lu) %s", completed + 1UL, tree.files, rel);
        cli_progress_set_label(label);
        client_fat_set_progress_base(done);
        fp = fopen(path, "rb");
        if (fp == NULL) {
            cli_error("cannot open '%s' for reading: %s", path, strerror(errno));
            ok = false;
        } else {
            uint32_t slot_lba = 0UL;
            uint16_t slot_off = 0U;
            uint16_t old_cluster = 0U;
            if (it->flag == 1) { /* replaces a file: reuse its entry */
                slot_lba = it->aux_lba;
                slot_off = it->aux_off;
                old_cluster = it->cluster;
                ok = true;
            } else {
                ok = fat_find_free_dirent_slot_from(cli, vol, pc, &slot_sec[ds], &slot_lba, &slot_off);
            }
            if (ok) {
                ok = fat_put_data(cli, vol, pat, slot_lba, slot_off, old_cluster, it->size, fat_put_fp_reader, fp,
                                  rpath, NULL);
            }
            fclose(fp);
        }
        client_fat_set_progress_base(0U);
        if (!ok) {
            rc = tree_stopped("uploaded", rel, completed, tree.files, 1);
            goto out;
        }
        done += (uint64_t)it->size;
        completed += 1UL;
        if (cli_verbosity() >= CLI_VERBOSE) {
            char szs[32];
            cli_progress_format_bytes(szs, sizeof(szs), (uint64_t)it->size);
            cli_verbose("  %c:\\%s (%s)", (char)('A' + (char)unit), rpath, szs);
        }
    }
    secs = cli_progress_end(1);
    tree_summary(summary, sizeof(summary), &tree, secs);
    cli_info("Uploaded %s (%s) to %c:\\%s", lname, summary, (char)('A' + (char)unit), base);
    rc = 0;
out:
    free(slot_sec);
    cli_tree_free(&tree);
    free(vol);
    return rc;
}

static int cmd_rm(olnk_client_t *cli, uint8_t unit, const char *remote_path) {
    static uint8_t sec_buf[CLI_MAX_BPS];
    remote_fat_vol_t vol;
    uint16_t parent_cluster = 0U;
    uint8_t pat83[11];
    char leaf_name[16];
    fat_dirent_t ent;
    olnk_sector_io_resp_t ior;


    remote_path = split_drive(remote_path, &unit);
    if (!remote_fat_mount(cli, unit, &vol)) {
        return cli_fail();
    }
    if (!resolve_parent_dir(cli, &vol, remote_path, &parent_cluster, pat83, leaf_name)) {
        if (!cli_pending()) {
            cli_error_code(CLI_EXIT_USAGE, "invalid remote path: %s", remote_path);
            cli_hint("file names must be DOS 8.3 names (up to 8 characters, a dot, up to 3)");
        }
        return cli_fail();
    }
    if (!scan_dir_entries(cli, &vol, parent_cluster, pat83, &ent) || (!ent.found)) {
        if (!cli_pending()) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "not found: %s", remote_path);
        }
        return cli_fail();
    }
    if (ent.is_dir) {
        bool is_empty = false;
        if (!fat_is_dir_empty(cli, &vol, ent.start_cluster, &is_empty)) {
            return cli_fail();
        }
        if (!is_empty) {
            cli_error("directory not empty: %s", remote_path);
            return cli_fail();
        }
    }

    if (sector_io_bad(olnk_client_read_sectors(
             cli, vol.unit, vol.bpb.media_descriptor,
             ent.entry_lba, 1U, vol.bps, sec_buf, (uint32_t)sizeof(sec_buf), &ior), &ior, "reading from the drive")) {
        return cli_fail();
    }
    sec_buf[ent.entry_off] = 0xE5U;
    if (sector_io_bad(olnk_client_write_sectors_checked(
             cli, vol.unit, vol.bpb.media_descriptor,
             ent.entry_lba, 1U, vol.bps, sec_buf, (uint32_t)sizeof(sec_buf), false, &ior), &ior, "writing to the drive")) {
        return cli_fail();
    }

    if (ent.start_cluster >= 2U) {
        if (!remote_fat_free_chain(cli, &vol, ent.start_cluster)) {
            return cli_fail();
        }
    }

    cli_info("Removed %c:\\%s", (char)('A' + (char)unit), remote_path);
    return 0;
}

static int cmd_dump(
    olnk_client_t *cli,
    uint8_t unit,
    const char *out_path,
    uint32_t start_lba,
    uint32_t count_sectors
) {
    static uint8_t io_buf[OLNK_MAX_PAYLOAD_SIZE];
    remote_fat_vol_t vol;
    FILE *fp;
    uint32_t done = 0UL;
    uint32_t total;
    uint16_t max_chunk;
    double secs;

    if (!remote_fat_mount(cli, unit, &vol)) {
        return cli_fail();
    }
    if (start_lba >= vol.total_sectors) {
        cli_error("start LBA %lu out of range (total %lu)",
                (unsigned long)start_lba, (unsigned long)vol.total_sectors);
        return cli_fail();
    }
    total = (count_sectors == 0UL) ? (vol.total_sectors - start_lba) : count_sectors;
    if ((start_lba + total) > vol.total_sectors) {
        total = vol.total_sectors - start_lba;
    }

    fp = fopen(out_path, "wb");
    if (fp == NULL) {
        cli_error("cannot open '%s' for writing: %s", out_path, strerror(errno));
        return cli_fail();
    }

    max_chunk = (uint16_t)(cli->link.max_block_size / vol.bps);
    if (max_chunk == 0U) {
        max_chunk = 1U;
    }

    cli_progress_begin(remote_base_name(out_path), (uint64_t)total * (uint64_t)vol.bps);
    while ((done < total) && (!g_stop_requested)) {
        uint32_t rem = total - done;
        uint16_t chunk = (rem > (uint32_t)max_chunk) ? max_chunk : (uint16_t)rem;
        olnk_sector_io_resp_t ior;
        size_t nbytes;

        olnk_status_t rst = olnk_client_read_sectors(
            cli, unit, vol.bpb.media_descriptor, start_lba + done, chunk, vol.bps,
            io_buf, (uint32_t)sizeof(io_buf), &ior);
        if (rst != OLNK_OK) {
            cli_error_code(CLI_EXIT_CONNECT, "lost contact with the server while reading LBA %lu",
                           (unsigned long)(start_lba + done));
            cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
            cli_progress_end(0);
            fclose(fp);
            return cli_fail();
        }
        if ((ior.status & OLNK_DOS_STATUS_ERROR) != 0U) {
            cli_error("read failed at LBA %lu (%s, status 0x%04X)",
                    (unsigned long)(start_lba + done),
                    dos_err_name(ior.status), (unsigned int)ior.status);
            cli_progress_end(0);
            fclose(fp);
            return cli_fail();
        }
        nbytes = (size_t)ior.sectors_transferred * (size_t)vol.bps;
        if (fwrite(io_buf, 1U, nbytes, fp) != nbytes) {
            cli_error("cannot write to '%s'", out_path);
            cli_progress_end(0);
            fclose(fp);
            return cli_fail();
        }
        done += (uint32_t)ior.sectors_transferred;
        cli_progress_update((uint64_t)done * (uint64_t)vol.bps);
    }

    secs = cli_progress_end(done >= total);
    fclose(fp);
    {
        char szd[192];
        cli_progress_format_result(szd, sizeof(szd), (uint64_t)done * (uint64_t)vol.bps, secs);
        cli_info("Saved drive %c: (%s, %lu sectors) to %s",
                 (char)('A' + (char)unit), szd, (unsigned long)done, out_path);
    }
    return 0;
}

static int cmd_write_sector(
    olnk_client_t *cli,
    uint8_t unit,
    uint32_t start_lba,
    const char *in_path,
    bool verify
) {
    static uint8_t io_buf[OLNK_MAX_PAYLOAD_SIZE];
    remote_fat_vol_t vol;
    FILE *fp;
    size_t nread;
    uint16_t sec_cnt;
    olnk_sector_io_resp_t ior;

    if (!remote_fat_mount(cli, unit, &vol)) {
        return cli_fail();
    }
    fp = fopen(in_path, "rb");
    if (fp == NULL) {
        if (errno == ENOENT) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "local file not found: %s", in_path);
        } else {
            cli_error("cannot open '%s': %s", in_path, strerror(errno));
        }
        return cli_fail();
    }
    memset(io_buf, 0, sizeof(io_buf));
    nread = fread(io_buf, 1U, sizeof(io_buf), fp);
    fclose(fp);

    if (nread == 0U) {
        cli_error("input file '%s' is empty", in_path);
        return cli_fail();
    }
    sec_cnt = (uint16_t)((nread + (size_t)vol.bps - 1U) / (size_t)vol.bps);

    if (olnk_client_write_sectors_checked(
            cli, unit, vol.bpb.media_descriptor, start_lba, sec_cnt, vol.bps,
            io_buf, (uint32_t)sizeof(io_buf), verify, &ior) != OLNK_OK) {
        cli_error_code(CLI_EXIT_CONNECT, "lost contact with the server during WRITE_SECTORS");
        return cli_fail();
    }
    cli_info("WRITE_%s unit=%u (%c:) lba=%lu sectors=%u -> status=0x%04X (%s), transferred=%u",
           verify ? "VERIFY" : "SECTORS",
           (unsigned int)unit, (char)('A' + (char)unit),
           (unsigned long)start_lba, (unsigned int)sec_cnt,
           (unsigned int)ior.status, dos_err_name(ior.status),
           (unsigned int)ior.sectors_transferred);
    if ((ior.status & OLNK_DOS_STATUS_ERROR) != 0U) {
        cli_error("the server rejected the write (%s, status 0x%04X)",
                  dos_err_name(ior.status), (unsigned int)ior.status);
        return cli_fail();
    }
    return 0;
}

static uint32_t selftest_free_clusters(olnk_client_t *cli, remote_fat_vol_t *vol) {
    uint32_t n = 0UL;
    uint32_t c;
    vol->fat_cache_secs = 0U; /* other mounts changed the FAT behind this cache */
    for (c = 2UL; c <= vol->max_cluster; ++c) {
        uint16_t v = 0xFFFFU;
        if (remote_fat_next_cluster(cli, vol, (uint16_t)c, &v) && (v == 0U)) {
            n += 1UL;
        }
    }
    return n;
}

/* ---- Large-sector self-test backend: FAT12 volume with a configurable sector size ---- */
#define ST_BIG_IMG_BYTES (2000U * 1024U)

typedef struct {
    uint8_t *img;
    uint16_t bps;
    uint32_t total;
    olnk_dos_bpb_t bpb;
} st_big_ctx_t;

static uint8_t st_big_drive_count(void *ud) {
    (void)ud;
    return 1U;
}

static uint16_t st_big_get_info(uint8_t unit, olnk_drive_info_t *info, void *ud) {
    const st_big_ctx_t *c = (const st_big_ctx_t *)ud;
    (void)unit;
    memset(info, 0, sizeof(*info));
    info->present = true;
    info->ready = true;
    info->total_sectors = c->total;
    info->bpb = c->bpb;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t st_big_build_bpb(uint8_t unit, uint8_t md, olnk_dos_bpb_t *out, void *ud) {
    const st_big_ctx_t *c = (const st_big_ctx_t *)ud;
    (void)unit;
    (void)md;
    *out = c->bpb;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t st_big_read(uint8_t unit, uint32_t lba, uint16_t n, uint8_t *out,
                            uint16_t *xfer, void *ud) {
    const st_big_ctx_t *c = (const st_big_ctx_t *)ud;
    (void)unit;
    if (((uint32_t)lba + n) > c->total) {
        *xfer = 0U;
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_SECTOR_NOT_FOUND);
    }
    memcpy(out, &c->img[(size_t)lba * c->bps], (size_t)n * c->bps);
    *xfer = n;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t st_big_write(uint8_t unit, uint32_t lba, uint16_t n, const uint8_t *in,
                             uint16_t *xfer, bool verify, void *ud) {
    st_big_ctx_t *c = (st_big_ctx_t *)ud;
    (void)unit;
    (void)verify;
    if (((uint32_t)lba + n) > c->total) {
        *xfer = 0U;
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_SECTOR_NOT_FOUND);
    }
    memcpy(&c->img[(size_t)lba * c->bps], in, (size_t)n * c->bps);
    *xfer = n;
    return OLNK_DOS_STATUS_DONE;
}

/* Serves a FAT12 image (1 sector/cluster, 64 root entries) with `bps` bytes/sector and, if
 * bps is a supported size, runs ls / put / get / mkdir / rm over it. A BPB that reports an
 * unsupported bps must be refused by remote_fat_mount. Returns 0 on success. */
static int selftest_sector_size(uint16_t bps, bool supported, uint32_t file_size) {
    static uint8_t img[ST_BIG_IMG_BYTES];
    static uint8_t tx[ST_BIG_IMG_BYTES];
    static uint8_t rx[ST_BIG_IMG_BYTES];
    static olnk_server_t srv;
    static olnk_client_t cli;
    static cli_loopback_t lb;
    st_big_ctx_t ctx;
    olnk_storage_ops_t ops;
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_session_sync_resp_t sresp;
    olnk_map_config_resp_t mresp;
    remote_fat_vol_t vol;
    fat_dirent_t ent;
    uint32_t rx_size = 0UL;
    uint32_t spf;
    uint32_t i;
    uint16_t geo = (bps >= 128U) ? bps : 128U;

    memset(img, 0, sizeof(img));
    memset(&ctx, 0, sizeof(ctx));
    ctx.img = img;
    ctx.bps = geo;
    ctx.total = ST_BIG_IMG_BYTES / (uint32_t)geo;
    if (ctx.total > 4000UL) {
        ctx.total = 4000UL; /* stay FAT12 (< 4085 clusters) */
    }
    spf = ((ctx.total * 3UL) / 2UL + 3UL + geo - 1UL) / geo;
    ctx.bpb.bytes_per_sector = bps;
    ctx.bpb.sectors_per_cluster = 1U;
    ctx.bpb.reserved_sectors = 1U;
    ctx.bpb.num_fats = 2U;
    ctx.bpb.root_entries = 64U;
    ctx.bpb.total_sectors_16 = (uint16_t)ctx.total;
    ctx.bpb.media_descriptor = 0xF8U;
    ctx.bpb.sectors_per_fat = (uint16_t)spf;
    ctx.bpb.sectors_per_track = 17U;
    ctx.bpb.num_heads = 4U;
    if (supported) {
        for (i = 0U; i < 2U; ++i) {
            uint8_t *f = &img[(size_t)(1UL + i * spf) * geo];
            f[0] = 0xF8U;
            f[1] = 0xFFU;
            f[2] = 0xFFU;
        }
    }

    memset(&ops, 0, sizeof(ops));
    ops.drive_count = st_big_drive_count;
    ops.get_drive_info = st_big_get_info;
    ops.build_bpb = st_big_build_bpb;
    ops.read_sectors = st_big_read;
    ops.write_sectors = st_big_write;
    ops.user_data = &ctx;

    memset(&lb, 0, sizeof(lb));
    lb.srv = &srv;
    lb.cli_baud = 9600UL;
    lb.srv_baud = 9600UL;
    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = cli_st_srv_write;
    srv_tr.set_baud = cli_st_srv_set_baud;
    srv_tr.user_data = &lb;
    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = cli_st_cli_read;
    cli_tr.write = cli_st_cli_write;
    cli_tr.set_baud = cli_st_cli_set_baud;
    cli_tr.user_data = &lb;
    if ((olnk_server_init(&srv, srv_tr, ops) != OLNK_OK) ||
        (olnk_client_init(&cli, cli_tr) != OLNK_OK) ||
        (olnk_client_connect(&cli, 2U) != OLNK_OK) ||
        (olnk_client_session_sync(&cli, false, &sresp) != OLNK_OK) ||
        (olnk_client_map_config(&cli, 8U, 3U, &mresp) != OLNK_OK)) {
        fprintf(stderr, "openlnk self-test FAIL: bps %u setup\n", (unsigned int)bps);
        return 30;
    }

    if (!supported) {
        if (remote_fat_mount(&cli, 0U, &vol)) {
            fprintf(stderr, "openlnk self-test FAIL: bps %u mounted\n", (unsigned int)bps);
            return 31;
        }
        return 0;
    }

    for (i = 0U; i < file_size; ++i) {
        tx[i] = (uint8_t)((i * 31U + (i >> 8U) * 7U + 5U) & 0xFFU);
    }
    if ((cmd_mkdir(&cli, 0U, "SUBDIR") != 0) ||
        !fat_put_bytes(&cli, 0U, tx, file_size, "SUBDIR/BIG.BIN") ||
        !fat_put_bytes(&cli, 0U, tx, 100UL, "SMALL.BIN") ||
        (cmd_ls(&cli, 0U, "SUBDIR", false) != 0) ||
        (cmd_ls(&cli, 0U, "", false) != 0)) {
        fprintf(stderr, "openlnk self-test FAIL: bps %u mkdir/put/ls\n", (unsigned int)bps);
        return 32;
    }
    memset(rx, 0, file_size);
    if (!fat_get_bytes(&cli, 0U, "SUBDIR/BIG.BIN", rx, (uint32_t)sizeof(rx), &rx_size) ||
        (rx_size != file_size) || (memcmp(tx, rx, file_size) != 0)) {
        fprintf(stderr, "openlnk self-test FAIL: bps %u get byte-exact\n", (unsigned int)bps);
        return 33;
    }
    if ((cmd_rm(&cli, 0U, "SUBDIR/BIG.BIN") != 0) || (cmd_rm(&cli, 0U, "SUBDIR") != 0) ||
        (cmd_rm(&cli, 0U, "SMALL.BIN") != 0) || !remote_fat_mount(&cli, 0U, &vol) ||
        resolve_fat_path(&cli, &vol, "SUBDIR", &ent) ||
        (selftest_free_clusters(&cli, &vol) != (vol.max_cluster - 1UL))) {
        fprintf(stderr, "openlnk self-test FAIL: bps %u rm\n", (unsigned int)bps);
        return 34;
    }
    return 0;
}

static int run_self_test(void) {
    static uint8_t disk_img[OLNK_SECTOR_SIZE * 64U];
    static uint8_t wr_20k[OLNK_SECTOR_SIZE * 40U];
    static uint8_t rd_20k[OLNK_SECTOR_SIZE * 40U];
    static uint8_t fat_tx[1500];
    static uint8_t fat_rx[1500];
    static olnk_server_t srv;
    static olnk_client_t cli;
    static cli_loopback_t lb;

    olnk_mem_drive_t drv;
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    olnk_session_sync_resp_t sresp;
    olnk_map_config_resp_t mresp;
    olnk_get_drive_info_resp_t iresp;
    olnk_media_check_resp_t mcresp;
    olnk_build_bpb_resp_t bresp;
    olnk_sector_io_resp_t ior;
    olnk_generic_ioctl_mid_t mid;
    remote_fat_vol_t vol;
    fat_dirent_t ent;
    uint32_t rx_size = 0UL;
    uint16_t dos_st = 0U;
    size_t i;

    memset(&lb, 0, sizeof(lb));
    memset(disk_img, 0, sizeof(disk_img));
    olnk_fat_build_synthetic_vbr(disk_img, 64UL, 0xF8U, "OPENLNK_CLI", 0x20261127UL);
    olnk_mem_drive_init(&drv, disk_img, 64UL);

    lb.srv = &srv;
    lb.cli_baud = 9600UL;
    lb.srv_baud = 9600UL;

    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = cli_st_srv_write;
    srv_tr.set_baud = cli_st_srv_set_baud;
    srv_tr.user_data = &lb;

    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = cli_st_cli_read;
    cli_tr.write = cli_st_cli_write;
    cli_tr.set_baud = cli_st_cli_set_baud;
    cli_tr.user_data = &lb;

    if ((olnk_server_init(&srv, srv_tr, olnk_mem_drive_ops(&drv)) != OLNK_OK) ||
        (olnk_client_init(&cli, cli_tr) != OLNK_OK)) {
        return 1;
    }

    if ((olnk_client_connect(&cli, 2U) != OLNK_OK) ||
        (lb.cli_baud != 115200UL) || (lb.srv_baud != 115200UL)) {
        fprintf(stderr, "openlnk self-test FAIL: connect/baud\n");
        return 2;
    }
    if ((olnk_client_session_sync(&cli, false, &sresp) != OLNK_OK) ||
        (sresp.ready_flag != 1U) || (sresp.max_block_size != 8192U)) {
        fprintf(stderr, "openlnk self-test FAIL: session_sync\n");
        return 3;
    }
    if ((olnk_client_map_config(&cli, 8U, 3U, &mresp) != OLNK_OK) ||
        (mresp.server_drive_count != 1U) || (mresp.drive_map_resp[0] != 0U)) {
        fprintf(stderr, "openlnk self-test FAIL: map_config\n");
        return 4;
    }
    if ((olnk_client_get_drive_info(&cli, 0U, &iresp) != OLNK_OK) ||
        (strcmp(iresp.volume_label, "OPENLNK_CLI") != 0)) {
        fprintf(stderr, "openlnk self-test FAIL: get_drive_info\n");
        return 5;
    }
    if ((olnk_client_media_check(&cli, 0U, 0xF8U, &mcresp) != OLNK_OK) ||
        ((mcresp.status & OLNK_DOS_STATUS_ERROR) != 0U) ||
        (mcresp.media_status != OLNK_MEDIA_UNCHANGED)) {
        fprintf(stderr, "openlnk self-test FAIL: media_check\n");
        return 6;
    }
    if ((olnk_client_build_bpb(&cli, 0U, 0xF8U, &bresp) != OLNK_OK) ||
        (!bresp.has_bpb) || (bresp.bpb.bytes_per_sector != 512U) ||
        (bresp.bpb.total_sectors_16 != 64U)) {
        fprintf(stderr, "openlnk self-test FAIL: build_bpb\n");
        return 7;
    }
    if ((olnk_client_get_media_id(&cli, 0U, &dos_st, &mid) != OLNK_OK) ||
        ((dos_st & OLNK_DOS_STATUS_ERROR) != 0U) ||
        (mid.serial_number != 0x20261127UL)) {
        fprintf(stderr, "openlnk self-test FAIL: generic_ioctl get_mid\n");
        return 8;
    }

    for (i = 0U; i < sizeof(wr_20k); ++i) {
        wr_20k[i] = (uint8_t)((i * 53U + 17U) & 0xFFU);
    }
    if ((olnk_client_write_sectors_checked(
             &cli, 0U, 0xF8U, 10UL, 40U, 512U, wr_20k, (uint32_t)sizeof(wr_20k), true,
             &ior) != OLNK_OK) ||
        ((ior.status & OLNK_DOS_STATUS_ERROR) != 0U) ||
        (ior.sectors_transferred != 40U)) {
        fprintf(stderr, "openlnk self-test FAIL: 20 KiB write_verify\n");
        return 9;
    }
    if ((olnk_client_read_sectors(&cli, 0U, 0xF8U, 10UL, 40U, 512U, rd_20k, (uint32_t)sizeof(rd_20k), &ior) != OLNK_OK) ||
        ((ior.status & OLNK_DOS_STATUS_ERROR) != 0U) ||
        (ior.sectors_transferred != 40U) ||
        (memcmp(wr_20k, rd_20k, sizeof(wr_20k)) != 0)) {
        fprintf(stderr, "openlnk self-test FAIL: 20 KiB read_sectors\n");
        return 10;
    }
    if (olnk_client_keepalive(&cli) != OLNK_OK) {
        fprintf(stderr, "openlnk self-test FAIL: keepalive\n");
        return 11;
    }

    /* Re-format synthetic FAT12 disk (VBR + reserved FAT[0..1] in both FATs) */
    memset(disk_img, 0, sizeof(disk_img));
    olnk_fat_build_synthetic_vbr(disk_img, 64UL, 0xF8U, "OPENLNK_CLI", 0x20261127UL);
    /* FAT1 starts at LBA 1, FAT2 starts at LBA 10 (sectors_per_fat = 9) */
    disk_img[OLNK_SECTOR_SIZE * 1U + 0U] = 0xF8U;
    disk_img[OLNK_SECTOR_SIZE * 1U + 1U] = 0xFFU;
    disk_img[OLNK_SECTOR_SIZE * 1U + 2U] = 0xFFU;
    disk_img[OLNK_SECTOR_SIZE * 10U + 0U] = 0xF8U;
    disk_img[OLNK_SECTOR_SIZE * 10U + 1U] = 0xFFU;
    disk_img[OLNK_SECTOR_SIZE * 10U + 2U] = 0xFFU;
    olnk_mem_drive_init(&drv, disk_img, 64UL);

    if (cmd_mkdir(&cli, 0U, "SUBDIR") != 0) {
        fprintf(stderr, "openlnk self-test FAIL: mkdir SUBDIR\n");
        return 12;
    }
    for (i = 0U; i < sizeof(fat_tx); ++i) {
        fat_tx[i] = (uint8_t)((i * 37U + 91U) & 0xFFU);
    }
    if (!fat_put_bytes(&cli, 0U, fat_tx, (uint32_t)sizeof(fat_tx), "SUBDIR/TEST.BIN")) {
        fprintf(stderr, "openlnk self-test FAIL: put SUBDIR/TEST.BIN\n");
        return 13;
    }
    if (cmd_ls(&cli, 0U, "SUBDIR", false) != 0) {
        fprintf(stderr, "openlnk self-test FAIL: ls SUBDIR\n");
        return 14;
    }
    memset(fat_rx, 0, sizeof(fat_rx));
    if (!fat_get_bytes(&cli, 0U, "SUBDIR/TEST.BIN", fat_rx, (uint32_t)sizeof(fat_rx), &rx_size) ||
        (rx_size != (uint32_t)sizeof(fat_tx)) ||
        (memcmp(fat_tx, fat_rx, sizeof(fat_tx)) != 0)) {
        fprintf(stderr, "openlnk self-test FAIL: get SUBDIR/TEST.BIN byte-exact\n");
        return 15;
    }
    /* Verify overwrite with smaller payload & byte-exact readback */
    for (i = 0U; i < 200U; ++i) {
        fat_tx[i] = (uint8_t)((i * 19U + 5U) & 0xFFU);
    }
    if (!fat_put_bytes(&cli, 0U, fat_tx, 200UL, "SUBDIR/TEST.BIN")) {
        fprintf(stderr, "openlnk self-test FAIL: overwrite SUBDIR/TEST.BIN\n");
        return 15;
    }
    memset(fat_rx, 0, sizeof(fat_rx));
    if (!fat_get_bytes(&cli, 0U, "SUBDIR/TEST.BIN", fat_rx, (uint32_t)sizeof(fat_rx), &rx_size) ||
        (rx_size != 200UL) ||
        (memcmp(fat_tx, fat_rx, 200U) != 0)) {
        fprintf(stderr, "openlnk self-test FAIL: get overwritten SUBDIR/TEST.BIN\n");
        return 15;
    }
    /* Verify invalid 8.3 names are rejected */
    if (fat_put_bytes(&cli, 0U, fat_tx, 10UL, ".BAD") ||
        fat_put_bytes(&cli, 0U, fat_tx, 10UL, "TOOLONGNAME.TXT") ||
        fat_put_bytes(&cli, 0U, fat_tx, 10UL, "BAD*NAME.TXT") ||
        fat_put_bytes(&cli, 0U, fat_tx, 10UL, "A.B.C")) {
        fprintf(stderr, "openlnk self-test FAIL: invalid 8.3 name accepted\n");
        return 15;
    }
    /* put into a folder keeps the given name; an existing file needs force */
    {
        fat_mem_reader_t pr;
        char shown[64];
        pr.src = fat_tx;
        pr.size = 50UL;
        pr.pos = 0UL;
        if (!fat_put_impl(&cli, 0U, fat_put_mem_reader, &pr, 50UL, "SUBDIR/", "FOLD.BIN", false,
                          shown, sizeof(shown), NULL) || (strcmp(shown, "SUBDIR\\FOLD.BIN") != 0)) {
            fprintf(stderr, "openlnk self-test FAIL: put into folder\n");
            return 15;
        }
        pr.pos = 0UL;
        if (fat_put_impl(&cli, 0U, fat_put_mem_reader, &pr, 50UL, "SUBDIR", "FOLD.BIN", false,
                         NULL, 0U, NULL)) {
            fprintf(stderr, "openlnk self-test FAIL: put replaced an existing file without force\n");
            return 15;
        }
        cli_reset();
        pr.pos = 0UL;
        if (!fat_put_impl(&cli, 0U, fat_put_mem_reader, &pr, 50UL, "SUBDIR", "FOLD.BIN", true,
                          NULL, 0U, NULL) ||
            (cmd_rm(&cli, 0U, "SUBDIR/FOLD.BIN") != 0)) {
            fprintf(stderr, "openlnk self-test FAIL: forced put into folder\n");
            return 15;
        }
    }
    if (cmd_rm(&cli, 0U, "SUBDIR/TEST.BIN") != 0) {
        fprintf(stderr, "openlnk self-test FAIL: rm SUBDIR/TEST.BIN\n");
        return 16;
    }
    if (!remote_fat_mount(&cli, 0U, &vol) ||
        resolve_fat_path(&cli, &vol, "SUBDIR/TEST.BIN", &ent)) {
        fprintf(stderr, "openlnk self-test FAIL: deleted file still present\n");
        return 17;
    }
    if (cmd_rm(&cli, 0U, "SUBDIR") != 0) {
        fprintf(stderr, "openlnk self-test FAIL: rm SUBDIR\n");
        return 18;
    }

    /* Overwrite safety: a failed overwrite on a nearly full volume keeps the old file */
    {
        static uint8_t ow_tx[OLNK_SECTOR_SIZE * 64U];
        static uint8_t ow_rx[OLNK_SECTOR_SIZE * 64U];
        uint32_t csz;
        uint32_t c;
        uint32_t free_before;
        uint32_t free_now;

        if (!remote_fat_mount(&cli, 0U, &vol)) {
            return 19;
        }
        csz = (uint32_t)vol.bpb.sectors_per_cluster * (uint32_t)vol.bps;
        free_before = selftest_free_clusters(&cli, &vol);
        if ((free_before < 6UL) || ((free_before * csz) > sizeof(ow_tx))) {
            fprintf(stderr, "openlnk self-test FAIL: overwrite test geometry\n");
            return 19;
        }
        for (i = 0U; i < sizeof(ow_tx); ++i) {
            ow_tx[i] = (uint8_t)((i * 7U + 3U) & 0xFFU);
        }
        /* OLD.BIN: 2 clusters; FILL.BIN: leaves exactly 1 free cluster */
        if (!fat_put_bytes(&cli, 0U, ow_tx, 2UL * csz, "OLD.BIN") ||
            !fat_put_bytes(&cli, 0U, ow_tx, (free_before - 3UL) * csz, "FILL.BIN") ||
            (selftest_free_clusters(&cli, &vol) != 1UL)) {
            fprintf(stderr, "openlnk self-test FAIL: overwrite setup \n");
            return 19;
        }
        /* Larger replacement (4 clusters, only 1 + 0 free) must fail and leave OLD.BIN intact */
        for (c = 0U; c < 4UL * csz; ++c) {
            ow_rx[c] = (uint8_t)(0xA5U ^ (uint8_t)c);
        }
        if (fat_put_bytes(&cli, 0U, ow_rx, 4UL * csz, "OLD.BIN")) {
            fprintf(stderr, "openlnk self-test FAIL: overwrite on full volume succeeded\n");
            return 19;
        }
        memset(ow_rx, 0, sizeof(ow_rx));
        if (!fat_get_bytes(&cli, 0U, "OLD.BIN", ow_rx, (uint32_t)sizeof(ow_rx), &rx_size) ||
            (rx_size != 2UL * csz) || (memcmp(ow_tx, ow_rx, (size_t)rx_size) != 0) ||
            (selftest_free_clusters(&cli, &vol) != 1UL)) {
            fprintf(stderr, "openlnk self-test FAIL: failed overwrite damaged old file\n");
            return 19;
        }
        /* Successful 1-cluster overwrite: new content, old 2-cluster chain freed */
        for (c = 0U; c < csz; ++c) {
            ow_rx[c] = (uint8_t)(0x5AU ^ (uint8_t)c);
        }
        memcpy(ow_tx, ow_rx, csz);
        if (!fat_put_bytes(&cli, 0U, ow_tx, csz, "OLD.BIN")) {
            fprintf(stderr, "openlnk self-test FAIL: shrinking overwrite\n");
            return 19;
        }
        memset(ow_rx, 0, sizeof(ow_rx));
        free_now = selftest_free_clusters(&cli, &vol);
        if (!fat_get_bytes(&cli, 0U, "OLD.BIN", ow_rx, (uint32_t)sizeof(ow_rx), &rx_size) ||
            (rx_size != csz) || (memcmp(ow_tx, ow_rx, csz) != 0) || (free_now != 2UL)) {
            fprintf(stderr, "openlnk self-test FAIL: overwrite result/free clusters\n");
            return 19;
        }
    }

    /* Corrupt FAT chains must fail the download instead of returning a short file */
    {
        uint32_t csz;
        uint16_t start;
        uint32_t k;

        if ((cmd_rm(&cli, 0U, "FILL.BIN") != 0) || !remote_fat_mount(&cli, 0U, &vol)) {
            return 20;
        }
        csz = (uint32_t)vol.bpb.sectors_per_cluster * (uint32_t)vol.bps;
        if ((csz >= sizeof(fat_tx)) || (selftest_free_clusters(&cli, &vol) < 2UL) ||
            !fat_put_bytes(&cli, 0U, fat_tx, (uint32_t)sizeof(fat_tx), "CHAIN.BIN") ||
            !remote_fat_mount(&cli, 0U, &vol) ||
            !resolve_fat_path(&cli, &vol, "CHAIN.BIN", &ent)) {
            fprintf(stderr, "openlnk self-test FAIL: chain test setup\n");
            return 20;
        }
        start = ent.start_cluster;
        for (k = 0U; k < 4U; ++k) {
            /* end-of-chain, free, reserved/bad (FAT12 0xFF7) and out-of-range cluster */
            static const uint16_t bad_next[4] = {0x0FFFU, 0x0000U, 0x0FF7U, 0x0FF0U};
            if (!remote_fat_set_cluster(&cli, &vol, start, bad_next[k])) {
                return 20;
            }
            memset(fat_rx, 0, sizeof(fat_rx));
            if (fat_get_bytes(&cli, 0U, "CHAIN.BIN", fat_rx, (uint32_t)sizeof(fat_rx), &rx_size)) {
                fprintf(stderr, "openlnk self-test FAIL: truncated FAT chain %u accepted\n",
                        (unsigned int)k);
                return 20;
            }
        }
    }

    /* write capacity check: a request larger than the buffer is refused before sending */
    {
        uint32_t wr_before = cli.sectors_written_total;
        uint32_t rpc_before = cli.rpc_count;
        if ((olnk_client_write_sectors_checked(&cli, 0U, 0xF8U, 10UL, 2U, 512U, wr_20k, 512UL,
                                               false, &ior) != OLNK_ERR_BUFFER_OVERFLOW) ||
            (cli.sectors_written_total != wr_before) || (cli.rpc_count != rpc_before)) {
            fprintf(stderr, "openlnk self-test FAIL: write capacity check\n");
            return 21;
        }
    }

    /* Sector sizes other than 512: full round-trip (FAT12 entries straddle sectors at 1024) */
    {
        int rc = selftest_sector_size(1024U, true, 700000UL);
        if (rc == 0) {
            rc = selftest_sector_size(4096U, true, 300000UL);
        }
        if (rc == 0) {
            rc = selftest_sector_size(128U, true, 5000UL);
        }
        if (rc == 0) {
            rc = selftest_sector_size(1000U, false, 0UL); /* not a power of two */
        }
        if (rc == 0) {
            rc = selftest_sector_size(8192U, false, 0UL);
        }
        if (rc == 0) {
            rc = selftest_sector_size(64U, false, 0UL);
        }
        if (rc != 0) {
            return rc;
        }
    }

    if (cli_progress_self_test() != 0) {
        fprintf(stderr, "openlnk self-test FAIL: progress formatting\n");
        return 1;
    }
    if (view_self_test() != 0) {
        fprintf(stderr, "openlnk self-test FAIL: ls/info formatting\n");
        return 1;
    }
    if (cli_xfer_self_test() != 0) {
        fprintf(stderr, "openlnk self-test FAIL: get/put arguments\n");
        return 1;
    }
    if (cli_tree_self_test() != 0) {
        fprintf(stderr, "openlnk self-test FAIL: folder transfer helpers\n");
        return 1;
    }

    printf(
        "openlnk self-test PASSED (baud=%lu, rpcs=%lu, rd_sec=%lu, wr_sec=%lu, ka=%lu)\n",
        (unsigned long)lb.cli_baud,
        (unsigned long)cli.rpc_count,
        (unsigned long)cli.sectors_read_total,
        (unsigned long)cli.sectors_written_total,
        (unsigned long)cli.link.keepalives_ok
    );
    return 0;
}

/* Interactive shell state: current drive and a current directory per drive
 * (like DOS), stored without drive letter or leading backslash ("DOS\UTIL"). */
#define SHELL_PATH_MAX 128U
#define SHELL_MAX_DEPTH 16U

typedef struct {
    uint8_t unit;
    char cwd[OLNK_MAX_DRIVES][SHELL_PATH_MAX];
} shell_state_t;

/* Turns a shell argument into an absolute "X:\A\B" path: an optional drive
 * letter, then either an absolute path (leading '\' or '/') or one relative to
 * that drive's current directory; "." and ".." are resolved. */
static bool shell_resolve(const shell_state_t *sh, const char *arg, uint8_t *out_unit,
                          char *out, size_t cap) {
    char tmp[2U * SHELL_PATH_MAX];
    char comps[SHELL_MAX_DEPTH][13];
    size_t depth = 0U;
    size_t pos;
    size_t i;
    uint8_t unit = sh->unit;
    const char *rest;
    char *tok;
    bool absolute;

    {
        /* Absolute means a separator right after the optional drive ("/", "\\", "C:\\X"); split_drive()
         * strips it, so look before splitting. "C:X" stays relative to that drive's current folder. */
        const char *a = (arg != NULL) ? arg : "";
        const char *after = (isalpha((unsigned char)a[0]) && (a[1] == ':')) ? &a[2] : a;
        absolute = ((after[0] == '\\') || (after[0] == '/'));
        rest = split_drive(a, &unit);
    }

    if (unit >= OLNK_MAX_DRIVES) {
        return false;
    }
    if (absolute) {
        (void)snprintf(tmp, sizeof(tmp), "%s", rest);
    } else {
        (void)snprintf(tmp, sizeof(tmp), "%s\\%s", sh->cwd[unit], rest);
    }
    for (tok = strtok(tmp, "\\/"); tok != NULL; tok = strtok(NULL, "\\/")) {
        if (strcmp(tok, ".") == 0) {
            continue;
        }
        if (strcmp(tok, "..") == 0) {
            if (depth > 0U) {
                depth -= 1U;
            }
            continue;
        }
        if ((depth >= SHELL_MAX_DEPTH) || (strlen(tok) > 12U)) {
            return false;
        }
        (void)snprintf(comps[depth], sizeof(comps[depth]), "%s", tok);
        depth += 1U;
    }
    pos = (size_t)snprintf(out, cap, "%c:", (char)('A' + (char)unit));
    for (i = 0U; (i < depth) && (pos < cap); ++i) {
        pos += (size_t)snprintf(&out[pos], cap - pos, "\\%s", comps[i]);
    }
    if (depth == 0U) {
        (void)snprintf(&out[pos], (pos < cap) ? (cap - pos) : 0U, "\\");
    }
    *out_unit = unit;
    return pos < cap;
}

/* True if `path` ("X:\..." from shell_resolve) is an existing directory. */
static bool shell_is_dir(olnk_client_t *cli, uint8_t unit, const char *path) {
    remote_fat_vol_t vol;
    fat_dirent_t ent;
    const char *rest = split_drive(path, &unit);

    if (!remote_fat_mount(cli, unit, &vol)) {
        return false;
    }
    return resolve_fat_path(cli, &vol, rest, &ent) && ent.is_dir;
}

/* cd / "X:": change drive and/or directory if the target exists. */
static void shell_chdir(olnk_client_t *cli, shell_state_t *sh, const char *arg) {
    char full[SHELL_PATH_MAX + 4U];
    uint8_t unit = sh->unit;
    const char *rest;
    size_t len;

    if (!shell_resolve(sh, arg, &unit, full, sizeof(full))) {
        cli_error("invalid path: %s", arg);
        return;
    }
    if (!shell_is_dir(cli, unit, full)) {
        if (!cli_pending()) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "no such directory: %s", full);
        }
        return;
    }
    rest = &full[2];
    while (*rest == '\\') {
        ++rest;
    }
    len = strlen(rest);
    if (len >= sizeof(sh->cwd[unit])) {
        cli_error("path too long: %s", full);
        return;
    }
    memcpy(sh->cwd[unit], rest, len + 1U);
    sh->unit = unit;
}

#if !defined(_WIN32)
/* The shell reads stdin with read() into its own buffer instead of stdio.
 * select() only sees the kernel buffer, so a stdio read-ahead would hide
 * commands that arrived in one write (e.g. from a pipe that stays open). */
enum { SHELL_LINE_OK = 1, SHELL_LINE_EOF = 0, SHELL_LINE_LOST = -1, SHELL_LINE_INTR = 2 };
static char s_in_buf[512];
static size_t s_in_len;
static int s_in_eof;

static int shell_take_line(char *line, size_t size) {
    size_t n = 0U;
    size_t i;
    size_t lim = (s_in_len < (size - 1U)) ? s_in_len : (size - 1U);

    for (i = 0U; i < lim; i++) {
        if (s_in_buf[i] == '\n') {
            n = i + 1U;
            break;
        }
    }
    if (n == 0U) {
        if (s_in_len >= (size - 1U)) {
            n = size - 1U; /* over-long line: hand it over in pieces */
        } else if (s_in_eof && (s_in_len > 0U)) {
            n = s_in_len;  /* last line without newline */
        } else {
            return 0;
        }
    }
    memcpy(line, s_in_buf, n);
    line[n] = '\0';
    s_in_len -= n;
    memmove(s_in_buf, s_in_buf + n, s_in_len);
    return 1;
}

/* Returns SHELL_LINE_OK with a line, SHELL_LINE_INTR on Ctrl-C, SHELL_LINE_EOF (also on SIGTERM or
 * read error) or SHELL_LINE_LOST when the keepalive got no answer. */
static int shell_wait_line(olnk_client_t *cli, char *line, size_t size) {
    for (;;) {
        fd_set rfds;
        struct timeval tv;
        int rc;

        if (shell_take_line(line, size)) {
            return SHELL_LINE_OK;
        }
        if (g_terminate) {
            return SHELL_LINE_EOF;
        }
        if (g_stop_requested) {
            return SHELL_LINE_INTR; /* Ctrl-C at the prompt */
        }
        if (s_in_eof) {
            return SHELL_LINE_EOF;
        }
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        tv.tv_sec = 0;
        tv.tv_usec = 100000; /* 100 ms keepalive cadence while idle */
        rc = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
        if (rc > 0) {
            ssize_t r = read(STDIN_FILENO, s_in_buf + s_in_len, sizeof(s_in_buf) - s_in_len);
            if (r > 0) {
                s_in_len += (size_t)r;
            } else if ((r < 0) && ((errno == EINTR) || (errno == EAGAIN) || (errno == EWOULDBLOCK))) {
                continue;
            } else {
                s_in_eof = 1;
            }
            continue;
        }
        if ((rc < 0) && (errno != EINTR)) {
            return SHELL_LINE_EOF;
        }
        if (olnk_client_keepalive(cli) == OLNK_ERR_DISCONNECTED) {
            return SHELL_LINE_LOST;
        }
    }
}
#endif

static int cmd_shell(olnk_client_t *cli, uint8_t default_unit) {
    char line[256];
    static shell_state_t sh;
    char full[SHELL_PATH_MAX + 4U];
    char full2[SHELL_PATH_MAX + 4U];
    uint8_t u;
    int crc = 0;

    memset(&sh, 0, sizeof(sh));
    sh.unit = default_unit;
    cli_info("OpenLNK interactive shell (drive %c:, %lu bps). Type 'help' or 'quit'.",
             (char)('A' + (char)sh.unit),
             (unsigned long)olnk_baud_index_to_bps(cli->link.current_baud_idx));

    while (!g_terminate) {
        if (crc == (int)CLI_EXIT_CONNECT) {
            return crc; /* the connection is gone: nothing more to do */
        }
        g_stop_requested = 0; /* Ctrl-C ended the command before; the next one starts clean */
        /* The prompt is not data: keep stdout clean for `openlnk shell > out`. */
        fflush(stdout); /* results must reach a pipe reader before we wait for input */
        fprintf(stderr, "openlnk %c:\\%s> ", (char)('A' + (char)sh.unit), sh.cwd[sh.unit]);
        fflush(stderr);

        /* Poll stdin while keeping the MS-DOS server link alive with keepalives */
#if defined(_WIN32)
        {
            HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
            if ((hin != INVALID_HANDLE_VALUE) && (GetFileType(hin) == FILE_TYPE_CHAR)) {
                while (!g_stop_requested && !g_terminate) {
                    if (_kbhit() != 0) {
                        break;
                    }
                    Sleep(100UL);
                    if (olnk_client_keepalive(cli) == OLNK_ERR_DISCONNECTED) {
                        fputc('\n', stderr);
                        cli_error_code(CLI_EXIT_CONNECT, "connection lost (no answer to keepalive)");
                        cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
                        return (int)CLI_EXIT_CONNECT;
                    }
                }
            }
            if (g_terminate) {
                return 0;
            }
            if (g_stop_requested) { /* Ctrl-C at the prompt */
                fputc('\n', stderr);
                cli_hint("type 'quit' to leave the shell");
                continue;
            }
        }
#else
        {
            int wr = shell_wait_line(cli, line, sizeof(line));
            if (wr == SHELL_LINE_LOST) {
                fputc('\n', stderr);
                cli_error_code(CLI_EXIT_CONNECT, "connection lost (no answer to keepalive)");
                cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
                return (int)CLI_EXIT_CONNECT;
            }
            if (wr == SHELL_LINE_INTR) {
                fputc('\n', stderr);
                cli_hint("type 'quit' to leave the shell");
                continue;
            }
            if (wr != SHELL_LINE_OK) {
                return 0; /* EOF, read error or SIGTERM */
            }
        }
#endif

#if defined(_WIN32)
        if (fgets(line, (int)sizeof(line), stdin) == NULL) {
            break;
        }
#endif
        cli_reset();
        {
            char *cmd = strtok(line, " \t\r\n");
            char *arg1 = strtok(NULL, " \t\r\n");
            char *arg2 = strtok(NULL, " \t\r\n");
            if (cmd == NULL) {
                continue;
            }
            if ((strcmp(cmd, "quit") == 0) || (strcmp(cmd, "exit") == 0)) {
                break;
            } else if (strcmp(cmd, "help") == 0) {
                if (arg1 == NULL) {
                    client_help_print_shell_overview(stdout);
                } else if (!client_help_print_command(stdout, arg1, 1)) {
                    cli_error("unknown command '%s'", arg1);
                    cli_hint("type 'help' for the list of commands");
                }
            } else if (strcmp(cmd, "info") == 0) {
                if ((arg1 != NULL) && (strcmp(arg1, "--free") != 0)) {
                    cli_error("usage: info [--free]");
                } else {
                    crc = cmd_info(cli, arg1 != NULL);
                }
            } else if (isalpha((unsigned char)cmd[0]) && (cmd[1] == ':') && (cmd[2] == '\0')) {
                shell_chdir(cli, &sh, cmd);           /* "D:" switches drive, like DOS */
            } else if ((strcmp(cmd, "cd") == 0) || (strcmp(cmd, "chdir") == 0)) {
                if (arg1 != NULL) {
                    shell_chdir(cli, &sh, arg1);
                } else {
                    printf("%c:\\%s\n", (char)('A' + (char)sh.unit), sh.cwd[sh.unit]);
                }
            } else if (strcmp(cmd, "unit") == 0) {
                if ((arg1 != NULL) && parse_unit_spec(arg1, &u)) {
                    char drv[3];
                    drv[0] = (char)('A' + (char)u);
                    drv[1] = ':';
                    drv[2] = '\0';
                    shell_chdir(cli, &sh, drv);
                } else {
                    cli_error("usage: unit <A..Z | 0..25>");
                }
            } else if ((strcmp(cmd, "ls") == 0) || (strcmp(cmd, "dir") == 0)) {
                bool exact = false;
                const char *lpath = arg1;
                if ((lpath != NULL) && ((strcmp(lpath, "-l") == 0) || (strcmp(lpath, "--bytes") == 0))) {
                    exact = true;
                    lpath = arg2;
                }
                if (shell_resolve(&sh, lpath, &u, full, sizeof(full))) {
                    crc = cmd_ls(cli, u, full, exact);
                } else {
                    cli_error("invalid path: %s", (lpath != NULL) ? lpath : "");
                }
            } else if (strcmp(cmd, "cat") == 0) {
                if ((arg1 != NULL) && shell_resolve(&sh, arg1, &u, full, sizeof(full))) {
                    crc = cmd_get(cli, u, full, "-", false);
                    putchar('\n');
                } else {
                    cli_error("usage: cat <remote_path>");
                }
            } else if ((strcmp(cmd, "get") == 0) || (strcmp(cmd, "put") == 0)) {
                char *tok[8];
                int nt = 0;
                char *t;
                cli_xfer_args_t xa;
                const char *src = NULL;
                const char *dst = NULL;
                bool is_get = (strcmp(cmd, "get") == 0);

                if (arg1 != NULL) {
                    tok[nt++] = arg1;
                }
                if (arg2 != NULL) {
                    tok[nt++] = arg2;
                }
                while ((nt < 8) && ((t = strtok(NULL, " \t\r\n")) != NULL)) {
                    tok[nt++] = t;
                }
                cli_xfer_args_init(&xa, cmd, 1);
                crc = cli_xfer_parse_tokens(&xa, nt, tok);
                if (crc == 0) {
                    crc = cli_xfer_resolve(&xa, &src, &dst);
                }
                if (crc != 0) {
                    /* already reported */
                } else if (is_get) {
                    if (shell_resolve(&sh, src, &u, full, sizeof(full))) {
                        crc = xa.recursive ? cmd_get_tree(cli, u, full, dst, xa.force != 0)
                                           : cmd_get(cli, u, full, dst, xa.force != 0);
                    } else {
                        cli_error("invalid path: %s", src);
                    }
                } else if (dst == NULL) {
                    /* Into the current folder under the DOS name of the local file */
                    if (shell_resolve(&sh, "", &u, full2, sizeof(full2))) {
                        crc = xa.recursive ? cmd_put_tree(cli, u, src, NULL, full2, xa.force != 0)
                                           : cmd_put(cli, u, src, NULL, full2, xa.force != 0);
                    }
                } else if (shell_resolve(&sh, dst, &u, full2, sizeof(full2))) {
                    size_t dl = strlen(full2);
                    if (cli_xfer_ends_with_sep(dst) && (dl > 0U) && (full2[dl - 1U] != '\\') &&
                        ((dl + 1U) < sizeof(full2))) {
                        full2[dl] = '\\'; /* the user asked for a folder */
                        full2[dl + 1U] = '\0';
                    }
                    crc = xa.recursive ? cmd_put_tree(cli, u, src, full2, NULL, xa.force != 0)
                                       : cmd_put(cli, u, src, full2, NULL, xa.force != 0);
                } else {
                    cli_error("invalid path: %s", dst);
                }
            } else if (strcmp(cmd, "mkdir") == 0) {
                if ((arg1 != NULL) && shell_resolve(&sh, arg1, &u, full, sizeof(full))) {
                    crc = cmd_mkdir(cli, u, full);
                } else {
                    cli_error("usage: mkdir <remote_path>");
                }
            } else if (strcmp(cmd, "rm") == 0) {
                if ((arg1 != NULL) && shell_resolve(&sh, arg1, &u, full, sizeof(full))) {
                    crc = cmd_rm(cli, u, full);
                } else {
                    cli_error("usage: rm <remote_path>");
                }
            } else if (strcmp(cmd, "dump") == 0) {
                if (arg1 != NULL) {
                    uint32_t cnt = (arg2 != NULL) ? (uint32_t)strtoul(arg2, NULL, 10) : 0UL;
                    crc = cmd_dump(cli, sh.unit, arg1, 0UL, cnt);
                } else {
                    cli_error("usage: dump <local_img> [sector_count]");
                }
            } else if (strcmp(cmd, "ping") == 0) {
                olnk_status_t st = olnk_client_keepalive(cli);
                printf("Keepalive: %s (total=%lu)\n",
                       (st == OLNK_OK) ? "OK" : "TIMEOUT",
                       (unsigned long)cli->link.keepalives_ok);
            } else {
                cli_error("unknown command '%s'", cmd);
                cli_hint("type 'help' for the list of commands");
            }
        }
    }
    return 0;
}

/* =========================================================================
 * CLI Entrypoint
 * ========================================================================= */

/* True for options that take a value (used to tell "missing value" from "unknown option"). */
static bool option_needs_value(const char *arg) {
    static const char *const names[] = {
        "--port", "--pipe", "--peer-pipe", "--baud", "--unit", "--retries", "--pace-us",
        "-o", "--out", "--in", "--lba", "--start", "--count"
    };
    size_t k;
    for (k = 0U; k < (sizeof(names) / sizeof(names[0])); ++k) {
        if (strcmp(arg, names[k]) == 0) {
            return true;
        }
    }
    return false;
}

/* "<command> needs <what>" plus a hint to the command's own help. Returns CLI_EXIT_USAGE. */
static int command_needs(const char *command, const char *what) {
    cli_error_code(CLI_EXIT_USAGE, "%s needs %s", command, what);
    cli_hint("run 'openlnk %s --help' for usage", command);
    return (int)CLI_EXIT_USAGE;
}

/* Validates the command and its arguments before any port is opened.
 * Returns 0 or CLI_EXIT_USAGE (after printing the error). */
static int check_command_args(const char *command, const char *cmd_arg,
                              const char *in_path, const char *out_path) {
    if ((strcmp(command, "info") == 0) || (strcmp(command, "ls") == 0) ||
        (strcmp(command, "dir") == 0) || (strcmp(command, "shell") == 0)) {
        return 0;
    }
    if ((strcmp(command, "cat") == 0) || (strcmp(command, "mkdir") == 0) ||
        (strcmp(command, "rm") == 0)) {
        return (cmd_arg != NULL) ? 0 : command_needs(command, "a remote path");
    }
    if ((strcmp(command, "get") == 0) || (strcmp(command, "put") == 0)) {
        return 0; /* checked together with the other get/put arguments in main() */
    }
    if (strcmp(command, "dump") == 0) {
        return (out_path != NULL) ? 0 : command_needs(command, "an output file (-o <out.img>)");
    }
    if (strcmp(command, "write-sector") == 0) {
        return (in_path != NULL) ? 0 : command_needs(command, "an input file (--in <file>)");
    }
    return cli_usage_error("unknown command '%s'", command);
}

/* `openlnk <command> --help` / `openlnk help [command]`: prints help, never connects. */
static int command_help(const char *command) {
    if (command == NULL) {
        client_help_print_full(stdout);
        return 0;
    }
    if (!client_help_print_command(stdout, command, 0)) {
        return cli_usage_error("unknown command '%s'", command);
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *port_path = NULL;
    const char *pipe_prefix = NULL;
    bool peer_pipe = false;
    uint32_t max_baud = 115200UL;
    uint8_t max_baud_idx = (uint8_t)OLNK_BAUD_115200;
    uint16_t sync_retries = 25U;
    uint32_t pace_us = 0UL;
    bool force_echo = false;
    bool rx_echo = false;
    bool unit_explicit = false;
    uint8_t target_unit = 0U;
    const char *command = NULL;
    const char *cmd_arg = NULL;
    const char *cmd_arg2 = NULL;
    const char *out_path = NULL;
    const char *in_path = NULL;
    uint32_t start_lba = 0UL;
    uint32_t sector_count = 0UL;
    bool verify_write = false;
    bool force_overwrite = false;
    bool recursive = false;
    bool exact_bytes = false;
    bool force_free = false;
    bool opts_ended = false;
    const char *xfer_src = NULL;
    const char *xfer_dst = NULL;
    int i;

    cli_set_program("openlnk");
    if (argc < 2) {
        client_help_print_short_usage(stderr);
        return (int)CLI_EXIT_USAGE;
    }
    for (i = 1; i < argc; ++i) {
        if (!opts_ended && (strcmp(argv[i], "--") == 0)) {
            opts_ended = true; /* everything after it is a command or argument, even "-X" */
            continue;
        }
        if (opts_ended) {
            if (command == NULL) {
                command = argv[i];
            } else if (cmd_arg == NULL) {
                cmd_arg = argv[i];
            } else if (cmd_arg2 == NULL) {
                cmd_arg2 = argv[i];
            } else {
                return cli_usage_error("unexpected extra argument '%s'", argv[i]);
            }
            continue;
        }
        if (strcmp(argv[i], "--version") == 0) {
            cli_print_version();
            return 0;
        }
        if (strcmp(argv[i], "--self-test") == 0) {
            return run_self_test();
        }
        if ((strcmp(argv[i], "--help") == 0) || (strcmp(argv[i], "-h") == 0)) {
            return command_help(command);
        }
        {
            int common = cli_parse_common_option(argc, argv, &i);
            if (common == 1) {
                continue;
            }
            if (common != 0) {
                return common;
            }
        }
        if ((strcmp(argv[i], "--port") == 0) && ((i + 1) < argc)) {
            port_path = argv[++i];
        } else if ((strcmp(argv[i], "--pipe") == 0) && ((i + 1) < argc)) {
            pipe_prefix = argv[++i];
            peer_pipe = false;
        } else if ((strcmp(argv[i], "--peer-pipe") == 0) && ((i + 1) < argc)) {
            pipe_prefix = argv[++i];
            peer_pipe = true;
        } else if ((strcmp(argv[i], "--baud") == 0) && ((i + 1) < argc)) {
            max_baud = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (!olnk_bps_to_baud_index(max_baud, &max_baud_idx)) {
                cli_error_code(CLI_EXIT_USAGE, "unsupported baud rate %lu", (unsigned long)max_baud);
                cli_hint("use one of 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200");
                cli_hint("run 'openlnk --help' for usage");
                return (int)CLI_EXIT_USAGE;
            }
        } else if ((strcmp(argv[i], "--unit") == 0) && ((i + 1) < argc)) {
            const char *uspec = argv[++i];
            if (!parse_unit_spec(uspec, &target_unit)) {
                return cli_usage_error("invalid drive '%s' (use a letter like C or a number 0..25)", uspec);
            }
            unit_explicit = true;
        } else if ((strcmp(argv[i], "--retries") == 0) && ((i + 1) < argc)) {
            sync_retries = (uint16_t)strtoul(argv[++i], NULL, 10);
        } else if ((strcmp(argv[i], "--pace-us") == 0) && ((i + 1) < argc)) {
            pace_us = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--force-echo") == 0) {
            force_echo = true;
            rx_echo = true;
        } else if (((strcmp(argv[i], "-o") == 0) || (strcmp(argv[i], "--out") == 0)) && ((i + 1) < argc)) {
            if (out_path != NULL) {
                return cli_usage_error("option '%s' given more than once", argv[i]);
            }
            out_path = argv[++i];
        } else if ((strcmp(argv[i], "--in") == 0) && ((i + 1) < argc)) {
            in_path = argv[++i];
        } else if (((strcmp(argv[i], "--lba") == 0) || (strcmp(argv[i], "--start") == 0)) && ((i + 1) < argc)) {
            start_lba = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if ((strcmp(argv[i], "--count") == 0) && ((i + 1) < argc)) {
            sector_count = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--verify") == 0) {
            verify_write = true;
        } else if ((strcmp(argv[i], "-f") == 0) || (strcmp(argv[i], "--force") == 0)) {
            force_overwrite = true;
        } else if ((strcmp(argv[i], "-r") == 0) || (strcmp(argv[i], "--recursive") == 0)) {
            recursive = true;
        } else if (strcmp(argv[i], "--free") == 0) {
            force_free = true;
        } else if ((strcmp(argv[i], "-l") == 0) || (strcmp(argv[i], "--bytes") == 0)) {
            exact_bytes = true;
        } else if ((argv[i][0] == '-') && (argv[i][1] != '\0')) { /* a lone "-" is an argument (stdout) */
            if (option_needs_value(argv[i])) {
                return cli_usage_error("option '%s' needs a value", argv[i]);
            }
            return cli_usage_error("unknown option '%s'", argv[i]);
        } else if (command == NULL) {
            command = argv[i];
        } else if (cmd_arg == NULL) {
            cmd_arg = argv[i];
        } else if (cmd_arg2 == NULL) {
            cmd_arg2 = argv[i];
        } else {
            return cli_usage_error("unexpected extra argument '%s'", argv[i]);
        }
    }

    if ((command != NULL) && (strcmp(command, "help") == 0)) {
        if (cmd_arg2 != NULL) {
            return cli_usage_error("unexpected extra argument '%s'", cmd_arg2);
        }
        return command_help(cmd_arg);
    }
    if (command == NULL) {
        command = "info";
    }

    /* Check the command line completely before touching the port. */
    {
        int urc = check_command_args(command, cmd_arg, in_path, out_path);
        if (urc != 0) {
            return urc;
        }
    }
    if ((strcmp(command, "get") == 0) || (strcmp(command, "put") == 0)) {
        cli_xfer_args_t xa;
        int xrc;
        cli_xfer_args_init(&xa, command, 0);
        xa.force = force_overwrite ? 1 : 0;
        xa.recursive = recursive ? 1 : 0;
        xa.out = out_path;
        xa.in = in_path;
        if (cmd_arg != NULL) {
            xa.pos[xa.npos++] = cmd_arg;
        }
        if (cmd_arg2 != NULL) {
            xa.pos[xa.npos++] = cmd_arg2;
        }
        xrc = cli_xfer_resolve(&xa, &xfer_src, &xfer_dst);
        if (xrc != 0) {
            return xrc;
        }
    } else if (force_overwrite || recursive) {
        cli_error_code(CLI_EXIT_USAGE, "option -%c/--%s only applies to get and put", force_overwrite ? 'f' : 'r',
                       force_overwrite ? "force" : "recursive");
        cli_hint("run 'openlnk --help' for usage");
        return (int)CLI_EXIT_USAGE;
    }
    if (force_free && (strcmp(command, "info") != 0)) {
        cli_error_code(CLI_EXIT_USAGE, "option --free only applies to info");
        cli_hint("run 'openlnk --help' for usage");
        return (int)CLI_EXIT_USAGE;
    }
    if (exact_bytes && (strcmp(command, "ls") != 0) && (strcmp(command, "dir") != 0)) {
        cli_error_code(CLI_EXIT_USAGE, "option -l/--bytes only applies to ls");
        cli_hint("run 'openlnk --help' for usage");
        return (int)CLI_EXIT_USAGE;
    }
    if ((port_path == NULL) && (pipe_prefix == NULL)) {
        return cli_usage_error("no serial port given (use --port <device>)");
    }
    if (pipe_prefix != NULL) {
        (void)snprintf(g_link_desc, sizeof(g_link_desc), "pipe %s", pipe_prefix);
    } else {
        (void)snprintf(g_link_desc, sizeof(g_link_desc), "%s", port_path);
    }

    {
        static olnk_client_t cli;
        desktop_hal_t hal;
        olnk_transport_t tr;
        olnk_session_sync_resp_t sresp;
        olnk_map_config_resp_t mresp;
        int rc = 0;

        desktop_hal_init(&hal, pace_us);
        hal.retry_eintr = true;

        if (pipe_prefix != NULL) {
            if (!desktop_hal_open_pipe(&hal, pipe_prefix, peer_pipe)) {
                return cli_fail();
            }
        } else {
            if (!desktop_hal_open_serial(&hal, port_path)) {
                return cli_fail();
            }
        }

        tr = desktop_hal_transport(&hal);

        (void)olnk_client_init(&cli, tr);
        cli.link.max_baud_idx = max_baud_idx;
        cli.link.local_requires_echo = rx_echo;

        install_signal_handlers();
        client_fat_set_stop_check(tree_stop_check);

        cli_verbose("Connecting on %s at up to %lu baud...",
                    (port_path != NULL) ? port_path : pipe_prefix,
                    (unsigned long)olnk_baud_index_to_bps(max_baud_idx));
        cli_debug("Sync retries: %u", (unsigned int)sync_retries);

        if (olnk_client_connect(&cli, sync_retries) != OLNK_OK) {
            cli_error_code(CLI_EXIT_CONNECT, "no answer from the other computer");
            cli_hint("is opensvr (or INTERSVR on the DOS PC) running there and the null-modem cable connected? "
                     "Both sides need the same port settings.");
            desktop_hal_close(&hal);
            return (int)CLI_EXIT_CONNECT;
        }
        if (force_echo) {
            cli.link.peer_echo_forced = true;
        }

        if (olnk_client_session_sync(&cli, false, &sresp) != OLNK_OK) {
            cli_error_code(CLI_EXIT_CONNECT, "the server stopped answering while the connection was being set up");
            cli_hint("restart opensvr (or INTERSVR) and try again");
            desktop_hal_close(&hal);
            return (int)CLI_EXIT_CONNECT;
        }
        if (olnk_client_map_config(&cli, 8U, 3U, &mresp) != OLNK_OK) {
            cli_error_code(CLI_EXIT_CONNECT, "the server stopped answering while the connection was being set up");
            cli_hint("restart opensvr (or INTERSVR) and try again");
            desktop_hal_close(&hal);
            return (int)CLI_EXIT_CONNECT;
        }

        if (!unit_explicit) {
            if (!select_default_unit(&cli, &target_unit)) {
                target_unit = 0U;
            }
        }

        cli_reset();
        if (strcmp(command, "info") == 0) {
            rc = cmd_info(&cli, force_free);
        } else if ((strcmp(command, "ls") == 0) || (strcmp(command, "dir") == 0)) {
            rc = cmd_ls(&cli, target_unit, cmd_arg, exact_bytes);
        } else if (strcmp(command, "cat") == 0) {
            rc = cmd_get(&cli, target_unit, cmd_arg, "-", false);
        } else if (strcmp(command, "get") == 0) {
            rc = recursive ? cmd_get_tree(&cli, target_unit, xfer_src, xfer_dst, force_overwrite)
                           : cmd_get(&cli, target_unit, xfer_src, xfer_dst, force_overwrite);
        } else if (strcmp(command, "put") == 0) {
            rc = recursive ? cmd_put_tree(&cli, target_unit, xfer_src, xfer_dst, NULL, force_overwrite)
                           : cmd_put(&cli, target_unit, xfer_src, xfer_dst, NULL, force_overwrite);
        } else if (strcmp(command, "mkdir") == 0) {
            rc = cmd_mkdir(&cli, target_unit, cmd_arg);
        } else if (strcmp(command, "rm") == 0) {
            rc = cmd_rm(&cli, target_unit, cmd_arg);
        } else if (strcmp(command, "dump") == 0) {
            rc = cmd_dump(&cli, target_unit, out_path, start_lba, sector_count);
        } else if (strcmp(command, "write-sector") == 0) {
            rc = cmd_write_sector(&cli, target_unit, start_lba, in_path, verify_write);
        } else {
            rc = cmd_shell(&cli, target_unit);
        }

        desktop_hal_close(&hal);
        return rc;
    }
}
