/* cleanroom/desktop/main_server.c
 *
 * Clean-room MS-DOS 6.22 INTERSVR-compatible server CLI (opensvr) built on
 * libopenlnk (zero-alloc C99 core).
 *
 * Supports:
 *   --version              Print version info
 *   --self-test            Full in-memory loopback verification (Sync, Baud, RPCs, 16 KiB I/O)
 *   --port <tty/pty>       POSIX termios raw 8N1 serial transport (macOS/Linux)
 *   --pipe <prefix>        86Box Named-Pipe (.in/.out) FIFO transport (macOS/Linux)
 *   --image <path>         Attach RAW FAT12/FAT16 or Fixed-Size VHD image (auto unit)
 *   --drive <L>:<path>     Attach image to explicit server drive letter A..Z
 *   --lpt1 <path|->        Attach virtual LPT1 printer spooler (file append or stdout)
 *   --lpt2 <path|->        Attach virtual LPT2 printer spooler (file append or stdout)
 *   --lpt3 <path|->        Attach virtual LPT3 printer spooler (file append or stdout)
 *   --baud <rate>          Maximum negotiated baud rate (1200..115200, default 115200)
 *   --read-only            Expose all drives read-only (returns 0x8100 on writes)
 *   --burst                Allow Burst (no-echo) RX mode (default: Echo-Paced RX)
 *   --pace-us <us>         Optional TX pacing delay per byte in --pipe mode
 *   -q / --quiet, -v / --verbose (-vv), --color=<when>   Message verbosity and color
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

#include "openlnk/openlnk.h"
#include "openlnk/fxb.h"
#include "openlnk/server.h"
#include "openlnk/storage.h"
#include "openlnk/version.h"
#include "vfat_dir.h"
#include "cli_out.h"
#include "cli_progress.h"
#include "server_help.h"
#include "server_status.h"

#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
#include "fxb_embedded.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <signal.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Cross-Platform Raw / Fixed-VHD File Storage Backend
 * ========================================================================= */

typedef struct {
    FILE *fp;
    vfat_dir_drive_t *vfat;
    char path[512];
    uint64_t data_bytes;
    uint32_t sector_size; /* BPB bytes/sector (512 unless superfloppy with other bps) */
    uint32_t raw_sectors;
    uint32_t partition_lba;
    uint32_t volume_sectors;
    olnk_drive_info_t info;
    bool present;
    bool write_protected;
    char detail[200];    /* technical details, shown with -v */
} file_drive_slot_t;

typedef struct {
    file_drive_slot_t slots[OLNK_MAX_DRIVES];
    uint8_t drive_count;
} file_drive_set_t;

/* =========================================================================
 * Virtual LPT Printer Spooler Backend (File Append or stdout)
 * ========================================================================= */

typedef struct {
    FILE *fp;
    bool present;
    bool is_stdout;
    char path[256];
} file_printer_port_t;

typedef struct {
    file_printer_port_t ports[OLNK_MAX_LPTS];
} file_printer_set_t;

static bool file_printer_attach(file_printer_set_t *set, uint8_t lpt_index, const char *path) {
    file_printer_port_t *port;
    if ((set == NULL) || (lpt_index >= OLNK_MAX_LPTS) || (path == NULL) || (path[0] == '\0')) {
        return false;
    }
    port = &set->ports[lpt_index];
    if (port->fp != NULL) {
        if (!port->is_stdout) {
            (void)fclose(port->fp);
        }
        port->fp = NULL;
    }
    if (strcmp(path, "-") == 0) {
        port->fp = stdout;
        port->is_stdout = true;
        port->present = true;
        (void)snprintf(port->path, sizeof(port->path), "standard output");
        return true;
    }
    port->fp = fopen(path, "ab");
    if (port->fp == NULL) {
        cli_error("cannot open LPT%u spool file '%s': %s",
                  (unsigned int)(lpt_index + 1U), path, strerror(errno));
        port->present = false;
        return false;
    }
    port->is_stdout = false;
    port->present = true;
    (void)snprintf(port->path, sizeof(port->path), "%s", path);
    return true;
}

static void file_printer_set_close(file_printer_set_t *set) {
    size_t i;
    if (set == NULL) {
        return;
    }
    for (i = 0U; i < OLNK_MAX_LPTS; ++i) {
        if (set->ports[i].fp != NULL) {
            (void)fflush(set->ports[i].fp);
            if (!set->ports[i].is_stdout) {
                (void)fclose(set->ports[i].fp);
            }
            set->ports[i].fp = NULL;
        }
        set->ports[i].present = false;
        set->ports[i].is_stdout = false;
    }
}

static bool file_printer_is_present(uint8_t lpt_index, void *user_data) {
    const file_printer_set_t *set = (const file_printer_set_t *)user_data;
    return (set != NULL) && (lpt_index < OLNK_MAX_LPTS) && set->ports[lpt_index].present;
}

static uint16_t file_printer_write(
    uint8_t lpt_index,
    const uint8_t *data,
    uint16_t len,
    uint16_t *out_written,
    void *user_data
) {
    file_printer_set_t *set = (file_printer_set_t *)user_data;
    file_printer_port_t *port;
    size_t nw;

    if (out_written != NULL) {
        *out_written = 0U;
    }
    if ((set == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !set->ports[lpt_index].present) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    port = &set->ports[lpt_index];
    if (port->fp == NULL) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_DRIVE_NOT_READY);
    }
    if ((len == 0U) || (data == NULL)) {
        return OLNK_DOS_STATUS_DONE;
    }
    nw = fwrite(data, 1U, (size_t)len, port->fp);
    (void)fflush(port->fp);
    if (out_written != NULL) {
        *out_written = (uint16_t)nw;
    }
    if (nw != (size_t)len) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT);
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t file_printer_get_status(
    uint8_t lpt_index,
    uint8_t *out_bios_status,
    void *user_data
) {
    const file_printer_set_t *set = (const file_printer_set_t *)user_data;
    if ((set == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !set->ports[lpt_index].present) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (out_bios_status != NULL) {
        *out_bios_status = 0x90U; /* Selected + Not Busy */
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t file_printer_open(uint8_t lpt_index, void *user_data) {
    const file_printer_set_t *set = (const file_printer_set_t *)user_data;
    if ((set == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !set->ports[lpt_index].present) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t file_printer_flush_or_close(uint8_t lpt_index, void *user_data) {
    file_printer_set_t *set = (file_printer_set_t *)user_data;
    if ((set == NULL) || (lpt_index >= OLNK_MAX_LPTS) || !set->ports[lpt_index].present) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (set->ports[lpt_index].fp != NULL) {
        (void)fflush(set->ports[lpt_index].fp);
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t file_printer_bios_init(
    uint8_t lpt_index,
    uint8_t *out_bios_status,
    void *user_data
) {
    uint16_t st = file_printer_flush_or_close(lpt_index, user_data);
    if (((st & OLNK_DOS_STATUS_ERROR) == 0U) && (out_bios_status != NULL)) {
        *out_bios_status = 0x90U;
    }
    return st;
}

static olnk_printer_t file_printer_set_ops(file_printer_set_t *set) {
    olnk_printer_t p;
    memset(&p, 0, sizeof(p));
    p.is_present = file_printer_is_present;
    p.write = file_printer_write;
    p.get_status = file_printer_get_status;
    p.open = file_printer_open;
    p.close = file_printer_flush_or_close;
    p.flush = file_printer_flush_or_close;
    p.bios_init = file_printer_bios_init;
    p.user_data = set;
    return p;
}

static bool file_seek_sector(FILE *fp, uint32_t phys_lba, uint32_t sector_size) {
    uint64_t byte_off = (uint64_t)phys_lba * (uint64_t)sector_size;
#if !defined(_WIN32)
    return fseeko(fp, (off_t)byte_off, SEEK_SET) == 0;
#else
    return _fseeki64(fp, (__int64)byte_off, SEEK_SET) == 0;
#endif
}

static uint64_t file_get_size(FILE *fp) {
#if !defined(_WIN32)
    off_t sz;
    if (fseeko(fp, 0, SEEK_END) != 0) {
        return 0ULL;
    }
    sz = ftello(fp);
    return (sz > 0) ? (uint64_t)sz : 0ULL;
#else
    __int64 sz;
    if (_fseeki64(fp, 0LL, SEEK_END) != 0) {
        return 0ULL;
    }
    sz = _ftelli64(fp);
    return (sz > 0LL) ? (uint64_t)sz : 0ULL;
#endif
}

/* Re-reads the boot sector into a candidate and commits it to the slot only on success.
 * keep_geometry: leave the slot untouched if the sector size would change, so a write that
 * rewrites sector 0 cannot change the frame layout of the request still in flight. */
static bool file_drive_refresh_vbr(file_drive_slot_t *slot, bool keep_geometry) {
    file_drive_slot_t cand;
    uint8_t sec0[OLNK_SECTOR_SIZE];
    uint8_t vbr[OLNK_SECTOR_SIZE];
    olnk_drive_info_t probe;
    uint32_t part_lba = 0UL;
    uint32_t part_sec = 0UL;

    if ((slot == NULL) || (slot->fp == NULL) || (slot->data_bytes < OLNK_SECTOR_SIZE)) {
        return false;
    }
    cand = *slot;

    /* Sector 0 (first 512 bytes) is probed in 512-byte units. */
    if (!file_seek_sector(cand.fp, 0UL, OLNK_SECTOR_SIZE) ||
        (fread(sec0, 1U, OLNK_SECTOR_SIZE, cand.fp) != OLNK_SECTOR_SIZE)) {
        return false;
    }

    cand.sector_size = OLNK_SECTOR_SIZE;
    cand.raw_sectors = (uint32_t)(cand.data_bytes / OLNK_SECTOR_SIZE);
    cand.partition_lba = 0UL;
    cand.volume_sectors = cand.raw_sectors;
    memcpy(vbr, sec0, OLNK_SECTOR_SIZE);

    if (olnk_fat_parse_vbr(sec0, &probe) && (probe.bpb.bytes_per_sector != OLNK_SECTOR_SIZE)) {
        /* Superfloppy with a non-512 BPB sector size: the whole image is in BPB sectors. */
        cand.sector_size = probe.bpb.bytes_per_sector;
        cand.raw_sectors = (uint32_t)(cand.data_bytes / cand.sector_size);
        cand.volume_sectors = cand.raw_sectors;
    } else if (olnk_mbr_find_fat_partition(sec0, &part_lba, &part_sec)) {
        /* MBR partition LBAs are 512-byte units; only 512-byte-sector volumes are supported there. */
        if ((part_lba < cand.raw_sectors) &&
            ((part_lba + part_sec) <= cand.raw_sectors)) {
            if (file_seek_sector(cand.fp, part_lba, OLNK_SECTOR_SIZE) &&
                (fread(vbr, 1U, OLNK_SECTOR_SIZE, cand.fp) == OLNK_SECTOR_SIZE)) {
                if (olnk_fat_parse_vbr(vbr, &probe) &&
                    (probe.bpb.bytes_per_sector != OLNK_SECTOR_SIZE)) {
                    cli_error("MBR-partitioned image with %u-byte sectors is not supported",
                        (unsigned int)probe.bpb.bytes_per_sector
                    );
                    return false;
                }
                cand.partition_lba = part_lba;
                cand.volume_sectors = part_sec;
            }
        }
    }

    if (!olnk_fat_parse_vbr(vbr, &cand.info)) {
        memset(&cand.info, 0, sizeof(cand.info));
        cand.info.bpb.bytes_per_sector = OLNK_SECTOR_SIZE;
        cand.info.bpb.sectors_per_cluster = 1U;
        cand.info.bpb.reserved_sectors = 1U;
        cand.info.bpb.num_fats = 2U;
        cand.info.bpb.root_entries = 224U;
        if (cand.volume_sectors <= 65535UL) {
            cand.info.bpb.total_sectors_16 = (uint16_t)cand.volume_sectors;
        } else {
            cand.info.bpb.total_sectors_32 = cand.volume_sectors;
        }
        cand.info.bpb.media_descriptor = 0xF8U;
        cand.info.bpb.sectors_per_fat = 9U;
        cand.info.bpb.sectors_per_track = 17U;
        cand.info.bpb.num_heads = 4U;
        cand.info.total_sectors = cand.volume_sectors;
        cand.info.drive_attrs = OLNK_DRIVE_ATTR_DEFAULT;
        cand.info.present = true;
        cand.info.ready = true;
        memcpy(cand.info.volume_label, "OPENLNK    ", 12U);
        memcpy(cand.info.filesystem_type, "FAT16   ", 9U);
    }

    if (cand.info.total_sectors > cand.volume_sectors) {
        cand.info.total_sectors = cand.volume_sectors;
    }
    cand.info.write_protected = cand.write_protected;
    if (keep_geometry && (cand.sector_size != slot->sector_size)) {
        return false;
    }
    *slot = cand;
    return true;
}

static bool file_drive_attach(
    file_drive_set_t *set,
    uint8_t unit,
    const char *path,
    bool read_only
) {
    file_drive_slot_t *slot;
    uint64_t fsize;
    uint8_t tail[OLNK_SECTOR_SIZE];
    bool is_vhd = false;
    char trim_lbl[12];
    char fs_name[9];

    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES) || (path == NULL)) {
        return false;
    }
    slot = &set->slots[unit];
    memset(slot, 0, sizeof(*slot));

    slot->write_protected = read_only;
    if (!read_only) {
        slot->fp = fopen(path, "r+b");
        if (slot->fp == NULL) {
            slot->fp = fopen(path, "rb");
            slot->write_protected = true;
        }
    } else {
        slot->fp = fopen(path, "rb");
    }

    if (slot->fp == NULL) {
        if (errno == ENOENT) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "image file not found: %s", path);
        } else {
            cli_error("cannot open image '%s': %s", path, strerror(errno));
        }
        return false;
    }

    fsize = file_get_size(slot->fp);
    if (fsize < (uint64_t)OLNK_SECTOR_SIZE) {
        cli_error("image '%s' is smaller than 512 bytes, so it is not a disk image", path);
        fclose(slot->fp);
        slot->fp = NULL;
        return false;
    }

    /* Strip Fixed-Size VHD 512-byte "conectix" footer if present */
    if ((fsize >= 1024ULL) && ((fsize % OLNK_SECTOR_SIZE) == 0ULL)) {
        uint32_t last_sec = (uint32_t)((fsize / OLNK_SECTOR_SIZE) - 1ULL);
        if (file_seek_sector(slot->fp, last_sec, OLNK_SECTOR_SIZE) &&
            (fread(tail, 1U, OLNK_SECTOR_SIZE, slot->fp) == OLNK_SECTOR_SIZE) &&
            olnk_vhd_has_fixed_footer(tail)) {
            fsize -= OLNK_SECTOR_SIZE;
            is_vhd = true;
        }
    }

    slot->data_bytes = fsize;
    if (!file_drive_refresh_vbr(slot, false)) {
        cli_error("could not read the boot sector of '%s'; it must be a FAT12 or FAT16 disk image", path);
        fclose(slot->fp);
        slot->fp = NULL;
        return false;
    }

    slot->present = true;
    snprintf(slot->path, sizeof(slot->path), "%s", path);
    if ((uint8_t)(unit + 1U) > set->drive_count) {
        set->drive_count = (uint8_t)(unit + 1U);
    }

    olnk_label_trim_copy(trim_lbl, sizeof(trim_lbl), slot->info.volume_label, 11U);
    memcpy(fs_name, slot->info.filesystem_type, 8U);
    fs_name[8] = '\0';
    (void)snprintf(slot->detail, sizeof(slot->detail),
                   "%s image, file system %s, label '%s', serial %08lX, %lu sectors",
                   is_vhd ? "VHD" : "raw", fs_name, trim_lbl,
                   (unsigned long)slot->info.volume_serial, (unsigned long)slot->volume_sectors);
    return true;
}

static bool file_drive_path_is_dir(const char *path);

static bool file_drive_attach_dir(
    file_drive_set_t *set,
    uint8_t unit,
    const char *dir_path,
    bool read_only,
    const char *volume_label
) {
    file_drive_slot_t *slot;
    vfat_dir_drive_t *vfat;
    olnk_drive_info_t info;
    char trim_lbl[12];

    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES) || (dir_path == NULL)) {
        return false;
    }

    if (!file_drive_path_is_dir(dir_path)) {
        FILE *probe = fopen(dir_path, "rb");
        if (probe != NULL) {
            fclose(probe);
            cli_error("not a folder: %s", dir_path);
        } else if (errno == ENOENT) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "folder not found: %s", dir_path);
        } else {
            cli_error("cannot open folder '%s': %s", dir_path, strerror(errno));
        }
        return false;
    }
    vfat = vfat_dir_open(dir_path, read_only, volume_label);
    if (vfat == NULL) {
        return false;
    }

    slot = &set->slots[unit];
    memset(slot, 0, sizeof(*slot));
    slot->vfat = vfat;
    slot->present = true;
    slot->write_protected = read_only;
    snprintf(slot->path, sizeof(slot->path), "%s", dir_path);
    (void)vfat_dir_get_info(vfat, &info);
    slot->info = info;
    slot->volume_sectors = info.total_sectors;

    if ((uint8_t)(unit + 1U) > set->drive_count) {
        set->drive_count = (uint8_t)(unit + 1U);
    }

    olnk_label_trim_copy(trim_lbl, sizeof(trim_lbl), info.volume_label, 11U);
    (void)snprintf(slot->detail, sizeof(slot->detail),
                   "folder, file system FAT16, label '%s', serial %08lX, %lu sectors",
                   trim_lbl, (unsigned long)info.volume_serial, (unsigned long)info.total_sectors);
    return true;
}

static bool file_drive_path_is_dir(const char *path) {
#if !defined(_WIN32)
    struct stat st;
    return (path != NULL) && (stat(path, &st) == 0) && S_ISDIR(st.st_mode);
#else
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if ((path == NULL) || (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad))) {
        return false;
    }
    return (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0UL;
#endif
}

static void file_drive_set_close(file_drive_set_t *set) {
    uint8_t i;
    for (i = 0U; i < OLNK_MAX_DRIVES; ++i) {
        if (set->slots[i].vfat != NULL) {
            vfat_dir_close(set->slots[i].vfat);
            set->slots[i].vfat = NULL;
        }
        if (set->slots[i].fp != NULL) {
            fflush(set->slots[i].fp);
            fclose(set->slots[i].fp);
            set->slots[i].fp = NULL;
        }
    }
}

static uint8_t fset_drive_count(void *ud) {
    const file_drive_set_t *set = (const file_drive_set_t *)ud;
    return (set != NULL) ? set->drive_count : 0U;
}

static uint16_t fset_get_info(uint8_t unit, olnk_drive_info_t *out, void *ud) {
    file_drive_set_t *set = (file_drive_set_t *)ud;
    if ((set == NULL) || (out == NULL) || (unit >= OLNK_MAX_DRIVES) || (!set->slots[unit].present)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (set->slots[unit].vfat != NULL) {
        return vfat_dir_get_info(set->slots[unit].vfat, out);
    }
    *out = set->slots[unit].info;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t fset_media_check(
    uint8_t unit,
    uint8_t media_desc,
    uint8_t *out_ms,
    olnk_drive_info_t *out_info,
    void *ud
) {
    file_drive_set_t *set = (file_drive_set_t *)ud;
    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES) || (!set->slots[unit].present)) {
        *out_ms = (uint8_t)OLNK_MEDIA_UNSURE;
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (set->slots[unit].vfat != NULL) {
        return vfat_dir_media_check(set->slots[unit].vfat, media_desc, out_ms, out_info);
    }
    *out_info = set->slots[unit].info;
    *out_ms = (uint8_t)OLNK_MEDIA_UNCHANGED;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t fset_build_bpb(
    uint8_t unit,
    uint8_t media_desc,
    olnk_dos_bpb_t *out_bpb,
    void *ud
) {
    file_drive_set_t *set = (file_drive_set_t *)ud;
    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES) || (!set->slots[unit].present)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (set->slots[unit].vfat != NULL) {
        return vfat_dir_build_bpb(set->slots[unit].vfat, media_desc, out_bpb);
    }
    (void)file_drive_refresh_vbr(&set->slots[unit], false);
    *out_bpb = set->slots[unit].info.bpb;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t fset_read_sectors(
    uint8_t unit,
    uint32_t start_lba,
    uint16_t sector_count,
    uint8_t *out_buf,
    uint16_t *out_xfer,
    void *ud
) {
    file_drive_set_t *set = (file_drive_set_t *)ud;
    file_drive_slot_t *slot;
    uint32_t end_lba;
    size_t byte_len;

    if (out_xfer != NULL) {
        *out_xfer = 0U;
    }
    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES) || (!set->slots[unit].present)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    slot = &set->slots[unit];
    if (slot->vfat != NULL) {
        return vfat_dir_read_sectors(slot->vfat, start_lba, sector_count, out_buf, out_xfer);
    }
    end_lba = start_lba + (uint32_t)sector_count;
    if ((end_lba < start_lba) || (end_lba > slot->volume_sectors)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_SECTOR_NOT_FOUND);
    }
    byte_len = (size_t)sector_count * slot->sector_size;
    if (!file_seek_sector(slot->fp, slot->partition_lba + start_lba, slot->sector_size) ||
        (fread(out_buf, 1U, byte_len, slot->fp) != byte_len)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_READ_FAULT);
    }
    if (out_xfer != NULL) {
        *out_xfer = sector_count;
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t fset_write_sectors(
    uint8_t unit,
    uint32_t start_lba,
    uint16_t sector_count,
    const uint8_t *in_buf,
    uint16_t *out_xfer,
    bool verify,
    void *ud
) {
    file_drive_set_t *set = (file_drive_set_t *)ud;
    file_drive_slot_t *slot;
    uint32_t end_lba;
    size_t byte_len;

    if (out_xfer != NULL) {
        *out_xfer = 0U;
    }
    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES) || (!set->slots[unit].present)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    slot = &set->slots[unit];
    if (slot->vfat != NULL) {
        return vfat_dir_write_sectors(slot->vfat, start_lba, sector_count, in_buf, out_xfer, verify);
    }
    if (slot->write_protected) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT);
    }
    end_lba = start_lba + (uint32_t)sector_count;
    if ((end_lba < start_lba) || (end_lba > slot->volume_sectors)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_SECTOR_NOT_FOUND);
    }
    byte_len = (size_t)sector_count * slot->sector_size;
    if (!file_seek_sector(slot->fp, slot->partition_lba + start_lba, slot->sector_size) ||
        (fwrite(in_buf, 1U, byte_len, slot->fp) != byte_len) ||
        (fflush(slot->fp) != 0)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT);
    }
    if (verify) {
        static uint8_t verify_buf[OLNK_MAX_PAYLOAD_SIZE];
        if ((byte_len <= sizeof(verify_buf)) &&
            (!file_seek_sector(slot->fp, slot->partition_lba + start_lba, slot->sector_size) ||
             (fread(verify_buf, 1U, byte_len, slot->fp) != byte_len) ||
             (memcmp(verify_buf, in_buf, byte_len) != 0))) {
            return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT);
        }
    }
    if (start_lba == 0UL) {
        (void)file_drive_refresh_vbr(slot, true);
    }
    if (out_xfer != NULL) {
        *out_xfer = sector_count;
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t fset_set_mid(uint8_t unit, const olnk_generic_ioctl_mid_t *mid, void *ud) {
    file_drive_set_t *set = (file_drive_set_t *)ud;
    file_drive_slot_t *slot;
    uint8_t vbr[4096]; /* largest BPB sector size */

    if ((set == NULL) || (mid == NULL) || (unit >= OLNK_MAX_DRIVES) || (!set->slots[unit].present)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    slot = &set->slots[unit];
    if (slot->vfat != NULL) {
        return vfat_dir_set_media_id(slot->vfat, mid);
    }
    if (slot->write_protected) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT);
    }
    if (!file_seek_sector(slot->fp, slot->partition_lba, slot->sector_size) ||
        (fread(vbr, 1U, slot->sector_size, slot->fp) != slot->sector_size)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_READ_FAULT);
    }
    if (vbr[38] == 0x29U) {
        olnk_write_u32_le(&vbr[39], mid->serial_number);
        memcpy(&vbr[43], mid->volume_label, 11U);
        memcpy(&vbr[54], mid->filesystem_type, 8U);
        if (!file_seek_sector(slot->fp, slot->partition_lba, slot->sector_size) ||
            (fwrite(vbr, 1U, slot->sector_size, slot->fp) != slot->sector_size) ||
            (fflush(slot->fp) != 0)) {
            return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_FAULT);
        }
    }
    (void)file_drive_refresh_vbr(slot, true);
    return OLNK_DOS_STATUS_DONE;
}

static olnk_storage_ops_t file_drive_set_ops(file_drive_set_t *set) {
    olnk_storage_ops_t ops;
    ops.drive_count = fset_drive_count;
    ops.get_drive_info = fset_get_info;
    ops.media_check = fset_media_check;
    ops.build_bpb = fset_build_bpb;
    ops.read_sectors = fset_read_sectors;
    ops.write_sectors = fset_write_sectors;
    ops.set_media_id = fset_set_mid;
    ops.user_data = set;
    return ops;
}

/* =========================================================================
 * Self-Test: Full In-Memory Loopback (Sync, Baud, Echo, Multi-Frag, Errors)
 * ========================================================================= */

#define SELF_TEST_RING_CAP 16384U

typedef struct {
    uint8_t buf[SELF_TEST_RING_CAP];
    size_t head;
    size_t tail;
    size_t count;
} st_ring_t;

typedef struct {
    st_ring_t s2c;
    olnk_server_t *srv;
    uint32_t cli_baud;
    uint32_t srv_baud;
} st_loopback_t;

static void ring_push(st_ring_t *r, const uint8_t *data, size_t len) {
    size_t i;
    for (i = 0U; i < len; ++i) {
        if (r->count < SELF_TEST_RING_CAP) {
            r->buf[r->tail] = data[i];
            r->tail = (r->tail + 1U) % SELF_TEST_RING_CAP;
            r->count += 1U;
        }
    }
}

static size_t ring_pop(st_ring_t *r, uint8_t *out, size_t len) {
    size_t n = 0U;
    while ((n < len) && (r->count > 0U)) {
        out[n++] = r->buf[r->head];
        r->head = (r->head + 1U) % SELF_TEST_RING_CAP;
        r->count -= 1U;
    }
    return n;
}

static int st_srv_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    st_loopback_t *lb = (st_loopback_t *)ud;
    (void)timeout_ms;
    ring_push(&lb->s2c, buf, len);
    return (int)len;
}

static bool st_srv_set_baud(uint32_t baud, void *ud) {
    st_loopback_t *lb = (st_loopback_t *)ud;
    lb->srv_baud = baud;
    return true;
}

static int st_cli_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    st_loopback_t *lb = (st_loopback_t *)ud;
    (void)timeout_ms;
    /* Feed bytes directly into reactive non-blocking server state machine */
    olnk_server_feed_bytes(lb->srv, buf, len);
    return (int)len;
}

static int st_cli_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    st_loopback_t *lb = (st_loopback_t *)ud;
    (void)timeout_ms;
    return (int)ring_pop(&lb->s2c, buf, len);
}

static bool st_cli_set_baud(uint32_t baud, void *ud) {
    st_loopback_t *lb = (st_loopback_t *)ud;
    lb->cli_baud = baud;
    return true;
}

/* Image backend with a 1024-byte BPB sector size: LBAs, lengths and writes must use bps units. */
static int run_large_sector_image_test(void) {
    char path[600];
    const char *tmp_dir;
    static uint8_t img[1024U * 32U];
    static uint8_t buf[1024U * 3U];
    static file_drive_set_t set;
    uint8_t exp[1024];
    uint16_t xfer = 0U;
    uint32_t lba;
    size_t i;
    FILE *fp;
    int rc = 0;

    tmp_dir = getenv("TMPDIR");
    if ((tmp_dir == NULL) || (tmp_dir[0] == '\0')) {
        tmp_dir = getenv("TEMP");
    }
    if ((tmp_dir == NULL) || (tmp_dir[0] == '\0')) {
        tmp_dir = getenv("TMP");
    }
    if ((tmp_dir == NULL) || (tmp_dir[0] == '\0') || (strlen(tmp_dir) > 400U)) {
        tmp_dir = ".";
    }
    snprintf(path, sizeof(path), "%s/opensvr_st_%lx_%lx.img", tmp_dir,
             (unsigned long)time(NULL), (unsigned long)clock());

    memset(img, 0, sizeof(img));
    olnk_fat_build_synthetic_vbr(img, 32UL, 0xF0U, "BIG_SECTOR", 0x01020304UL);
    olnk_write_u16_le(&img[11], 1024U);
    for (lba = 1UL; lba < 32UL; ++lba) {
        memset(&img[lba * 1024UL], (int)(0x40UL + lba), 1024U);
    }
    fp = fopen(path, "wb");
    if ((fp == NULL) || (fwrite(img, 1U, sizeof(img), fp) != sizeof(img))) {
        if (fp != NULL) {
            fclose(fp);
        }
        return 20;
    }
    fclose(fp);

    memset(&set, 0, sizeof(set));
    if (!file_drive_attach(&set, 0U, path, false)) {
        (void)remove(path);
        return 21;
    }
    if ((set.slots[0].info.bpb.bytes_per_sector != 1024U) || (set.slots[0].sector_size != 1024U) ||
        (set.slots[0].volume_sectors != 32UL)) {
        rc = 22;
    } else if ((fset_read_sectors(0U, 2U, 3U, buf, &xfer, &set) != OLNK_DOS_STATUS_DONE) || (xfer != 3U)) {
        rc = 23;
    } else {
        for (i = 0U; i < 3U; ++i) {
            memset(exp, (int)(0x40U + 2U + i), sizeof(exp));
            if (memcmp(&buf[i * 1024U], exp, sizeof(exp)) != 0) {
                rc = 24;
            }
        }
    }
    if (rc == 0) {
        memset(buf, 0xA5, 1024U * 2U);
        if ((fset_write_sectors(0U, 10U, 2U, buf, &xfer, true, &set) != OLNK_DOS_STATUS_DONE) || (xfer != 2U)) {
            rc = 25;
        } else if (fset_read_sectors(0U, 30U, 3U, buf, &xfer, &set) == OLNK_DOS_STATUS_DONE) {
            rc = 26; /* past end of the 32-sector volume */
        }
    }
    if (rc == 0) {
        /* Multi-frame write whose first frame rewrites sector 0 with a 512-byte-sector VBR:
         * the sector size must stay 1024 so the next frame is not over-read. */
        memset(buf, 0x5A, sizeof(buf));
        olnk_fat_build_synthetic_vbr(buf, 32UL, 0xF0U, "BIG_SECTOR", 0x01020304UL);
        if ((fset_write_sectors(0U, 0U, 1U, buf, &xfer, false, &set) != OLNK_DOS_STATUS_DONE) || (xfer != 1U)) {
            rc = 29;
        } else if (set.slots[0].sector_size != 1024U) {
            rc = 30;
        } else {
            memset(buf, 0x77, 1024U * 2U);
            if ((fset_write_sectors(0U, 1U, 2U, buf, &xfer, false, &set) != OLNK_DOS_STATUS_DONE) || (xfer != 2U)) {
                rc = 31;
            }
        }
    }
    fclose(set.slots[0].fp);
    set.slots[0].fp = NULL;
    if (rc == 0) {
        fp = fopen(path, "rb");
        if ((fp == NULL) || (fread(img, 1U, sizeof(img), fp) != sizeof(img))) {
            rc = 27;
        } else {
            for (lba = 1UL; lba <= 3UL; ++lba) { /* untouched beyond the request */
                uint8_t want = (uint8_t)((lba < 3UL) ? 0x77UL : 0x43UL);
                if ((img[lba * 1024UL] != want) || (img[lba * 1024UL + 1023UL] != want)) {
                    rc = 32;
                }
            }
            for (lba = 9UL; lba <= 12UL; ++lba) {
                uint8_t want = (uint8_t)(((lba == 10UL) || (lba == 11UL)) ? 0xA5UL : (0x40UL + lba));
                if ((img[lba * 1024UL] != want) || (img[lba * 1024UL + 1023UL] != want)) {
                    rc = 28;
                }
            }
        }
        if (fp != NULL) {
            fclose(fp);
        }
    }
    (void)remove(path);
    if (rc != 0) {
        fprintf(stderr, "self-test FAIL: 1024-byte-sector image backend (%d)\n", rc);
    }
    return rc;
}

static int run_self_test(void) {
    static uint8_t disk_a[OLNK_SECTOR_SIZE * 64U];
    static uint8_t disk_b[OLNK_SECTOR_SIZE * 64U];
    static uint8_t tx_16k[OLNK_SECTOR_SIZE * 32U];
    static uint8_t rx_16k[OLNK_SECTOR_SIZE * 32U];
    static olnk_server_t srv;
    static olnk_ctx_t cli;
    static st_loopback_t lb;

    olnk_mem_drive_t drv;
    olnk_transport_t srv_tr;
    olnk_transport_t cli_tr;
    uint8_t msg_buf[256];
    size_t msg_len = 0U;
    uint16_t rx_len = 0U;
    uint32_t total_rx = 0UL;
    bool more = false;
    size_t i;
    int rc;

    rc = run_large_sector_image_test();
    if (rc != 0) {
        return rc;
    }
    if (cli_progress_self_test() != 0) {
        fprintf(stderr, "self-test FAIL: progress formatting\n");
        return 1;
    }

    memset(&lb, 0, sizeof(lb));
    memset(disk_a, 0, sizeof(disk_a));
    memset(disk_b, 0, sizeof(disk_b));
    olnk_fat_build_synthetic_vbr(disk_a, 64UL, 0xF0U, "SELF_TEST_A", 0x11223344UL);
    olnk_fat_build_synthetic_vbr(disk_b, 64UL, 0xF0U, "SELF_TEST_B", 0x55667788UL);
    olnk_mem_drive_init(&drv, disk_a, 64UL);

    lb.srv = &srv;
    lb.cli_baud = 9600UL;
    lb.srv_baud = 9600UL;

    memset(&srv_tr, 0, sizeof(srv_tr));
    srv_tr.write = st_srv_write;
    srv_tr.set_baud = st_srv_set_baud;
    srv_tr.user_data = &lb;

    memset(&cli_tr, 0, sizeof(cli_tr));
    cli_tr.read = st_cli_read;
    cli_tr.write = st_cli_write;
    cli_tr.set_baud = st_cli_set_baud;
    cli_tr.user_data = &lb;

    if ((olnk_server_init(&srv, srv_tr, olnk_mem_drive_ops(&drv)) != OLNK_OK) ||
        (olnk_init(&cli, cli_tr) != OLNK_OK)) {
        return 1;
    }

    /* 1. Phase A Sync + Phase B Baud Step-Up (9600 -> 115200) */
    if ((olnk_link_connect_client(&cli) != OLNK_OK) ||
        (lb.cli_baud != 115200UL) || (lb.srv_baud != 115200UL)) {
        fprintf(stderr, "self-test FAIL: sync/baud negotiation\n");
        return 2;
    }

    /* 2. 0x00 SESSION_SYNC */
    {
        olnk_sync_trigger_t trig = { OLNK_OP_SESSION_SYNC, 0U };
        olnk_session_sync_req_t sreq;
        olnk_session_sync_resp_t sresp;
        memset(&sreq, 0, sizeof(sreq));
        sreq.client_version = OLNK_CLIENT_VERSION_DOS622;
        sreq.proto_major = 1U;
        sreq.capability = 1U;
        sreq.max_block_size = 8192U;
        sreq.client_id = 0xCAFEBABEUL;

        (void)olnk_encode_sync_trigger(&trig, msg_buf, sizeof(msg_buf), &msg_len);
        if (olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) {
            return 3;
        }
        (void)olnk_encode_session_sync_req(&sreq, msg_buf, sizeof(msg_buf), &msg_len);
        if (olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) {
            return 4;
        }
        if ((olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (olnk_decode_session_sync_resp(msg_buf, rx_len, &sresp) != OLNK_OK) ||
            (sresp.ready_flag != 1U) || (sresp.max_block_size != 8192U)) {
            fprintf(stderr, "self-test FAIL: SESSION_SYNC\n");
            return 5;
        }
    }

    /* 3. 0x03 BUILD_BPB */
    {
        olnk_build_bpb_req_t breq = { OLNK_OP_BUILD_BPB, 0U, 0xF0U };
        olnk_build_bpb_resp_t bresp;
        (void)olnk_encode_build_bpb_req(&breq, msg_buf, sizeof(msg_buf), &msg_len);
        if ((olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) ||
            (olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (olnk_decode_build_bpb_resp(msg_buf, rx_len, &bresp) != OLNK_OK) ||
            (!bresp.has_bpb) || (bresp.bpb.bytes_per_sector != 512U) || (bresp.bpb.total_sectors_16 != 64U)) {
            fprintf(stderr, "self-test FAIL: BUILD_BPB\n");
            return 6;
        }
    }

    /* 4. Multi-fragment 16 KiB Write (0x05) + 16 KiB Read (0x04) (> 8192 B!) */
    for (i = 0U; i < sizeof(tx_16k); ++i) {
        tx_16k[i] = (uint8_t)((i * 37U + 11U) & 0xFFU);
    }
    {
        olnk_sector_io_req_t wreq;
        olnk_sector_io_resp_t wresp;
        wreq.opcode = OLNK_OP_WRITE_SECTORS;
        wreq.unit = 0U;
        wreq.media_descriptor = 0xF0U;
        wreq.sector_count = 32U;
        wreq.start_sector_16 = 0xFFFFU;
        wreq.start_sector_32 = 16UL;

        (void)olnk_encode_sector_io_req(&wreq, msg_buf, sizeof(msg_buf), &msg_len);
        if ((olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) ||
            (olnk_link_send_message(&cli, tx_16k, (uint32_t)sizeof(tx_16k)) != OLNK_OK) ||
            (olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (olnk_decode_sector_io_resp(msg_buf, rx_len, &wresp) != OLNK_OK) ||
            (wresp.status != OLNK_DOS_STATUS_DONE) || (wresp.sectors_transferred != 32U)) {
            fprintf(stderr, "self-test FAIL: 16 KiB WRITE_SECTORS\n");
            return 7;
        }
    }
    {
        olnk_sector_io_req_t rreq;
        olnk_sector_io_resp_t rresp;
        rreq.opcode = OLNK_OP_READ_SECTORS;
        rreq.unit = 0U;
        rreq.media_descriptor = 0xF0U;
        rreq.sector_count = 32U;
        rreq.start_sector_16 = 0xFFFFU;
        rreq.start_sector_32 = 16UL;

        (void)olnk_encode_sector_io_req(&rreq, msg_buf, sizeof(msg_buf), &msg_len);
        if ((olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) ||
            (olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_decode_sector_io_resp(msg_buf, rx_len, &rresp) != OLNK_OK) ||
            (rresp.status != OLNK_DOS_STATUS_DONE) || (rresp.sectors_transferred != 32U) ||
            (olnk_link_recv_message(&cli, rx_16k, (uint32_t)sizeof(rx_16k), &total_rx, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (total_rx != (uint32_t)sizeof(tx_16k)) ||
            (memcmp(tx_16k, rx_16k, sizeof(tx_16k)) != 0)) {
            fprintf(stderr, "self-test FAIL: 16 KiB READ_SECTORS\n");
            return 8;
        }
    }

    /* 5. Media Swap (0xFF) + Write-Protect (0x8100) + Not-Ready (0x8102) */
    olnk_mem_drive_swap_media(&drv, disk_b, 64UL);
    {
        olnk_media_check_req_t mreq = { OLNK_OP_MEDIA_CHECK, 0U, 0xF0U };
        olnk_media_check_resp_t mresp;
        (void)olnk_encode_media_check_req(&mreq, msg_buf, sizeof(msg_buf), &msg_len);
        if ((olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) ||
            (olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (olnk_decode_media_check_resp(msg_buf, rx_len, &mresp) != OLNK_OK) ||
            (mresp.media_status != OLNK_MEDIA_CHANGED) ||
            (mresp.volume_serial != 0x55667788UL)) {
            fprintf(stderr, "self-test FAIL: MEDIA_CHECK swap\n");
            return 9;
        }
    }

    drv.write_protected = true;
    {
        olnk_sector_io_req_t wreq = { OLNK_OP_WRITE_SECTORS, 0U, 0xF0U, 1U, 1U, 1UL };
        olnk_sector_io_resp_t wresp;
        (void)olnk_encode_sector_io_req(&wreq, msg_buf, sizeof(msg_buf), &msg_len);
        if ((olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) ||
            (olnk_link_send_frame(&cli, tx_16k, OLNK_SECTOR_SIZE, false) != OLNK_OK) ||
            (olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (olnk_decode_sector_io_resp(msg_buf, rx_len, &wresp) != OLNK_OK) ||
            (wresp.status != OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT))) {
            fprintf(stderr, "self-test FAIL: WRITE_PROTECT 0x8100\n");
            return 10;
        }
    }

    drv.not_ready = true;
    {
        olnk_media_check_req_t mreq = { OLNK_OP_MEDIA_CHECK, 0U, 0xF0U };
        olnk_media_check_resp_t mresp;
        (void)olnk_encode_media_check_req(&mreq, msg_buf, sizeof(msg_buf), &msg_len);
        if ((olnk_link_send_frame(&cli, msg_buf, (uint16_t)msg_len, false) != OLNK_OK) ||
            (olnk_link_send_turnaround(&cli) != OLNK_OK) ||
            (olnk_link_recv_frame(&cli, msg_buf, sizeof(msg_buf), &rx_len, &more, 500U) != OLNK_OK) ||
            (olnk_link_wait_turnaround(&cli, 500U) != OLNK_OK) ||
            (olnk_decode_media_check_resp(msg_buf, rx_len, &mresp) != OLNK_OK) ||
            (mresp.status != OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_DRIVE_NOT_READY))) {
            fprintf(stderr, "self-test FAIL: DRIVE_NOT_READY 0x8102\n");
            return 11;
        }
    }

    printf(
        "opensvr self-test PASSED (baud=%lu, rpcs=%lu, rd_sec=%lu, wr_sec=%lu, frames_ok=%lu)\n",
        (unsigned long)lb.srv_baud,
        (unsigned long)srv.rpc_count,
        (unsigned long)srv.sectors_read_total,
        (unsigned long)srv.sectors_written_total,
        (unsigned long)srv.link.frames_rx_ok
    );
    return 0;
}

/* =========================================================================
 * Desktop Serial & 86Box Named Pipe Transports (POSIX & Win32)
 * ========================================================================= */

/* Set by Ctrl-C / SIGTERM (POSIX) or Ctrl-C / Ctrl-Break / closing the console (Windows). */
static volatile sig_atomic_t g_stop_requested = 0;
/* True while --rcopy runs: serial reads and writes then fail as soon as a stop is requested. */
static volatile sig_atomic_t g_abort_io_on_stop = 0;
#if defined(_WIN32)
static volatile LONG g_shutdown_done = 0;
#endif

#if defined(_WIN32)
static BOOL WINAPI console_ctrl_handler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            if (g_stop_requested) {
                /* second request: quit immediately */
                static const char msg[] = "opensvr: stopped immediately\r\n";
                if (cli_verbosity() >= CLI_NORMAL) {
                    DWORD wrote = 0UL;
                    (void)WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, (DWORD)(sizeof(msg) - 1U),
                                    &wrote, NULL);
                }
                (void)TerminateProcess(GetCurrentProcess(), 1U);
            }
            g_stop_requested = 1;
            if ((type == CTRL_CLOSE_EVENT) || (type == CTRL_LOGOFF_EVENT) ||
                (type == CTRL_SHUTDOWN_EVENT)) {
                /* Windows ends the process when this handler returns: give the main
                 * thread a few seconds to save and close everything first. */
                int waited;
                for (waited = 0; (waited < 45) && (g_shutdown_done == 0L); ++waited) {
                    Sleep(100U);
                }
            }
            return TRUE;
        default:
            return FALSE;
    }
}

static void install_stop_handlers(void) {
    (void)SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
}

static void mark_shutdown_done(void) {
    g_shutdown_done = 1L;
}
#else
static void handle_signal(int sig) {
    (void)sig;
    if (g_stop_requested) {
        /* Second request while shutting down: quit immediately. */
        static const char msg[] = "opensvr: stopped immediately\n";
        if ((cli_verbosity() >= CLI_NORMAL) && (write(STDERR_FILENO, msg, sizeof(msg) - 1U) < 0)) {
            /* nothing more to do */
        }
        _exit(1);
    }
    g_stop_requested = 1;
}

static void install_stop_handlers(void) {
    static const int sigs[] = { SIGINT, SIGTERM, SIGHUP };
    struct sigaction sa;
    size_t i;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART: a waiting read returns so the loop sees the request */
    for (i = 0U; i < (sizeof(sigs) / sizeof(sigs[0])); ++i) {
        struct sigaction old;
        /* Keep SIGHUP ignored when started with nohup. SIGINT and SIGTERM always
         * stop the server, also when a script started it in the background. */
        if ((sigs[i] == SIGHUP) && (sigaction(SIGHUP, NULL, &old) == 0) && (old.sa_handler == SIG_IGN)) {
            continue;
        }
        (void)sigaction(sigs[i], &sa, NULL);
    }
}

static void mark_shutdown_done(void) {
}
#endif

static uint64_t monotonic_ms(void) {
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timeval tv;
    (void)gettimeofday(&tv, NULL);
    return ((uint64_t)tv.tv_sec * 1000ULL) + ((uint64_t)tv.tv_usec / 1000ULL);
#endif
}

/* What happened while the server ran; filled by the server loops, printed by main(). */
typedef struct {
    uint64_t elapsed_ms;
    unsigned long sessions;
    uint64_t bytes_read;
    uint64_t bytes_written;
    bool ran;             /* the loop was entered, so a stop line is due */
    bool lost_port;       /* ended because the serial port went away */
} server_summary_t;

/* Session events reported by the protocol engine (see olnk_server_set_event_callback). */
typedef struct {
    const olnk_server_t *srv;
    bool in_tick;          /* the event was raised by the timer, not by incoming data */
    bool idle_due;         /* in_tick, and the idle fallback to 9600 baud is what is due */
    bool idle_dropped;     /* the last link end was an idle fallback */
    bool connected;
    unsigned long sessions;
    uint32_t sector_bytes;
    uint32_t base_rpc;     /* counters at the start of the current session */
    uint32_t base_read;
    uint32_t base_written;
} server_events_t;

static void events_session_summary(const server_events_t *ev, const char *ts, const char *what) {
    char rd[32];
    char wr[32];
    srvmsg_format_size((uint64_t)(ev->srv->sectors_read_total - ev->base_read) * ev->sector_bytes,
                       rd, sizeof(rd));
    srvmsg_format_size((uint64_t)(ev->srv->sectors_written_total - ev->base_written) * ev->sector_bytes,
                       wr, sizeof(wr));
    cli_verbose("%s  %s: %lu requests, %s read, %s written", ts, what,
                (unsigned long)(ev->srv->rpc_count - ev->base_rpc), rd, wr);
}

static void on_server_event(const char *name, uint32_t a1, uint32_t a2, void *ud) {
    server_events_t *ev = (server_events_t *)ud;
    char ts[16];

    if (cli_verbosity() >= CLI_DEBUG) {
        cli_debug("event %s: %lu (0x%lX), %lu",
                  name, (unsigned long)a1, (unsigned long)a1, (unsigned long)a2);
    }
    if (cli_verbosity() < CLI_NORMAL) {
        return;
    }
    srvmsg_timestamp(ts, sizeof(ts));
    if (strcmp(name, "SESSION_SYNC") == 0) {
        if (ev->connected && (a2 == 1UL)) {
            return; /* the same DOS PC asked again without having left */
        }
        if (ev->idle_dropped && (a2 == 1UL)) {
            /* The same DOS PC is back after the idle fallback: not a new session. */
            ev->idle_dropped = false;
            ev->connected = true;
            cli_info("%s  DOS PC connected again (%lu baud)", ts,
                     (unsigned long)olnk_baud_index_to_bps(ev->srv->link.current_baud_idx));
            return;
        }
        ev->idle_dropped = false;
        ev->sessions += 1UL;
        ev->connected = true;
        ev->base_rpc = ev->srv->rpc_count;
        ev->base_read = ev->srv->sectors_read_total;
        ev->base_written = ev->srv->sectors_written_total;
        cli_info("%s  DOS PC connected (%lu baud)", ts,
                 (unsigned long)olnk_baud_index_to_bps(ev->srv->link.current_baud_idx));
    } else if (strcmp(name, "BAUD_SWITCH") == 0) {
        cli_verbose("%s  link speed %lu baud", ts, (unsigned long)a1);
    } else if (strcmp(name, "DISCONNECT") == 0) {
        if (ev->connected) {
            if (ev->in_tick && ev->idle_due) {
                cli_info("%s  DOS PC idle for a while; link back to 9600 baud", ts);
                ev->idle_dropped = true;
            } else {
                cli_verbose("%s  link lost", ts);
                ev->idle_dropped = false;
            }
            if (cli_verbosity() >= CLI_VERBOSE) {
                events_session_summary(ev, ts, "session ended");
            }
        }
        ev->connected = false;
    }
}

static void server_events_init(server_events_t *ev, const olnk_server_t *srv, const file_drive_set_t *drives) {
    uint8_t u;
    memset(ev, 0, sizeof(*ev));
    ev->srv = srv;
    ev->sector_bytes = OLNK_SECTOR_SIZE;
    for (u = 0U; u < OLNK_MAX_DRIVES; ++u) {
        if (drives->slots[u].present && (drives->slots[u].info.bpb.bytes_per_sector != 0U)) {
            ev->sector_bytes = drives->slots[u].info.bpb.bytes_per_sector;
            break;
        }
    }
}

static void server_summary_collect(
    server_summary_t *sum,
    const server_events_t *ev,
    uint64_t started_ms
) {
    uint64_t now = monotonic_ms();
    sum->ran = true;
    sum->elapsed_ms = (now >= started_ms) ? (now - started_ms) : 0ULL;
    sum->sessions = ev->sessions;
    sum->bytes_read = (uint64_t)ev->srv->sectors_read_total * ev->sector_bytes;
    sum->bytes_written = (uint64_t)ev->srv->sectors_written_total * ev->sector_bytes;
    cli_verbose("  %lu requests, %lu sectors read, %lu written, %lu keepalives, %lu speed changes, "
                "%lu frames ok, %lu bad",
                (unsigned long)ev->srv->rpc_count,
                (unsigned long)ev->srv->sectors_read_total,
                (unsigned long)ev->srv->sectors_written_total,
                (unsigned long)ev->srv->link.keepalives_ok,
                (unsigned long)ev->srv->link.baud_switches,
                (unsigned long)ev->srv->link.frames_rx_ok,
                (unsigned long)ev->srv->link.frames_rx_err);
}

static void on_vfat_warning(const char *message) {
    cli_warn("%s", message);
}

static void print_stop_line(const server_summary_t *sum) {
    char line[160];
    if (!sum->ran || sum->lost_port) {
        return; /* the error message already explained why the server ended */
    }
    srvmsg_format_stop_line(sum->elapsed_ms / 1000ULL, sum->sessions, sum->bytes_read,
                            sum->bytes_written, line, sizeof(line));
    cli_info("%s", line);
}

static void server_print_start(
    const char *port_path,
    const char *pipe_prefix,
    uint8_t max_baud_idx,
    bool echo_mode,
    uint32_t pace_us,
    uint32_t idle_timeout_ms,
    const file_drive_set_t *drives,
    const file_printer_set_t *printers
) {
    char where[300];
    char head[400];
    char labels[OLNK_MAX_DRIVES][4];
    char paths[OLNK_MAX_DRIVES][64];
    size_t width = 0U;
    unsigned int shown = 0U;
    unsigned int printer_count = 0U;
    uint8_t u;
    size_t k;

    if (cli_verbosity() < CLI_NORMAL) {
        return;
    }
    for (u = 0U; u < OLNK_MAX_DRIVES; ++u) {
        const file_drive_slot_t *sl = &drives->slots[u];
        if (!sl->present) {
            continue;
        }
        (void)snprintf(labels[u], sizeof(labels[u]), "%c:", (char)('A' + (char)u));
        srvmsg_short_path(sl->path, paths[u], sizeof(paths[u]));
        if (strlen(paths[u]) > width) {
            width = strlen(paths[u]);
        }
        shown += 1U;
    }
    for (k = 0U; k < OLNK_MAX_LPTS; ++k) {
        if (printers->ports[k].present) {
            printer_count += 1U;
        }
    }

    if (pipe_prefix != NULL) {
        (void)snprintf(where, sizeof(where), "pipe %s", pipe_prefix);
    } else {
        (void)snprintf(where, sizeof(where), "%s", (port_path != NULL) ? port_path : "?");
    }
    if (shown > 0U) {
        (void)snprintf(head, sizeof(head), "opensvr %s - sharing %u drive%s on %s (up to %lu baud)",
                       OLNK_VERSION_STRING, shown, (shown == 1U) ? "" : "s", where,
                       (unsigned long)olnk_baud_index_to_bps(max_baud_idx));
    } else {
        (void)snprintf(head, sizeof(head), "opensvr %s - sharing %u printer%s on %s (up to %lu baud)",
                       OLNK_VERSION_STRING, printer_count, (printer_count == 1U) ? "" : "s", where,
                       (unsigned long)olnk_baud_index_to_bps(max_baud_idx));
    }
    cli_info("%s", head);

    for (u = 0U; u < OLNK_MAX_DRIVES; ++u) {
        const file_drive_slot_t *sl = &drives->slots[u];
        char size[32];
        if (!sl->present) {
            continue;
        }
        srvmsg_format_size((uint64_t)sl->info.total_sectors * sl->info.bpb.bytes_per_sector,
                           size, sizeof(size));
        cli_info("  %-3s %-*s  %s, %s, %s", labels[u], (int)width, paths[u],
                 (sl->vfat != NULL) ? "folder" : "disk image", size,
                 sl->write_protected ? "read-only" : "read-write");
        cli_verbose("      %s", sl->detail);
    }
    if (shown > 0U) {
        cli_info("  openlnk and INTERLNK use these letters; on the DOS PC, OPENLNK.SYS gives the "
                 "drives its next free letters in this order.");
    }
    for (k = 0U; k < OLNK_MAX_LPTS; ++k) {
        if (printers->ports[k].present) {
            char lpt_path[64];
            srvmsg_short_path(printers->ports[k].path, lpt_path, sizeof(lpt_path));
            cli_info("  LPT%u -> %s", (unsigned int)(k + 1U), lpt_path);
        }
    }
    cli_verbose("  frame mode: %s", echo_mode ? "byte-by-byte confirmed" : "fast (burst)");
    if (idle_timeout_ms > 0UL) {
        if ((idle_timeout_ms % 1000UL) == 0UL) {
            cli_verbose("  idle timeout: %lu s (then back to 9600 baud)", (unsigned long)(idle_timeout_ms / 1000UL));
        } else {
            cli_verbose("  idle timeout: %lu ms (then back to 9600 baud)", (unsigned long)idle_timeout_ms);
        }
    } else {
        cli_verbose("  idle timeout: off");
    }
    if (pipe_prefix != NULL) {
        cli_verbose("  pace: %lu us per byte", (unsigned long)pace_us);
    } else {
        cli_verbose("  serial port starts at 9600 baud, 8N1");
    }
    cli_info("Waiting for the DOS PC... (press Ctrl-C to stop)");
}

static void rcopy_extract_dos_name(const char *path, char *out_name, size_t out_cap) {
    const char *base = path;
    const char *p;
    size_t i = 0U;

    for (p = path; *p != '\0'; ++p) {
        if ((*p == '/') || (*p == '\\')) {
            base = p + 1;
        }
    }
    while ((base[i] != '\0') && ((i + 1U) < out_cap)) {
        char c = base[i];
        if ((c >= 'a') && (c <= 'z')) {
            c = (char)(c - 'a' + 'A');
        }
        out_name[i] = c;
        i += 1U;
    }
    out_name[i] = '\0';
}

static void rcopy_file_dos_timestamp(const char *path, uint16_t *out_time, uint16_t *out_date) {
#if !defined(_WIN32)
    struct stat st;
    struct tm *tmv;
    uint16_t yr;

    *out_time = 0U;
    *out_date = (uint16_t)((1980U - 1980U) << 9U) | (1U << 5U) | 1U;
    if (stat(path, &st) != 0) {
        return;
    }
    tmv = localtime(&st.st_mtime);
    if (tmv == NULL) {
        return;
    }
    yr = (tmv->tm_year >= 80) ? (uint16_t)(tmv->tm_year - 80) : 0U;
    *out_time = (uint16_t)(((uint16_t)tmv->tm_hour << 11U) |
                           ((uint16_t)tmv->tm_min << 5U) |
                           ((uint16_t)tmv->tm_sec >> 1U));
    *out_date = (uint16_t)((yr << 9U) |
                           ((uint16_t)(tmv->tm_mon + 1) << 5U) |
                           (uint16_t)tmv->tm_mday);
#else
    WIN32_FILE_ATTRIBUTE_DATA fad;
    FILETIME local_ft;
    WORD dos_date = 0U;
    WORD dos_time = 0U;

    *out_time = 0U;
    *out_date = (uint16_t)(((1980U - 1980U) << 9U) | (1U << 5U) | 1U);
    if ((path == NULL) || (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad))) {
        return;
    }
    if (FileTimeToLocalFileTime(&fad.ftLastWriteTime, &local_ft) &&
        FileTimeToDosDateTime(&local_ft, &dos_date, &dos_time)) {
        *out_time = (uint16_t)dos_time;
        *out_date = (uint16_t)dos_date;
    }
#endif
}

static int rcopy_interrupted(void) {
    cli_error("interrupted; the files were not all copied to the DOS PC");
    cli_hint("the DOS PC may still be waiting for the transfer; reset it before you try again");
    return cli_fail();
}

static int run_rcopy_over_transport(
    olnk_transport_t tr,
    const char *fxb_com_path,
    const char *const *file_paths,
    size_t file_count,
    bool verbose
) {
    static uint8_t fxb_com_buf[16384U];
    static olnk_rcopy_sender_t sender;
    uint8_t chunk_buf[OLNK_FXB_MAX_CHUNK];
    size_t fxb_len;
    olnk_status_t st;
    size_t k;
    double total_secs = 0.0;
    uint64_t total_bytes = 0U;

    if (fxb_com_path != NULL) {
        FILE *fxb_fp = fopen(fxb_com_path, "rb");
        if (fxb_fp == NULL) {
            if (errno == ENOENT) {
                cli_error_code(CLI_EXIT_NOT_FOUND, "FXB.COM file not found: %s", fxb_com_path);
            } else {
                cli_error("cannot open FXB.COM file '%s': %s", fxb_com_path, strerror(errno));
            }
            return cli_fail();
        }
        fxb_len = fread(fxb_com_buf, 1U, sizeof(fxb_com_buf), fxb_fp);
        fclose(fxb_fp);
        if (fxb_len == 0U) {
            cli_error("FXB.COM file '%s' is empty", fxb_com_path);
            return 1;
        }
    } else {
#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
        fxb_len = sizeof(g_fxb_embedded);
        memcpy(fxb_com_buf, g_fxb_embedded, fxb_len);
        fxb_com_path = "embedded FXB.COM";
#else
        (void)cli_usage_error("this opensvr build has no embedded FXB.COM");
        cli_hint("use --rcopy <FXB.COM> <file1> [file2...]");
        return (int)CLI_EXIT_USAGE;
#endif
    }

    g_abort_io_on_stop = 1;
    install_stop_handlers();
    st = olnk_rcopy_sender_init(&sender, tr);
    if (st != OLNK_OK) {
        cli_error("--rcopy could not start (status %d)", (int)st);
        return 1;
    }

    if (verbose) {
        cli_verbose("Step 1: sending the receiver program %s (%lu bytes) at 2400 baud...",
                    fxb_com_path, (unsigned long)fxb_len);
    }
    st = olnk_rcopy_phase1_bootstrap(&sender, fxb_com_buf, fxb_len);
    if (st != OLNK_OK) {
        if (g_stop_requested) {
            return rcopy_interrupted();
        }
        if (st == OLNK_ERR_CHECKSUM_MISMATCH) {
            cli_error("--rcopy could not upload FXB.COM intact (read-back differed 3 times)");
            cli_hint("on the DOS PC, run MODE COM1:2400,N,8,1,P (the ,P matters) before CTTY COM1");
        } else if (st == OLNK_ERR_HAL_TIMEOUT) {
            cli_error_code(CLI_EXIT_CONNECT, "--rcopy got no answer from the DOS prompt at 2400 bps");
            cli_hint("on the DOS PC, run MODE COM1:2400,N,8,1,P and CTTY COM1 first, "
                     "and check the null-modem cable");
        } else {
            cli_error("--rcopy failed while sending FXB.COM (status %d)", (int)st);
        }
        return cli_fail();
    }

    if (verbose) {
        cli_verbose("Step 2: switching to 38400 baud and contacting the receiver...");
    }
    st = olnk_rcopy_phase2_begin(&sender);
    if (st != OLNK_OK) {
        if (g_stop_requested) {
            return rcopy_interrupted();
        }
        cli_error_code(CLI_EXIT_CONNECT, "--rcopy: FXB.COM on the DOS PC does not answer (status %d)", (int)st);
        return cli_fail();
    }

    for (k = 0U; k < file_count; ++k) {
        FILE *fp = fopen(file_paths[k], "rb");
        uint64_t fsize64;
        uint32_t fsize;
        uint32_t sent = 0UL;
        uint16_t dtime = 0U;
        uint16_t ddate = 0U;
        char dos_name[OLNK_FXB_FILENAME_LEN];
        olnk_fxb_header_t hdr;

        if (fp == NULL) {
            if (errno == ENOENT) {
                cli_error_code(CLI_EXIT_NOT_FOUND, "file not found: %s", file_paths[k]);
            } else {
                cli_error("cannot open '%s': %s", file_paths[k], strerror(errno));
            }
            return cli_fail();
        }
        fsize64 = file_get_size(fp);
        if (fsize64 > (uint64_t)0xFFFFFFFFUL) {
            cli_error("file '%s' exceeds the 4 GiB DOS limit", file_paths[k]);
            fclose(fp);
            return cli_fail();
        }
        fsize = (uint32_t)fsize64;
#if !defined(_WIN32)
        if (fseeko(fp, 0, SEEK_SET) != 0)
#else
        if (_fseeki64(fp, 0LL, SEEK_SET) != 0)
#endif
        {
            cli_error("cannot read '%s'", file_paths[k]);
            fclose(fp);
            return cli_fail();
        }
        rcopy_extract_dos_name(file_paths[k], dos_name, sizeof(dos_name));
        rcopy_file_dos_timestamp(file_paths[k], &dtime, &ddate);

        if (verbose) {
            cli_verbose("Sending %s (%lu bytes)...", dos_name, (unsigned long)fsize);
        }
        st = olnk_fxb_init_header(&hdr, (uint8_t)OLNK_FXB_OP_OPEN_FILE,
                                  dos_name, 0x20U, dtime, ddate, fsize, 0U);
        if (st == OLNK_OK) {
            st = olnk_rcopy_send_file_begin(&sender, &hdr);
        }
        if ((st == OLNK_OK) && (fsize > 0UL)) {
            /* One progress line per file; with several files the label says which one. */
            char plabel[48];
            if (file_count > 1U) {
                (void)snprintf(plabel, sizeof(plabel), "%s (%lu/%lu)", dos_name,
                               (unsigned long)(k + 1U), (unsigned long)file_count);
            } else {
                (void)snprintf(plabel, sizeof(plabel), "%s", dos_name);
            }
            cli_progress_begin(plabel, (uint64_t)fsize);
        }
        while ((st == OLNK_OK) && (sent < fsize)) {
            size_t nread = fread(chunk_buf, 1U, (size_t)sender.chunk_size, fp);
            if (nread == 0U) {
                break;
            }
            st = olnk_rcopy_send_file_chunk(&sender, &hdr, chunk_buf, (uint16_t)nread, sent);
            sent += (uint32_t)nread;
            cli_progress_update((uint64_t)sent);
        }
        if (ferror(fp) || ((st == OLNK_OK) && (sent < fsize))) {
            st = OLNK_ERR_HAL_IO;
        }
        fclose(fp);
        if (st == OLNK_OK) {
            st = olnk_rcopy_send_file_end(&sender, &hdr);
        }
        total_secs += cli_progress_end((st == OLNK_OK) ? 1 : 0);
        total_bytes += (uint64_t)sent;
        if (st != OLNK_OK) {
            if (g_stop_requested) {
                return rcopy_interrupted();
            }
            cli_error("transfer of '%s' failed (status %d)",
                      file_paths[k], (int)st);
            return cli_fail();
        }
    }

    st = olnk_rcopy_phase2_done(&sender);
    if (st != OLNK_OK) {
        if (g_stop_requested) {
            return rcopy_interrupted();
        }
        cli_error("--rcopy could not finish the transfer (status %d)", (int)st);
        return cli_fail();
    }

    if (verbose) {
        cli_verbose("Step 3: giving the console back to the DOS PC...");
    }
    st = olnk_rcopy_phase3_restore(&sender);
    if (st != OLNK_OK) {
        if (g_stop_requested) {
            return rcopy_interrupted();
        }
        cli_error("--rcopy could not restore the DOS console (status %d)", (int)st);
        return cli_fail();
    }

    if (total_secs >= 1.0) {
        char what[192];
        cli_progress_format_result(what, sizeof(what), total_bytes, total_secs);
        cli_info("Copied %lu file(s) (%s) to the DOS PC.", (unsigned long)file_count, what);
    } else {
        cli_info("Copied %lu file(s) to the DOS PC.", (unsigned long)file_count);
    }
    if (verbose) {
        cli_verbose("Transfer mode: %s",
                    sender.echo_pacing ? "byte-by-byte confirmed (fast mode failed on this PC)" : "fast");
    }
    return 0;
}

#if defined(_WIN32)

typedef struct {
    HANDLE h;
    uint32_t last_rx_timeout_ms;
    uint32_t last_tx_timeout_ms;
    bool timeouts_valid;
} win32_hal_t;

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

static bool win32_update_timeouts(win32_hal_t *hal, uint32_t rx_timeout_ms, uint32_t tx_timeout_ms) {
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
    if (!SetCommTimeouts(hal->h, &cto)) {
        return false;
    }
    hal->last_rx_timeout_ms = rx_timeout_ms;
    hal->last_tx_timeout_ms = tx_timeout_ms;
    hal->timeouts_valid = true;
    return true;
}

static bool win32_hal_set_baud(uint32_t baudrate, void *ud) {
    win32_hal_t *hal = (win32_hal_t *)ud;
    (void)FlushFileBuffers(hal->h);
    return win32_serial_configure(hal->h, baudrate);
}

static int win32_hal_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    win32_hal_t *hal = (win32_hal_t *)ud;
    DWORD got = 0UL;
    DWORD want = (len > 0x7FFFFFFFUL) ? 0x7FFFFFFFUL : (DWORD)len;
    if (g_abort_io_on_stop && g_stop_requested) {
        return -1; /* --rcopy was interrupted */
    }
    if (!win32_update_timeouts(hal, timeout_ms, hal->last_tx_timeout_ms)) {
        return -1;
    }
    if (!ReadFile(hal->h, buf, want, &got, NULL)) {
        return -1;
    }
    return (int)got;
}

static int win32_hal_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    win32_hal_t *hal = (win32_hal_t *)ud;
    size_t sent = 0U;
    if (g_abort_io_on_stop && g_stop_requested) {
        return -1; /* --rcopy was interrupted */
    }
    if (!win32_update_timeouts(hal, hal->last_rx_timeout_ms, timeout_ms)) {
        return -1;
    }
    while (sent < len) {
        DWORD chunk = ((len - sent) > 0x7FFFFFFFUL) ? 0x7FFFFFFFUL : (DWORD)(len - sent);
        DWORD wrote = 0UL;
        if (!WriteFile(hal->h, &buf[sent], chunk, &wrote, NULL)) {
            return -1;
        }
        if (wrote == 0UL) {
            return (sent > 0U) ? (int)sent : 0;
        }
        sent += (size_t)wrote;
    }
    return (int)sent;
}

static bool win32_open_serial(const char *port_path, win32_hal_t *hal) {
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

    hal->h = h;
    hal->last_rx_timeout_ms = 20UL;
    hal->last_tx_timeout_ms = 1000UL;
    hal->timeouts_valid = false;
    (void)win32_update_timeouts(hal, 20UL, 1000UL);
    return true;
}

static void win32_close_hal(win32_hal_t *hal) {
    if (hal->h != INVALID_HANDLE_VALUE) {
        CloseHandle(hal->h);
        hal->h = INVALID_HANDLE_VALUE;
    }
}

static int run_win32_server(
    const char *port_path,
    const char *pipe_prefix,
    uint8_t max_baud_idx,
    bool echo_mode,
    uint32_t pace_us,
    uint32_t idle_timeout_ms,
    file_drive_set_t *drives,
    file_printer_set_t *printers,
    server_summary_t *summary
) {
    static olnk_server_t srv;
    static server_events_t events;
    uint64_t started_ms;
    win32_hal_t hal;
    olnk_transport_t tr;
    uint64_t last_ms;
    int exit_code = 0;

    (void)pace_us;
    if (pipe_prefix != NULL) {
        (void)cli_usage_error("--pipe is only available on Linux and macOS");
        cli_hint("use --port COMx on Windows");
        return (int)CLI_EXIT_USAGE;
    }
    if (port_path == NULL) {
        return cli_usage_error("no serial port given (use --port <COMx>)");
    }

    hal.h = INVALID_HANDLE_VALUE;
    if (!win32_open_serial(port_path, &hal)) {
        return cli_fail();
    }

    tr.read = win32_hal_read;
    tr.write = win32_hal_write;
    tr.set_baud = win32_hal_set_baud;
    tr.user_data = &hal;

    if (olnk_server_init(&srv, tr, file_drive_set_ops(drives)) != OLNK_OK) {
        win32_close_hal(&hal);
        return 1;
    }
    if (printers != NULL) {
        olnk_server_set_printer(&srv, file_printer_set_ops(printers));
    }
    srv.link.max_baud_idx = max_baud_idx;
    srv.link.local_requires_echo = echo_mode;
    srv.idle_disconnect_ms = idle_timeout_ms;
    server_events_init(&events, &srv, drives);
    olnk_server_set_event_callback(&srv, on_server_event, &events);

    install_stop_handlers();
    server_print_start(port_path, pipe_prefix, max_baud_idx, echo_mode, pace_us, idle_timeout_ms,
                       drives, printers);

    started_ms = monotonic_ms();
    last_ms = monotonic_ms();
    while (!g_stop_requested) {
        uint8_t buf[64];
        int n = win32_hal_read(buf, sizeof(buf), 20U, &hal);
        uint64_t now_ms = monotonic_ms();
        uint32_t dt_ms = (now_ms >= last_ms) ? (uint32_t)(now_ms - last_ms) : 0UL;
        last_ms = now_ms;

        if (n < 0) {
            if (g_stop_requested) {
                break;
            }
            cli_error_code(CLI_EXIT_CONNECT, "lost the connection to the serial port");
            cli_hint("check the cable and the USB adapter, then start opensvr again");
            exit_code = (int)CLI_EXIT_CONNECT;
            summary->lost_port = true;
            break;
        }
        if (n > 0) {
            olnk_server_feed_bytes(&srv, buf, (size_t)n);
            last_ms = monotonic_ms();
        } else if (dt_ms > 0UL) {
            events.idle_due = (srv.idle_disconnect_ms > 0UL) &&
                              (srv.srv_state == (uint8_t)OLNK_SRV_IDLE_RX) &&
                              (srv.link.current_baud_idx > (uint8_t)OLNK_BAUD_9600) &&
                              ((srv.idle_elapsed_ms + dt_ms) >= srv.idle_disconnect_ms);
            events.in_tick = true;
            olnk_server_tick(&srv, dt_ms);
            events.in_tick = false;
            events.idle_due = false;
        }
    }

    if (cli_verbosity() >= CLI_VERBOSE) {
        if (events.connected) {
            char ts[16];
            srvmsg_timestamp(ts, sizeof(ts));
            events_session_summary(&events, ts, "session at stop");
        }
    }
    server_summary_collect(summary, &events, started_ms);
    win32_close_hal(&hal);
    return exit_code;
}

static int run_win32_rcopy(
    const char *port_path,
    const char *pipe_prefix,
    uint32_t pace_us,
    bool verbose,
    const char *fxb_com_path,
    const char *const *file_paths,
    size_t file_count
) {
    win32_hal_t hal;
    olnk_transport_t tr;
    int rc;

    (void)pace_us;
    if (pipe_prefix != NULL) {
        (void)cli_usage_error("--pipe is only available on Linux and macOS");
        cli_hint("use --port COMx on Windows");
        return (int)CLI_EXIT_USAGE;
    }
    if (port_path == NULL) {
        return cli_usage_error("--rcopy needs a serial port (use --port <COMx>)");
    }

    hal.h = INVALID_HANDLE_VALUE;
    if (!win32_open_serial(port_path, &hal)) {
        return cli_fail();
    }

    tr.read = win32_hal_read;
    tr.write = win32_hal_write;
    tr.set_baud = win32_hal_set_baud;
    tr.user_data = &hal;

    rc = run_rcopy_over_transport(tr, fxb_com_path, file_paths, file_count, verbose);
    win32_close_hal(&hal);
    return rc;
}

#else /* !defined(_WIN32) */

typedef struct {
    int rx_fd;
    int tx_fd;
    bool is_serial;
    uint32_t pace_us;
    uint32_t baud;      /* current line speed, for the TX drain estimate */
} posix_hal_t;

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
static void posix_wait_tx_empty(const posix_hal_t *hal) {
    uint64_t deadline = monotonic_ms() + 2000ULL;
    uint32_t bps = (hal->baud != 0UL) ? hal->baud : 9600UL;
    int queued = 0;

    while ((ioctl(hal->tx_fd, TIOCOUTQ, &queued) == 0) && (queued > 0) &&
           (monotonic_ms() < deadline)) {
        posix_sleep_us(1000UL);
    }
    /* 2 bytes on the wire (10 bits each) plus USB transfer latency */
    posix_sleep_us((uint32_t)((20UL * 1000000UL) / bps) + 2000UL);
}

static bool posix_hal_set_baud(uint32_t baudrate, void *ud) {
    posix_hal_t *hal = (posix_hal_t *)ud;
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

static int posix_hal_read(uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    posix_hal_t *hal = (posix_hal_t *)ud;
    fd_set rfds;
    struct timeval tv;
    int rc;

    if (g_abort_io_on_stop && g_stop_requested) {
        return -1; /* --rcopy was interrupted */
    }

    FD_ZERO(&rfds);
    FD_SET(hal->rx_fd, &rfds);
    tv.tv_sec = (time_t)(timeout_ms / 1000UL);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000UL) * 1000UL);

    rc = select(hal->rx_fd + 1, &rfds, NULL, NULL, &tv);
    if (rc < 0) {
        return (errno == EINTR) ? 0 : -1;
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
        if ((n == 0) && hal->is_serial) {
            /* A readable serial port that returns no data was hung up: the device is gone
             * (a pipe may also report "no writer" between two clients, so only serial counts). */
            return -1;
        }
        return (int)n;
    }
}

static int posix_hal_write(const uint8_t *buf, size_t len, uint32_t timeout_ms, void *ud) {
    posix_hal_t *hal = (posix_hal_t *)ud;
    size_t sent = 0U;

    if (g_abort_io_on_stop && g_stop_requested) {
        return -1; /* --rcopy was interrupted */
    }

    while (sent < len) {
        size_t chunk = (hal->pace_us > 0UL) ? 1U : (len - sent);
        ssize_t n = write(hal->tx_fd, &buf[sent], chunk);
        if (n > 0) {
            sent += (size_t)n;
            if (hal->pace_us > 0UL) {
                struct timeval ptv;
                ptv.tv_sec = (time_t)(hal->pace_us / 1000000UL);
                ptv.tv_usec = (suseconds_t)(hal->pace_us % 1000000UL);
                (void)select(0, NULL, NULL, NULL, &ptv);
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

static bool posix_open_pipe(const char *prefix, posix_hal_t *hal) {
    char in_path[512];
    char out_path[512];
    uint8_t drain[256];

    if (strlen(prefix) + 8U >= sizeof(in_path)) {
        cli_error_code(CLI_EXIT_USAGE, "pipe prefix is too long");
        return false;
    }

    /* 86Box Named Pipe (COM) convention: 86Box reads .in and writes .out */
    snprintf(in_path, sizeof(in_path), "%s.in", prefix);
    snprintf(out_path, sizeof(out_path), "%s.out", prefix);

    if (!ensure_fifo(in_path) || !ensure_fifo(out_path)) {
        return false;
    }

    hal->rx_fd = open(out_path, O_RDWR | O_NONBLOCK);
    if (hal->rx_fd < 0) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open %s: %s", out_path, strerror(errno));
        return false;
    }
    hal->tx_fd = open(in_path, O_RDWR | O_NONBLOCK);
    if (hal->tx_fd < 0) {
        cli_error_code(CLI_EXIT_CONNECT, "cannot open %s: %s", in_path, strerror(errno));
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

static bool posix_open_serial(const char *port_path, posix_hal_t *hal) {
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

static void posix_close_hal(posix_hal_t *hal) {
    if (hal->rx_fd >= 0) {
        close(hal->rx_fd);
    }
    if ((hal->tx_fd >= 0) && (hal->tx_fd != hal->rx_fd)) {
        close(hal->tx_fd);
    }
    hal->rx_fd = -1;
    hal->tx_fd = -1;
}

static int run_posix_server(
    const char *port_path,
    const char *pipe_prefix,
    uint8_t max_baud_idx,
    bool echo_mode,
    uint32_t pace_us,
    uint32_t idle_timeout_ms,
    file_drive_set_t *drives,
    file_printer_set_t *printers,
    server_summary_t *summary
) {
    static olnk_server_t srv;
    static server_events_t events;
    uint64_t started_ms;
    posix_hal_t hal;
    olnk_transport_t tr;
    uint64_t last_ms;
    int exit_code = 0;

    hal.rx_fd = -1;
    hal.tx_fd = -1;
    hal.is_serial = false;
    hal.baud = 0UL;
    hal.pace_us = pace_us;

    if (pipe_prefix != NULL) {
        if (!posix_open_pipe(pipe_prefix, &hal)) {
            return cli_fail();
        }
    } else if (port_path != NULL) {
        if (!posix_open_serial(port_path, &hal)) {
            return cli_fail();
        }
    } else {
        return cli_usage_error("no serial port given (use --port <device>)");
    }

    tr.read = posix_hal_read;
    tr.write = posix_hal_write;
    tr.set_baud = posix_hal_set_baud;
    tr.user_data = &hal;

    if (olnk_server_init(&srv, tr, file_drive_set_ops(drives)) != OLNK_OK) {
        posix_close_hal(&hal);
        return 1;
    }
    if (printers != NULL) {
        olnk_server_set_printer(&srv, file_printer_set_ops(printers));
    }
    srv.link.max_baud_idx = max_baud_idx;
    srv.link.local_requires_echo = echo_mode;
    /* Auto-recover back to 9600 bps after idle_timeout_ms of silence (0 = disabled) */
    srv.idle_disconnect_ms = idle_timeout_ms;
    server_events_init(&events, &srv, drives);
    olnk_server_set_event_callback(&srv, on_server_event, &events);

    install_stop_handlers();
    server_print_start(port_path, pipe_prefix, max_baud_idx, echo_mode, pace_us, idle_timeout_ms,
                       drives, printers);

    started_ms = monotonic_ms();
    last_ms = monotonic_ms();
    while (!g_stop_requested) {
        uint8_t buf[64];
        int n = posix_hal_read(buf, sizeof(buf), 20U, &hal);
        uint64_t now_ms = monotonic_ms();
        uint32_t dt_ms = (now_ms >= last_ms) ? (uint32_t)(now_ms - last_ms) : 0UL;
        last_ms = now_ms;

        if (n < 0) {
            if (g_stop_requested) {
                break;
            }
            cli_error_code(CLI_EXIT_CONNECT, "lost the connection to the serial port");
            cli_hint("check the cable and the USB adapter, then start opensvr again");
            exit_code = (int)CLI_EXIT_CONNECT;
            summary->lost_port = true;
            break;
        }
        if (n > 0) {
            olnk_server_feed_bytes(&srv, buf, (size_t)n);
            /* Do not charge disk/V-FAT/serial TX processing time to the next silence tick */
            last_ms = monotonic_ms();
        } else if (dt_ms > 0UL) {
            events.idle_due = (srv.idle_disconnect_ms > 0UL) &&
                              (srv.srv_state == (uint8_t)OLNK_SRV_IDLE_RX) &&
                              (srv.link.current_baud_idx > (uint8_t)OLNK_BAUD_9600) &&
                              ((srv.idle_elapsed_ms + dt_ms) >= srv.idle_disconnect_ms);
            events.in_tick = true;
            olnk_server_tick(&srv, dt_ms);
            events.in_tick = false;
            events.idle_due = false;
        }
    }

    if (cli_verbosity() >= CLI_VERBOSE) {
        if (events.connected) {
            char ts[16];
            srvmsg_timestamp(ts, sizeof(ts));
            events_session_summary(&events, ts, "session at stop");
        }
    }
    server_summary_collect(summary, &events, started_ms);
    posix_close_hal(&hal);
    return exit_code;
}

static int run_posix_rcopy(
    const char *port_path,
    const char *pipe_prefix,
    uint32_t pace_us,
    bool verbose,
    const char *fxb_com_path,
    const char *const *file_paths,
    size_t file_count
) {
    posix_hal_t hal;
    olnk_transport_t tr;
    int rc;

    hal.rx_fd = -1;
    hal.tx_fd = -1;
    hal.is_serial = false;
    hal.baud = 0UL;
    hal.pace_us = pace_us;

    if (pipe_prefix != NULL) {
        if (!posix_open_pipe(pipe_prefix, &hal)) {
            return cli_fail();
        }
    } else if (port_path != NULL) {
        if (!posix_open_serial(port_path, &hal)) {
            return cli_fail();
        }
    } else {
        return cli_usage_error("--rcopy needs a serial port (use --port <device>)");
    }

    tr.read = posix_hal_read;
    tr.write = posix_hal_write;
    tr.set_baud = posix_hal_set_baud;
    tr.user_data = &hal;

    rc = run_rcopy_over_transport(tr, fxb_com_path, file_paths, file_count, verbose);
    posix_close_hal(&hal);
    return rc;
}

#endif /* !_WIN32 */

/* =========================================================================
 * CLI Argument Parsing & Entrypoint
 * ========================================================================= */

#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
/* True if `path` names FXB.COM (any directory, any case): an explicit
 * receiver passed as `--rcopy FXB.COM <files...>` to an embedded build. */
static bool rcopy_is_fxb_path(const char *path) {
    const char *base = path;
    const char *want = "FXB.COM";
    const char *p;
    size_t i;

    for (p = path; *p != '\0'; ++p) {
        if ((*p == '/') || (*p == '\\')) {
            base = p + 1;
        }
    }
    for (i = 0U; want[i] != '\0'; ++i) {
        char c = base[i];
        if ((c >= 'a') && (c <= 'z')) {
            c = (char)(c - 'a' + 'A');
        }
        if (c != want[i]) {
            return false;
        }
    }
    return base[i] == '\0';
}
#endif

/* True for options that take a value (tells "missing value" from "unknown option"). */
static bool option_needs_value(const char *arg) {
    static const char *const names[] = {
        "--port", "--pipe", "--image", "--dir", "--label", "--lpt1", "--lpt2", "--lpt3",
        "--drive", "--baud", "--pace-us", "--idle-timeout", "--rcopy"
    };
    size_t n;
    for (n = 0U; n < (sizeof(names) / sizeof(names[0])); ++n) {
        if (strcmp(arg, names[n]) == 0) {
            return true;
        }
    }
    return false;
}

int main(int argc, char **argv) {
    static file_drive_set_t drives;
    static file_printer_set_t printers;
    const char *port_path = NULL;
    const char *pipe_prefix = NULL;
    const char *volume_label = NULL;
    const char *lpt_paths[OLNK_MAX_LPTS] = { NULL, NULL, NULL };
    const char *image_paths[OLNK_MAX_DRIVES];
    uint8_t image_units[OLNK_MAX_DRIVES];
    bool image_is_dir[OLNK_MAX_DRIVES];
    server_summary_t summary;
    size_t image_count = 0U;
    bool has_lpt = false;
    uint8_t next_auto_unit = 0U;
    uint32_t max_baud = 115200UL;
    uint8_t max_baud_idx = (uint8_t)OLNK_BAUD_115200;
    uint32_t pace_us = 0UL;
    uint32_t idle_timeout_ms = 60000UL;
    const char *rcopy_fxb_path = NULL;
    bool rcopy_mode = false;
    const char *rcopy_files[32];
    size_t rcopy_file_count = 0U;
    bool read_only = false;
    bool echo_mode = true;
    bool verbose = false;
    int i;
    size_t k;

    cli_set_program("opensvr");
    if (argc < 2) {
        server_help_print_short_usage(stderr);
        return (int)CLI_EXIT_USAGE;
    }
    memset(&drives, 0, sizeof(drives));
    memset(&printers, 0, sizeof(printers));

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--version") == 0) {
            cli_print_version();
            return 0;
        }
        if (strcmp(argv[i], "--self-test") == 0) {
            return run_self_test();
        }
        if ((strcmp(argv[i], "--help") == 0) || (strcmp(argv[i], "-h") == 0)) {
            server_help_print_full(stdout);
            return 0;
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
        } else if ((strcmp(argv[i], "--image") == 0) && ((i + 1) < argc)) {
            if (image_count < OLNK_MAX_DRIVES) {
                image_units[image_count] = next_auto_unit++;
                image_paths[image_count] = argv[++i];
                image_is_dir[image_count] = false;
                image_count += 1U;
            }
        } else if ((strcmp(argv[i], "--dir") == 0) && ((i + 1) < argc)) {
            if (image_count < OLNK_MAX_DRIVES) {
                image_units[image_count] = next_auto_unit++;
                image_paths[image_count] = argv[++i];
                image_is_dir[image_count] = true;
                image_count += 1U;
            }
        } else if ((strcmp(argv[i], "--label") == 0) && ((i + 1) < argc)) {
            volume_label = argv[++i];
        } else if ((strcmp(argv[i], "--lpt1") == 0) && ((i + 1) < argc)) {
            lpt_paths[0] = argv[++i];
            has_lpt = true;
        } else if ((strcmp(argv[i], "--lpt2") == 0) && ((i + 1) < argc)) {
            lpt_paths[1] = argv[++i];
            has_lpt = true;
        } else if ((strcmp(argv[i], "--lpt3") == 0) && ((i + 1) < argc)) {
            lpt_paths[2] = argv[++i];
            has_lpt = true;
        } else if ((strcmp(argv[i], "--drive") == 0) && ((i + 1) < argc)) {
            const char *spec = argv[++i];
            if ((spec[0] != '\0') && (spec[1] == ':') && (spec[2] != '\0')) {
                char c = spec[0];
                uint8_t u;
                if ((c >= 'a') && (c <= 'z')) {
                    c = (char)(c - 'a' + 'A');
                }
                if ((c < 'A') || (c > 'Z')) {
                    return cli_usage_error("invalid drive letter in '%s'", spec);
                }
                u = (uint8_t)(c - 'A');
                if (image_count < OLNK_MAX_DRIVES) {
                    image_units[image_count] = u;
                    image_paths[image_count] = &spec[2];
                    image_is_dir[image_count] = file_drive_path_is_dir(&spec[2]);
                    image_count += 1U;
                }
            } else {
                return cli_usage_error("expected --drive <L>:<path>, got '%s'", spec);
            }
        } else if ((strcmp(argv[i], "--baud") == 0) && ((i + 1) < argc)) {
            max_baud = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (!olnk_bps_to_baud_index(max_baud, &max_baud_idx)) {
                cli_error_code(CLI_EXIT_USAGE, "unsupported baud rate %lu", (unsigned long)max_baud);
                cli_hint("use one of 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200");
                cli_hint("run 'opensvr --help' for usage");
                return (int)CLI_EXIT_USAGE;
            }
        } else if (strcmp(argv[i], "--read-only") == 0) {
            read_only = true;
        } else if (strcmp(argv[i], "--burst") == 0) {
            echo_mode = false;
        } else if ((strcmp(argv[i], "--pace-us") == 0) && ((i + 1) < argc)) {
            pace_us = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if ((strcmp(argv[i], "--idle-timeout") == 0) && ((i + 1) < argc)) {
            idle_timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if ((strcmp(argv[i], "--rcopy") == 0) && ((i + 1) < argc)) {
            rcopy_mode = true;
#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
            /* An explicit receiver (`--rcopy FXB.COM files...`) overrides the
             * embedded copy, so the documented syntax keeps working. */
            if (rcopy_is_fxb_path(argv[i + 1])) {
                rcopy_fxb_path = argv[++i];
            }
#else
            /* No embedded receiver: the first argument is always FXB.COM. */
            rcopy_fxb_path = argv[++i];
#endif
            while (((i + 1) < argc) && (argv[i + 1][0] != '-')) {
                if (rcopy_file_count < (sizeof(rcopy_files) / sizeof(rcopy_files[0]))) {
                    rcopy_files[rcopy_file_count++] = argv[++i];
                } else {
                    ++i;
                }
            }
            if (rcopy_file_count == 0U) {
                return cli_usage_error("--rcopy needs at least one file to send");
            }
        } else {
            if (argv[i][0] != '-') {
                return cli_usage_error("unexpected argument '%s'", argv[i]);
            }
            if (option_needs_value(argv[i])) {
                return cli_usage_error("option '%s' needs a value", argv[i]);
            }
            return cli_usage_error("unknown option '%s'", argv[i]);
        }
    }

    verbose = (cli_verbosity() >= CLI_VERBOSE);

    if ((port_path == NULL) && (pipe_prefix == NULL)) {
        return cli_usage_error("no serial port given (use --port <device>)");
    }

    if (rcopy_mode) {
        int rc;
#if defined(_WIN32)
        rc = run_win32_rcopy(
            port_path,
            pipe_prefix,
            pace_us,
            verbose,
            rcopy_fxb_path,
            rcopy_files,
            rcopy_file_count
        );
        mark_shutdown_done();
        return rc;
#else
        rc = run_posix_rcopy(
            port_path,
            pipe_prefix,
            pace_us,
            verbose,
            rcopy_fxb_path,
            rcopy_files,
            rcopy_file_count
        );
        mark_shutdown_done();
        return rc;
#endif
    }

    if ((image_count == 0U) && !has_lpt) {
        return cli_usage_error("nothing to share (use --dir <folder>, --image <file> or --lpt1 <file>)");
    }

    for (k = 0U; k < OLNK_MAX_LPTS; ++k) {
        if (lpt_paths[k] != NULL) {
            if (!file_printer_attach(&printers, (uint8_t)k, lpt_paths[k])) {
                file_printer_set_close(&printers);
                return cli_fail();
            }
        }
    }

    for (k = 0U; k < image_count; ++k) {
        bool ok = image_is_dir[k]
                      ? file_drive_attach_dir(&drives, image_units[k], image_paths[k], read_only, volume_label)
                      : file_drive_attach(&drives, image_units[k], image_paths[k], read_only);
        if (!ok) {
            file_drive_set_close(&drives);
            file_printer_set_close(&printers);
            return cli_fail();
        }
    }

    memset(&summary, 0, sizeof(summary));
    vfat_dir_set_warn_handler(on_vfat_warning);

#if defined(_WIN32)
    {
        int rc = run_win32_server(
            port_path,
            pipe_prefix,
            max_baud_idx,
            echo_mode,
            pace_us,
            idle_timeout_ms,
            &drives,
            &printers,
            &summary
        );
        /* Save --dir changes to the host folders and close the spool files. */
        file_drive_set_close(&drives);
        file_printer_set_close(&printers);
        mark_shutdown_done();
        print_stop_line(&summary);
        return rc;
    }
#else
    {
        int rc = run_posix_server(
            port_path,
            pipe_prefix,
            max_baud_idx,
            echo_mode,
            pace_us,
            idle_timeout_ms,
            &drives,
            &printers,
            &summary
        );
        /* Save --dir changes to the host folders and close the spool files. */
        file_drive_set_close(&drives);
        file_printer_set_close(&printers);
        mark_shutdown_done();
        print_stop_line(&summary);
        return rc;
    }
#endif
}
