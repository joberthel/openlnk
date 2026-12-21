/* cleanroom/desktop/client_fat.c
 *
 * Remote FAT12 / FAT16 filesystem engine used by openlnk over olnk_client_*
 * sector reads and writes.
 */

#include "client_fat.h"
#include "cli_out.h"
#include "cli_progress.h"
#include "cli_xfer.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int (*g_stop_check)(void) = NULL;
static uint64_t g_progress_base = 0U;

void client_fat_set_stop_check(int (*fn)(void)) {
    g_stop_check = fn;
}

void client_fat_set_progress_base(uint64_t base) {
    g_progress_base = base;
}

static bool fat_stopped(void) {
    return (g_stop_check != NULL) && (g_stop_check() != 0);
}

bool parse_unit_spec(const char *spec, uint8_t *out_unit) {
    if ((spec == NULL) || (spec[0] == '\0')) {
        return false;
    }
    if (isalpha((unsigned char)spec[0]) &&
        ((spec[1] == '\0') || ((spec[1] == ':') && (spec[2] == '\0')))) {
        char c = (char)toupper((unsigned char)spec[0]);
        *out_unit = (uint8_t)(c - 'A');
        return true;
    }
    {
        char *end = NULL;
        unsigned long v = strtoul(spec, &end, 10);
        if ((end != spec) && (*end == '\0') && (v < OLNK_MAX_DRIVES)) {
            *out_unit = (uint8_t)v;
            return true;
        }
    }
    return false;
}

/* A remote path may start with a drive letter ("D:\\DOS\\EDIT.COM",
 * "d:/dos/edit.com", "D:"); it then overrides the unit from --unit or the
 * shell. Returns the path after the "X:" and any leading '\\' or '/'
 * (all remote paths are from the root), and updates *unit. */
const char *split_drive(const char *path, uint8_t *unit) {
    if (path == NULL) {
        return NULL;
    }
    if (isalpha((unsigned char)path[0]) && (path[1] == ':')) {
        *unit = (uint8_t)(toupper((unsigned char)path[0]) - 'A');
        path = &path[2];
    }
    while ((*path == '\\') || (*path == '/')) {
        ++path;
    }
    return path;
}

const char *dos_err_name(uint16_t status) {
    if ((status & OLNK_DOS_STATUS_ERROR) == 0U) {
        return "OK";
    }
    switch (status & 0x00FFU) {
        case OLNK_DOS_ERR_WRITE_PROTECT:    return "WRITE_PROTECT";
        case OLNK_DOS_ERR_UNKNOWN_UNIT:     return "UNKNOWN_UNIT";
        case OLNK_DOS_ERR_DRIVE_NOT_READY:  return "DRIVE_NOT_READY";
        case OLNK_DOS_ERR_UNKNOWN_COMMAND:  return "UNKNOWN_COMMAND";
        case OLNK_DOS_ERR_CRC_ERROR:        return "CRC_ERROR";
        case OLNK_DOS_ERR_BAD_REQ_LENGTH:   return "BAD_REQ_LENGTH";
        case OLNK_DOS_ERR_SEEK_ERROR:       return "SEEK_ERROR";
        case OLNK_DOS_ERR_UNKNOWN_MEDIA:    return "UNKNOWN_MEDIA";
        case OLNK_DOS_ERR_SECTOR_NOT_FOUND: return "SECTOR_NOT_FOUND";
        case OLNK_DOS_ERR_WRITE_FAULT:      return "WRITE_FAULT";
        case OLNK_DOS_ERR_READ_FAULT:       return "READ_FAULT";
        case OLNK_DOS_ERR_INVALID_DISK_CHG: return "INVALID_DISK_CHANGE";
        default:                            return "GENERAL_FAILURE";
    }
}

/* Reports a failed sector read/write (transport failure or DOS error status);
 * returns true if the operation failed. */
bool sector_io_bad(olnk_status_t st, const olnk_sector_io_resp_t *ior, const char *what) {
    if (st != OLNK_OK) {
        cli_error_code(CLI_EXIT_CONNECT, "lost contact with the server while %s", what);
        cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
        return true;
    }
    if ((ior->status & OLNK_DOS_STATUS_ERROR) != 0U) {
        cli_error("the server reported an error while %s (%s, status 0x%04X)", what,
                  dos_err_name(ior->status), (unsigned int)ior->status);
        return true;
    }
    return false;
}


bool remote_fat_init_from_bpb(
    uint8_t unit,
    const olnk_dos_bpb_t *bpb,
    remote_fat_vol_t *vol
) {
    uint32_t data_sectors;
    uint32_t clusters;

    memset(vol, 0, sizeof(*vol));
    vol->unit = unit;

    {
        uint16_t b = bpb->bytes_per_sector;
        if ((b < CLI_MIN_BPS) || (b > CLI_MAX_BPS) || ((b & (uint16_t)(b - 1U)) != 0U)) {
            cli_error("drive %c: (unit %u) reports unsupported sector size %u "
                    "(need a power of two in %u..%u)",
                    (char)('A' + (char)unit), (unsigned int)unit, (unsigned int)b,
                    (unsigned int)CLI_MIN_BPS, (unsigned int)CLI_MAX_BPS);
            return false;
        }
        if ((bpb->sectors_per_cluster == 0U) || (bpb->num_fats == 0U) ||
            (bpb->sectors_per_fat == 0U) || (bpb->reserved_sectors == 0U)) {
            cli_error("drive %c: (unit %u) reports an invalid BPB "
                    "(sectors/cluster=%u fats=%u sectors/FAT=%u reserved=%u)",
                    (char)('A' + (char)unit), (unsigned int)unit,
                    (unsigned int)bpb->sectors_per_cluster,
                    (unsigned int)bpb->num_fats,
                    (unsigned int)bpb->sectors_per_fat,
                    (unsigned int)bpb->reserved_sectors);
            return false;
        }
    }
    vol->bpb = *bpb;
    vol->bps = bpb->bytes_per_sector;
    vol->total_sectors = (bpb->total_sectors_16 != 0U)
                             ? (uint32_t)bpb->total_sectors_16
                             : bpb->total_sectors_32;
    vol->fat_start_lba = (uint32_t)bpb->reserved_sectors;
    vol->root_start_lba = vol->fat_start_lba +
                          (uint32_t)bpb->num_fats * (uint32_t)bpb->sectors_per_fat;
    vol->root_sectors = ((uint32_t)bpb->root_entries * 32UL + (uint32_t)vol->bps - 1UL) /
                        (uint32_t)vol->bps;
    vol->data_start_lba = vol->root_start_lba + vol->root_sectors;

    data_sectors = (vol->total_sectors > vol->data_start_lba)
                       ? (vol->total_sectors - vol->data_start_lba)
                       : 0UL;
    clusters = (bpb->sectors_per_cluster != 0U)
                   ? (data_sectors / (uint32_t)bpb->sectors_per_cluster)
                   : 0UL;
    vol->is_fat12 = (clusters < 4085UL);
    {
        uint32_t fat_bytes = (uint32_t)bpb->sectors_per_fat * (uint32_t)vol->bps;
        uint32_t fat_limit = vol->is_fat12
                                 ? ((fat_bytes * 2UL) / 3UL)
                                 : (fat_bytes / 2UL);
        uint32_t data_max = (clusters >= 1UL) ? (clusters + 1UL) : 1UL;
        uint32_t spec_max = vol->is_fat12 ? 0x0FF6UL : 0xFFF6UL;
        vol->max_cluster = data_max;
        if ((fat_limit > 0UL) && ((fat_limit - 1UL) < vol->max_cluster)) {
            vol->max_cluster = fat_limit - 1UL;
        }
        if (spec_max < vol->max_cluster) {
            vol->max_cluster = spec_max;
        }
    }
    vol->fat_cache_secs = 0U;
    return true;
}

bool remote_fat_mount(olnk_client_t *cli, uint8_t unit, remote_fat_vol_t *vol) {
    olnk_build_bpb_resp_t bresp;
    olnk_media_check_resp_t mresp;

    /* Run MEDIA_CHECK first (mirrors MS-DOS block driver sequence before BUILD_BPB) */
    if (olnk_client_media_check(cli, unit, 0xF8U, &mresp) != OLNK_OK) {
        cli_error_code(CLI_EXIT_CONNECT, "lost contact with the server while reading drive %c:",
                       (char)('A' + (char)unit));
        cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
        return false;
    }
    if (((mresp.status & OLNK_DOS_STATUS_ERROR) != 0U) &&
        ((mresp.status & 0x00FFU) == OLNK_DOS_ERR_DRIVE_NOT_READY)) {
        cli_error("cannot read drive %c: (%s, status 0x%04X)",
                  (char)('A' + (char)unit), dos_err_name(mresp.status),
                  (unsigned int)mresp.status);
        return false;
    }

    if (olnk_client_build_bpb(cli, unit, 0xF8U, &bresp) != OLNK_OK) {
        cli_error_code(CLI_EXIT_CONNECT, "lost contact with the server while reading drive %c:",
                       (char)('A' + (char)unit));
        cli_hint("check the cable and that opensvr (or INTERSVR) is still running");
        return false;
    }
    if (((bresp.status & OLNK_DOS_STATUS_ERROR) != 0U) || (!bresp.has_bpb)) {
        if (((bresp.status & OLNK_DOS_STATUS_ERROR) != 0U) &&
            ((bresp.status & 0x00FFU) == OLNK_DOS_ERR_UNKNOWN_UNIT)) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "the server has no drive %c:", (char)('A' + (char)unit));
            cli_hint("run 'openlnk info' to list the drives the server shares");
        } else {
            cli_error("cannot read drive %c: (%s, status 0x%04X)",
                      (char)('A' + (char)unit), dos_err_name(bresp.status),
                      (unsigned int)bresp.status);
        }
        return false;
    }

    return remote_fat_init_from_bpb(unit, &bresp.bpb, vol);
}

bool remote_fat_next_cluster(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t cluster,
    uint16_t *out_next
) {
    uint32_t fat_byte_off = vol->is_fat12
                                ? (((uint32_t)cluster * 3UL) / 2UL)
                                : ((uint32_t)cluster * 2UL);
    uint32_t fat_sec = vol->fat_start_lba + (fat_byte_off / (uint32_t)vol->bps);
    uint32_t off_in_sec = fat_byte_off % (uint32_t)vol->bps;
    uint16_t need_secs = ((off_in_sec + 1U) >= (uint32_t)vol->bps) ? 2U : 1U;
    uint16_t raw_val;

    if ((vol->fat_cache_secs == 0U) ||
        (fat_sec < vol->fat_cache_lba) ||
        ((fat_sec + (uint32_t)need_secs) > (vol->fat_cache_lba + (uint32_t)vol->fat_cache_secs))) {
        olnk_sector_io_resp_t ior;
        uint32_t max_fat_end = vol->fat_start_lba + (uint32_t)vol->bpb.sectors_per_fat;
        uint16_t to_read = ((fat_sec + 2UL) <= max_fat_end) ? 2U : 1U;
        if (sector_io_bad(olnk_client_read_sectors(
                 cli, vol->unit, vol->bpb.media_descriptor, fat_sec, to_read, vol->bps,
                 vol->fat_cache, (uint32_t)sizeof(vol->fat_cache), &ior), &ior, "reading from the drive")) {
            return false;
        }
        vol->fat_cache_lba = fat_sec;
        vol->fat_cache_secs = to_read;
    }

    {
        size_t idx = (size_t)((fat_sec - vol->fat_cache_lba) * (uint32_t)vol->bps + off_in_sec);
        raw_val = olnk_read_u16_le(&vol->fat_cache[idx]);
    }

    if (vol->is_fat12) {
        *out_next = ((cluster & 1U) != 0U) ? (uint16_t)(raw_val >> 4U) : (uint16_t)(raw_val & 0x0FFFU);
    } else {
        *out_next = raw_val;
    }
    return true;
}

static bool remote_fat_is_eof(const remote_fat_vol_t *vol, uint16_t cluster) {
    if ((cluster < 2U) || ((uint32_t)cluster > vol->max_cluster)) {
        return true; /* free/reserved/bad/out-of-range: never walk it */
    }
    return vol->is_fat12 ? (cluster >= 0x0FF8U) : (cluster >= 0xFFF8U);
}

static uint16_t remote_fat_eof_val(const remote_fat_vol_t *vol) {
    return vol->is_fat12 ? 0x0FFFU : 0xFFFFU;
}

bool remote_fat_set_cluster(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t cluster,
    uint16_t value
) {
    uint8_t buf[CLI_MAX_BPS * 2U];
    uint32_t fat_byte_off;
    uint32_t sec_off;
    uint32_t sec_lba;
    uint32_t off_in_sec;
    uint16_t need_secs;
    uint16_t i;
    uint8_t fat_idx;
    bool cache_hit;
    olnk_sector_io_resp_t ior;

    if ((cluster < 2U) || ((uint32_t)cluster > vol->max_cluster)) {
        return false;
    }

    fat_byte_off = vol->is_fat12
                       ? (((uint32_t)cluster * 3UL) / 2UL)
                       : ((uint32_t)cluster * 2UL);
    sec_off = fat_byte_off / (uint32_t)vol->bps;
    sec_lba = vol->fat_start_lba + sec_off;
    off_in_sec = fat_byte_off % (uint32_t)vol->bps;
    need_secs = ((off_in_sec + 1UL) >= (uint32_t)vol->bps) ? 2U : 1U;
    if ((sec_off + (uint32_t)need_secs) > (uint32_t)vol->bpb.sectors_per_fat) {
        need_secs = 1U;
    }

    cache_hit = (vol->fat_cache_secs != 0U) &&
                (sec_lba >= vol->fat_cache_lba) &&
                ((sec_lba + (uint32_t)need_secs) <= (vol->fat_cache_lba + (uint32_t)vol->fat_cache_secs));
    if (cache_hit) {
        size_t cidx = (size_t)((sec_lba - vol->fat_cache_lba) * (uint32_t)vol->bps);
        memcpy(buf, &vol->fat_cache[cidx], (size_t)need_secs * (size_t)vol->bps);
    } else if (sector_io_bad(olnk_client_read_sectors(
                    cli, vol->unit, vol->bpb.media_descriptor,
                    sec_lba, need_secs, vol->bps,
                    buf, (uint32_t)sizeof(buf), &ior), &ior, "reading from the drive")) {
        return false;
    }

    if (vol->is_fat12) {
        uint16_t raw = olnk_read_u16_le(&buf[off_in_sec]);
        if ((cluster & 1U) != 0U) {
            raw = (uint16_t)((raw & 0x000FU) | (((uint32_t)(value & 0x0FFFU) << 4U) & 0xFFF0U));
        } else {
            raw = (uint16_t)((raw & 0xF000U) | (value & 0x0FFFU));
        }
        olnk_write_u16_le(&buf[off_in_sec], raw);
    } else {
        olnk_write_u16_le(&buf[off_in_sec], value);
    }

    for (fat_idx = 0U; fat_idx < vol->bpb.num_fats; ++fat_idx) {
        uint32_t target_lba = vol->fat_start_lba +
                              ((uint32_t)fat_idx * (uint32_t)vol->bpb.sectors_per_fat) +
                              sec_off;
        if (sector_io_bad(olnk_client_write_sectors_checked(
                 cli, vol->unit, vol->bpb.media_descriptor,
                 target_lba, need_secs, vol->bps, buf, (uint32_t)sizeof(buf), false, &ior), &ior, "writing to the drive")) {
            vol->fat_cache_secs = 0U;
            return false;
        }
    }

    /* Keep any overlapping sectors in the FAT cache up to date. */
    if (vol->fat_cache_secs != 0U) {
        for (i = 0U; i < need_secs; ++i) {
            uint32_t lba = sec_lba + (uint32_t)i;
            if ((lba >= vol->fat_cache_lba) &&
                (lba < (vol->fat_cache_lba + (uint32_t)vol->fat_cache_secs))) {
                size_t cidx = (size_t)((lba - vol->fat_cache_lba) * (uint32_t)vol->bps);
                memcpy(&vol->fat_cache[cidx], &buf[(size_t)i * (size_t)vol->bps], (size_t)vol->bps);
            }
        }
    }
    return true;
}

typedef struct {
    uint8_t *buf;
    uint8_t *loaded;
    uint8_t *dirty;
    uint32_t spf;
    uint16_t bps;
    uint16_t max_secs;
} fat_txn_t;

static void fat_txn_free(fat_txn_t *txn) {
    free(txn->buf);
    free(txn->loaded);
    free(txn->dirty);
    memset(txn, 0, sizeof(*txn));
}

static bool fat_txn_init(fat_txn_t *txn, const remote_fat_vol_t *vol, uint16_t max_secs) {
    uint32_t spf = (uint32_t)vol->bpb.sectors_per_fat;
    uint32_t bps = (uint32_t)vol->bps;

    memset(txn, 0, sizeof(*txn));
    if ((spf == 0UL) || (bps == 0UL) || (spf > (0x400000UL / bps))) {
        cli_error("unsupported FAT size (%lu sectors x %lu bytes)",
                  (unsigned long)spf, (unsigned long)bps);
        return false;
    }

    txn->buf = (uint8_t *)calloc((size_t)spf * (size_t)bps, 1U);
    txn->loaded = (uint8_t *)calloc((size_t)spf, 1U);
    txn->dirty = (uint8_t *)calloc((size_t)spf, 1U);
    if ((txn->buf == NULL) || (txn->loaded == NULL) || (txn->dirty == NULL)) {
        fat_txn_free(txn);
        cli_error("out of memory while allocating FAT buffer");
        return false;
    }
    txn->spf = spf;
    txn->bps = vol->bps;
    txn->max_secs = (max_secs > 0U) ? max_secs : 1U;
    return true;
}

static bool fat_txn_ensure_sector(
    olnk_client_t *cli,
    const remote_fat_vol_t *vol,
    fat_txn_t *txn,
    uint32_t sec_off
) {
    uint32_t count;
    uint32_t i;
    olnk_sector_io_resp_t ior;

    if (sec_off >= txn->spf) {
        return false;
    }
    if (txn->loaded[sec_off] != 0U) {
        return true;
    }

    count = 1UL;
    while ((count < (uint32_t)txn->max_secs) &&
           ((sec_off + count) < txn->spf) &&
           (txn->loaded[sec_off + count] == 0U)) {
        count += 1UL;
    }

    if (sector_io_bad(olnk_client_read_sectors(
             cli, vol->unit, vol->bpb.media_descriptor,
             vol->fat_start_lba + sec_off, (uint16_t)count, vol->bps,
             &txn->buf[(size_t)sec_off * (size_t)vol->bps],
             count * (uint32_t)vol->bps, &ior), &ior, "reading from the drive")) {
        return false;
    }

    for (i = 0UL; i < count; ++i) {
        txn->loaded[sec_off + i] = 1U;
    }
    return true;
}

static bool fat_txn_get(
    olnk_client_t *cli,
    const remote_fat_vol_t *vol,
    fat_txn_t *txn,
    uint16_t cluster,
    uint16_t *out_val
) {
    uint32_t fat_byte_off = vol->is_fat12
                                ? (((uint32_t)cluster * 3UL) / 2UL)
                                : ((uint32_t)cluster * 2UL);
    uint32_t sec_off = fat_byte_off / (uint32_t)vol->bps;
    uint32_t off_in_sec = fat_byte_off % (uint32_t)vol->bps;
    uint16_t raw;

    if (!fat_txn_ensure_sector(cli, vol, txn, sec_off)) {
        return false;
    }
    if (((off_in_sec + 1UL) >= (uint32_t)vol->bps) && ((sec_off + 1UL) < txn->spf)) {
        if (!fat_txn_ensure_sector(cli, vol, txn, sec_off + 1UL)) {
            return false;
        }
    }

    raw = olnk_read_u16_le(&txn->buf[fat_byte_off]);
    if (vol->is_fat12) {
        *out_val = ((cluster & 1U) != 0U) ? (uint16_t)(raw >> 4U) : (uint16_t)(raw & 0x0FFFU);
    } else {
        *out_val = raw;
    }
    return true;
}

static bool fat_txn_set(
    olnk_client_t *cli,
    const remote_fat_vol_t *vol,
    fat_txn_t *txn,
    uint16_t cluster,
    uint16_t value
) {
    uint32_t fat_byte_off = vol->is_fat12
                                ? (((uint32_t)cluster * 3UL) / 2UL)
                                : ((uint32_t)cluster * 2UL);
    uint32_t sec_off = fat_byte_off / (uint32_t)vol->bps;
    uint32_t off_in_sec = fat_byte_off % (uint32_t)vol->bps;
    bool straddles = ((off_in_sec + 1UL) >= (uint32_t)vol->bps) && ((sec_off + 1UL) < txn->spf);

    if (!fat_txn_ensure_sector(cli, vol, txn, sec_off)) {
        return false;
    }
    if (straddles && !fat_txn_ensure_sector(cli, vol, txn, sec_off + 1UL)) {
        return false;
    }

    if (vol->is_fat12) {
        uint16_t raw = olnk_read_u16_le(&txn->buf[fat_byte_off]);
        if ((cluster & 1U) != 0U) {
            raw = (uint16_t)((raw & 0x000FU) | (((uint32_t)(value & 0x0FFFU) << 4U) & 0xFFF0U));
        } else {
            raw = (uint16_t)((raw & 0xF000U) | (value & 0x0FFFU));
        }
        olnk_write_u16_le(&txn->buf[fat_byte_off], raw);
    } else {
        olnk_write_u16_le(&txn->buf[fat_byte_off], value);
    }

    txn->dirty[sec_off] = 1U;
    if (straddles) {
        txn->dirty[sec_off + 1UL] = 1U;
    }
    return true;
}

static bool fat_txn_flush(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    const fat_txn_t *txn
) {
    uint8_t fat_idx;
    uint16_t i;
    olnk_sector_io_resp_t ior;

    for (fat_idx = 0U; fat_idx < vol->bpb.num_fats; ++fat_idx) {
        uint32_t fat_base = vol->fat_start_lba + ((uint32_t)fat_idx * txn->spf);
        uint32_t sec_off = 0UL;

        while (sec_off < txn->spf) {
            uint32_t run_len = 0UL;
            if (txn->dirty[sec_off] == 0U) {
                sec_off += 1UL;
                continue;
            }
            while (((sec_off + run_len) < txn->spf) &&
                   (run_len < (uint32_t)txn->max_secs) &&
                   (txn->dirty[sec_off + run_len] != 0U)) {
                run_len += 1UL;
            }
            if (sector_io_bad(olnk_client_write_sectors_checked(
                     cli, vol->unit, vol->bpb.media_descriptor,
                     fat_base + sec_off, (uint16_t)run_len, vol->bps,
                     &txn->buf[(size_t)sec_off * (size_t)vol->bps],
                     run_len * (uint32_t)vol->bps, false, &ior), &ior,
                     "writing to the drive")) {
                vol->fat_cache_secs = 0U;
                return false;
            }
            sec_off += run_len;
        }
    }

    /* Keep any overlapping sectors in the FAT cache up to date. */
    if (vol->fat_cache_secs != 0U) {
        for (i = 0U; i < vol->fat_cache_secs; ++i) {
            uint32_t lba = vol->fat_cache_lba + (uint32_t)i;
            if ((lba >= vol->fat_start_lba) && (lba < (vol->fat_start_lba + txn->spf))) {
                uint32_t sec_off = lba - vol->fat_start_lba;
                if (txn->dirty[sec_off] != 0U) {
                    memcpy(&vol->fat_cache[(size_t)i * (size_t)vol->bps],
                           &txn->buf[(size_t)sec_off * (size_t)vol->bps],
                           (size_t)vol->bps);
                }
            }
        }
    }
    return true;
}

static bool remote_fat_alloc_cluster(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t hint,
    uint16_t *out_cluster
) {
    uint32_t total;
    uint32_t start;
    uint32_t step;

    if (vol->max_cluster < 2UL) {
        cli_error("no data clusters available on volume");
        return false;
    }

    total = vol->max_cluster - 1UL;
    if (vol->alloc_hint > hint) {
        hint = vol->alloc_hint;
    }
    start = ((hint >= 2U) && ((uint32_t)hint <= vol->max_cluster))
                ? (uint32_t)(hint - 2U)
                : 0UL;

    for (step = 0UL; step < total; ++step) {
        uint16_t cand = (uint16_t)(2UL + ((start + step) % total));
        uint16_t val = 0U;
        if (!remote_fat_next_cluster(cli, vol, cand, &val)) {
            return false;
        }
        if (val == 0U) {
            if (!remote_fat_set_cluster(cli, vol, cand, remote_fat_eof_val(vol))) {
                return false;
            }
            *out_cluster = cand;
            vol->alloc_hint = (uint16_t)(cand + 1U);
            return true;
        }
    }

    cli_error("remote volume is full (no free clusters)");
    return false;
}

bool remote_fat_free_chain(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t start_cluster
) {
    uint16_t cur = start_cluster;
    uint32_t guard = 0UL;

    while ((cur >= 2U) && (!remote_fat_is_eof(vol, cur)) && (guard <= vol->max_cluster)) {
        uint16_t next = 0U;
        if (!remote_fat_next_cluster(cli, vol, cur, &next)) {
            return false;
        }
        if (!remote_fat_set_cluster(cli, vol, cur, 0U)) {
            return false;
        }
        cur = next;
        guard += 1UL;
    }
    return true;
}

static void format_83_name(const uint8_t ent[32], char out[16]) {
    size_t pos = 0U;
    size_t i;
    size_t name_end = 8U;
    size_t ext_end = 11U;

    while ((name_end > 0U) && (ent[name_end - 1U] == ' ')) {
        name_end -= 1U;
    }
    while ((ext_end > 8U) && (ent[ext_end - 1U] == ' ')) {
        ext_end -= 1U;
    }

    for (i = 0U; i < name_end; ++i) {
        out[pos++] = (char)ent[i];
    }
    if (ext_end > 8U) {
        out[pos++] = '.';
        for (i = 8U; i < ext_end; ++i) {
            out[pos++] = (char)ent[i];
        }
    }
    out[pos] = '\0';
}

/* Name for display: a first byte 0x05 stands for 0xE5, and bytes >= 0x80 (OEM characters)
 * are shown as '?' so that columns stay aligned. Lookups use the raw bytes. */
static void format_83_display(const uint8_t ent[32], char out[16]) {
    size_t i;
    uint8_t raw[32];

    memcpy(raw, ent, sizeof(raw));
    if (raw[0] == 0x05U) {
        raw[0] = 0xE5U;
    }
    format_83_name(raw, out);
    for (i = 0U; out[i] != '\0'; ++i) {
        if (((unsigned char)out[i] >= 0x80U) || ((unsigned char)out[i] < 0x20U)) {
            out[i] = '?';
        }
    }
}

void make_83_pattern(const char *comp, uint8_t pat[11]) {
    size_t i = 0U;
    size_t dst = 0U;
    memset(pat, ' ', 11U);
    while ((comp[i] != '\0') && (comp[i] != '.') && (dst < 8U)) {
        pat[dst++] = (uint8_t)toupper((unsigned char)comp[i++]);
    }
    while ((comp[i] != '\0') && (comp[i] != '.')) {
        ++i;
    }
    if (comp[i] == '.') {
        ++i;
        dst = 8U;
        while ((comp[i] != '\0') && (dst < 11U)) {
            pat[dst++] = (uint8_t)toupper((unsigned char)comp[i++]);
        }
    }
}

/* Scans one directory. With match_83 set, looks for that entry (-> out_match).
 * Without it, every entry except the volume label is appended to `list`. */
bool scan_dir_impl(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster, /* 0 = root directory */
    const uint8_t *match_83,
    fat_dirent_t *out_match,
    view_list_t *list
) {
    static uint8_t sec_buf[CLI_MAX_BPS];
    uint16_t cur_cluster = dir_cluster;
    uint32_t sec_idx = 0UL;
    uint32_t clusters_seen = 0UL; /* a damaged folder can have a cluster chain that loops */

    if (out_match != NULL) {
        memset(out_match, 0, sizeof(*out_match));
    }

    for (;;) {
        uint32_t lba;
        olnk_sector_io_resp_t ior;
        size_t off;

        if (dir_cluster == 0U) {
            if (sec_idx >= vol->root_sectors) {
                break;
            }
            lba = vol->root_start_lba + sec_idx;
            sec_idx += 1UL;
        } else {
            if (remote_fat_is_eof(vol, cur_cluster)) {
                break;
            }
            lba = vol->data_start_lba +
                  ((uint32_t)(cur_cluster - 2U) * (uint32_t)vol->bpb.sectors_per_cluster) +
                  sec_idx;
            sec_idx += 1UL;
            if (sec_idx >= (uint32_t)vol->bpb.sectors_per_cluster) {
                sec_idx = 0UL;
                if (++clusters_seen > vol->max_cluster) {
                    cli_error("a folder on the drive is damaged (its cluster chain loops)");
                    return false;
                }
                if (!remote_fat_next_cluster(cli, vol, cur_cluster, &cur_cluster)) {
                    return false;
                }
            }
        }

        if (sector_io_bad(olnk_client_read_sectors(
                 cli, vol->unit, vol->bpb.media_descriptor, lba, 1U, vol->bps,
                 sec_buf, (uint32_t)sizeof(sec_buf), &ior), &ior, "reading from the drive")) {
            return false;
        }

        for (off = 0U; (off + 32U) <= (size_t)vol->bps; off += 32U) {
            const uint8_t *ent = &sec_buf[off];
            uint8_t attr = ent[11];
            if (ent[0] == 0x00U) {
                goto done_scan;
            }
            if ((ent[0] == 0xE5U) || (attr == 0x0FU) || ((attr & 0x08U) != 0U)) {
                continue;
            }

            if (match_83 != NULL) {
                if (memcmp(ent, match_83, 11U) == 0) {
                    if (out_match != NULL) {
                        out_match->found = true;
                        out_match->attr = attr;
                        out_match->is_dir = ((attr & 0x10U) != 0U);
                        out_match->start_cluster = olnk_read_u16_le(&ent[26]);
                        out_match->file_size = olnk_read_u32_le(&ent[28]);
                        out_match->dos_time = olnk_read_u16_le(&ent[22]);
                        out_match->dos_date = olnk_read_u16_le(&ent[24]);
                        out_match->entry_lba = lba;
                        out_match->entry_off = (uint16_t)off;
                        format_83_name(ent, out_match->name);
                    }
                    return true;
                }
            } else if (list != NULL) {
                view_entry_t ve;

                memset(&ve, 0, sizeof(ve));
                format_83_display(ent, ve.name);
                if ((strcmp(ve.name, ".") == 0) || (strcmp(ve.name, "..") == 0)) {
                    continue;
                }
                ve.attr = attr;
                ve.is_dir = ((attr & 0x10U) != 0U);
                ve.size = ve.is_dir ? 0UL : olnk_read_u32_le(&ent[28]);
                memcpy(ve.raw83, ent, 11U);
                ve.cluster = olnk_read_u16_le(&ent[26]);
                ve.dos_time = olnk_read_u16_le(&ent[22]);
                ve.dos_date = olnk_read_u16_le(&ent[24]);
                ve.entry_lba = lba;
                ve.entry_off = (uint16_t)off;
                view_entry_set_dos_time(&ve, olnk_read_u16_le(&ent[24]), olnk_read_u16_le(&ent[22]));
                if (view_list_add(list, &ve) != 0) {
                    cli_error("out of memory while listing the folder");
                    return false;
                }
            }
        }
    }

done_scan:
    return true;
}

bool scan_dir_entries(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    const uint8_t *match_83,
    fat_dirent_t *out_match
) {
    return scan_dir_impl(cli, vol, dir_cluster, match_83, out_match, NULL);
}

bool resolve_fat_path(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    const char *path,
    fat_dirent_t *out_entry
) {
    uint16_t cur_dir = 0U;
    const char *p = path;
    fat_dirent_t ent;

    memset(&ent, 0, sizeof(ent));
    if (p == NULL) {
        return false;
    }
    while ((*p == '/') || (*p == '\\')) {
        ++p;
    }
    if (*p == '\0') {
        out_entry->found = true;
        out_entry->is_dir = true;
        out_entry->start_cluster = 0U;
        strcpy(out_entry->name, "/");
        return true;
    }

    while (*p != '\0') {
        char comp[32];
        size_t clen = 0U;
        uint8_t pat[11];

        while ((*p != '\0') && (*p != '/') && (*p != '\\')) {
            if (clen + 1U < sizeof(comp)) {
                comp[clen++] = *p;
            }
            ++p;
        }
        comp[clen] = '\0';
        while ((*p == '/') || (*p == '\\')) {
            ++p;
        }
        if (clen == 0U) {
            continue;
        }

        make_83_pattern(comp, pat);
        if (!scan_dir_entries(cli, vol, cur_dir, pat, &ent) || (!ent.found)) {
            return false;
        }
        if (*p != '\0') {
            if (!ent.is_dir) {
                return false;
            }
            cur_dir = ent.start_cluster;
        }
    }

    *out_entry = ent;
    return true;
}

static void fat_encode_now(uint16_t *out_time, uint16_t *out_date) {
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    if ((tm_info != NULL) && (tm_info->tm_year >= 80)) {
        unsigned int yr = (unsigned int)(tm_info->tm_year - 80);
        unsigned int mo = (unsigned int)(tm_info->tm_mon + 1);
        unsigned int dy = (unsigned int)tm_info->tm_mday;
        unsigned int hr = (unsigned int)tm_info->tm_hour;
        unsigned int mn = (unsigned int)tm_info->tm_min;
        unsigned int sc = (unsigned int)(tm_info->tm_sec / 2);
        if (yr > 127U) {
            yr = 127U;
        }
        *out_time = (uint16_t)(((hr & 0x1FU) << 11U) | ((mn & 0x3FU) << 5U) | (sc & 0x1FU));
        *out_date = (uint16_t)(((yr & 0x7FU) << 9U) | ((mo & 0x0FU) << 5U) | (dy & 0x1FU));
    } else {
        *out_time = 0U;
        *out_date = (uint16_t)(((46U & 0x7FU) << 9U) | (1U << 5U) | 1U); /* 2026-01-01 */
    }
}

static bool fat_zero_cluster(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t cluster
) {
    static uint8_t zero_sec[CLI_MAX_BPS];
    uint32_t base_lba = vol->data_start_lba +
                        ((uint32_t)(cluster - 2U) * (uint32_t)vol->bpb.sectors_per_cluster);
    uint16_t s;
    olnk_sector_io_resp_t ior;

    memset(zero_sec, 0, sizeof(zero_sec));
    for (s = 0U; s < (uint16_t)vol->bpb.sectors_per_cluster; ++s) {
        if (sector_io_bad(olnk_client_write_sectors_checked(
                 cli, vol->unit, vol->bpb.media_descriptor,
                 base_lba + (uint32_t)s, 1U, vol->bps, zero_sec, (uint32_t)sizeof(zero_sec), false, &ior), &ior, "writing to the drive")) {
            return false;
        }
    }
    return true;
}

/* Finds the first free entry of a folder. *io_sec is the number of folder sectors that are known
 * to hold no free entry (0 searches from the start); it is updated to the sector of the entry
 * found, so that a caller adding many entries does not read the same sectors again and again. */
bool fat_find_free_dirent_slot_from(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    uint32_t *io_sec,
    uint32_t *out_lba,
    uint16_t *out_off
) {
    static uint8_t sec_buf[CLI_MAX_BPS];
    uint16_t cur_cluster = dir_cluster;
    uint16_t last_cluster = dir_cluster;
    uint32_t sec_idx = 0UL;
    uint32_t abs_idx = 0UL;
    uint32_t clusters_seen = 0UL;

    for (;;) {
        uint32_t lba;
        olnk_sector_io_resp_t ior;
        size_t off;

        if (dir_cluster == 0U) {
            if (sec_idx >= vol->root_sectors) {
                cli_error("root directory is full");
                return false;
            }
            lba = vol->root_start_lba + sec_idx;
            sec_idx += 1UL;
        } else {
            if (remote_fat_is_eof(vol, cur_cluster)) {
                uint16_t new_cluster = 0U;
                if (!remote_fat_alloc_cluster(cli, vol, (uint16_t)(last_cluster + 1U), &new_cluster)) {
                    return false;
                }
                if (!fat_zero_cluster(cli, vol, new_cluster)) {
                    (void)remote_fat_set_cluster(cli, vol, new_cluster, 0U);
                    return false;
                }
                if (!remote_fat_set_cluster(cli, vol, last_cluster, new_cluster)) {
                    (void)remote_fat_set_cluster(cli, vol, new_cluster, 0U);
                    return false;
                }
                *out_lba = vol->data_start_lba +
                           ((uint32_t)(new_cluster - 2U) * (uint32_t)vol->bpb.sectors_per_cluster);
                *out_off = 0U;
                *io_sec = abs_idx;
                return true;
            }
            lba = vol->data_start_lba +
                  ((uint32_t)(cur_cluster - 2U) * (uint32_t)vol->bpb.sectors_per_cluster) +
                  sec_idx;
            sec_idx += 1UL;
            if (sec_idx >= (uint32_t)vol->bpb.sectors_per_cluster) {
                sec_idx = 0UL;
                last_cluster = cur_cluster;
                if (++clusters_seen > vol->max_cluster) {
                    cli_error("a folder on the drive is damaged (its cluster chain loops)");
                    return false;
                }
                if (!remote_fat_next_cluster(cli, vol, cur_cluster, &cur_cluster)) {
                    return false;
                }
            }
        }
        if (abs_idx < *io_sec) {
            abs_idx += 1UL;
            continue; /* known to have no free entry */
        }
        abs_idx += 1UL;

        if (sector_io_bad(olnk_client_read_sectors(
                 cli, vol->unit, vol->bpb.media_descriptor, lba, 1U, vol->bps,
                 sec_buf, (uint32_t)sizeof(sec_buf), &ior), &ior, "reading from the drive")) {
            return false;
        }

        for (off = 0U; (off + 32U) <= (size_t)vol->bps; off += 32U) {
            if ((sec_buf[off] == 0x00U) || (sec_buf[off] == 0xE5U)) {
                *out_lba = lba;
                *out_off = (uint16_t)off;
                *io_sec = abs_idx - 1UL;
                return true;
            }
        }
    }
}

static bool fat_find_free_dirent_slot(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    uint32_t *out_lba,
    uint16_t *out_off
) {
    uint32_t sec = 0UL;
    return fat_find_free_dirent_slot_from(cli, vol, dir_cluster, &sec, out_lba, out_off);
}

static bool fat_write_dirent(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint32_t lba,
    uint16_t off,
    const uint8_t ent32[32]
) {
    static uint8_t sec_buf[CLI_MAX_BPS];
    olnk_sector_io_resp_t ior;

    if (sector_io_bad(olnk_client_read_sectors(
             cli, vol->unit, vol->bpb.media_descriptor, lba, 1U, vol->bps,
             sec_buf, (uint32_t)sizeof(sec_buf), &ior), &ior, "reading from the drive")) {
        return false;
    }
    memcpy(&sec_buf[off], ent32, 32U);
    if (sector_io_bad(olnk_client_write_sectors_checked(
             cli, vol->unit, vol->bpb.media_descriptor, lba, 1U, vol->bps,
             sec_buf, (uint32_t)sizeof(sec_buf), false, &ior), &ior, "writing to the drive")) {
        return false;
    }
    return true;
}

static bool is_valid_83_char(unsigned char c) {
    if ((c <= 0x20U) || (c == 0x7FU)) {
        return false;
    }
    switch (c) {
        case '"': case '*': case '+': case ',':
        case '.': case '/': case ':': case ';':
        case '<': case '=': case '>': case '?':
        case '[': case '\\': case ']': case '|':
            return false;
        default:
            return true;
    }
}

static bool validate_83_name(const char *leaf) {
    size_t base_len = 0U;
    size_t ext_len = 0U;
    const char *p = leaf;

    if ((p == NULL) || (p[0] == '\0')) {
        return false;
    }
    while ((*p != '\0') && (*p != '.')) {
        if (!is_valid_83_char((unsigned char)*p)) {
            return false;
        }
        base_len += 1U;
        if (base_len > 8U) {
            return false;
        }
        ++p;
    }
    if (base_len == 0U) {
        return false;
    }
    if (*p == '.') {
        ++p;
        while (*p != '\0') {
            if (!is_valid_83_char((unsigned char)*p)) {
                return false;
            }
            ext_len += 1U;
            if (ext_len > 3U) {
                return false;
            }
            ++p;
        }
    }
    return true;
}

bool resolve_parent_dir(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    const char *path,
    uint16_t *out_parent_cluster,
    uint8_t out_83[11],
    char out_leaf[16]
) {
    char buf[256];
    size_t len;
    const char *p;
    char *last_sep = NULL;
    char *leaf;

    if ((path == NULL) || (path[0] == '\0')) {
        return false;
    }
    p = path;
    while ((*p == '/') || (*p == '\\')) {
        ++p;
    }
    len = strlen(p);
    while ((len > 0U) && ((p[len - 1U] == '/') || (p[len - 1U] == '\\'))) {
        len -= 1U;
    }
    if ((len == 0U) || (len >= sizeof(buf))) {
        return false;
    }
    memcpy(buf, p, len);
    buf[len] = '\0';

    {
        char *s;
        for (s = buf; *s != '\0'; ++s) {
            if ((*s == '/') || (*s == '\\')) {
                last_sep = s;
            }
        }
    }

    if (last_sep == NULL) {
        *out_parent_cluster = 0U;
        leaf = buf;
    } else {
        fat_dirent_t parent_ent;
        *last_sep = '\0';
        leaf = last_sep + 1;
        if (!resolve_fat_path(cli, vol, buf, &parent_ent) || (!parent_ent.is_dir)) {
            if (!cli_pending()) {
                cli_error_code(CLI_EXIT_NOT_FOUND, "parent directory not found: %s", buf);
            }
            return false;
        }
        *out_parent_cluster = parent_ent.start_cluster;
    }

    if (!validate_83_name(leaf)) {
        return false;
    }

    make_83_pattern(leaf, out_83);
    if (out_leaf != NULL) {
        uint8_t tmp_ent[32];
        memset(tmp_ent, 0, sizeof(tmp_ent));
        memcpy(tmp_ent, out_83, 11U);
        format_83_name(tmp_ent, out_leaf);
    }
    return true;
}

bool fat_is_dir_empty(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    bool *out_empty
) {
    static uint8_t sec_buf[CLI_MAX_BPS];
    uint16_t cur_cluster = dir_cluster;
    uint32_t sec_idx = 0UL;

    *out_empty = true;
    while (!remote_fat_is_eof(vol, cur_cluster)) {
        uint32_t lba = vol->data_start_lba +
                       ((uint32_t)(cur_cluster - 2U) * (uint32_t)vol->bpb.sectors_per_cluster) +
                       sec_idx;
        olnk_sector_io_resp_t ior;
        size_t off;

        if (sector_io_bad(olnk_client_read_sectors(
                 cli, vol->unit, vol->bpb.media_descriptor, lba, 1U, vol->bps,
                 sec_buf, (uint32_t)sizeof(sec_buf), &ior), &ior, "reading from the drive")) {
            return false;
        }
        for (off = 0U; (off + 32U) <= (size_t)vol->bps; off += 32U) {
            const uint8_t *ent = &sec_buf[off];
            uint8_t attr = ent[11];
            if (ent[0] == 0x00U) {
                return true;
            }
            if ((ent[0] == 0xE5U) || (attr == 0x0FU) || ((attr & 0x08U) != 0U)) {
                continue;
            }
            if ((memcmp(ent, ".          ", 11U) == 0) ||
                (memcmp(ent, "..         ", 11U) == 0)) {
                continue;
            }
            *out_empty = false;
            return true;
        }
        sec_idx += 1UL;
        if (sec_idx >= (uint32_t)vol->bpb.sectors_per_cluster) {
            sec_idx = 0UL;
            if (!remote_fat_next_cluster(cli, vol, cur_cluster, &cur_cluster)) {
                return false;
            }
        }
    }
    return true;
}


/* Reads the whole FAT and counts the free clusters: the one way to learn the free space, and it
 * costs one transfer of the FAT (about 1 s for 16 KB at 115200 baud, 12 s for 128 KB). */
bool remote_fat_free_bytes(olnk_client_t *cli, const remote_fat_vol_t *vol, int64_t *out_free) {
    uint32_t fat_bytes = (uint32_t)vol->bpb.sectors_per_fat * (uint32_t)vol->bps;
    uint32_t chunk = (uint32_t)cli->link.max_block_size / (uint32_t)vol->bps;
    uint32_t done = 0UL;
    uint8_t *fat;
    int64_t clusters;
    char label[32];

    *out_free = -1;
    if (chunk == 0UL) {
        chunk = 1UL;
    }
    fat = (uint8_t *)malloc(fat_bytes);
    if (fat == NULL) {
        return true;
    }
    (void)snprintf(label, sizeof(label), "Reading free space of %c:", (char)('A' + (char)vol->unit));
    cli_progress_begin(label, (uint64_t)fat_bytes);
    while (done < fat_bytes) {
        olnk_sector_io_resp_t ior;
        uint32_t secs = (fat_bytes - done) / (uint32_t)vol->bps;
        if (secs > chunk) {
            secs = chunk;
        }
        if (sector_io_bad(olnk_client_read_sectors(
                 cli, vol->unit, vol->bpb.media_descriptor,
                 vol->fat_start_lba + (done / (uint32_t)vol->bps), (uint16_t)secs, vol->bps,
                 &fat[done], fat_bytes - done, &ior), &ior, "reading from the drive")) {
            (void)cli_progress_end(0);
            free(fat);
            return false;
        }
        if (ior.sectors_transferred != (uint16_t)secs) {
            (void)cli_progress_end(0);
            free(fat);
            cli_error("the server returned fewer sectors than requested");
            return false;
        }
        done += secs * (uint32_t)vol->bps;
        cli_progress_update((uint64_t)done);
    }
    (void)cli_progress_end(1);
    clusters = view_fat_free_clusters(fat, fat_bytes, vol->is_fat12, vol->max_cluster);
    free(fat);
    if (clusters >= 0) {
        *out_free = clusters * (int64_t)vol->bpb.sectors_per_cluster * (int64_t)vol->bps;
    }
    return true;
}

typedef struct {
    uint8_t *dst;
    uint32_t cap;
    uint32_t pos;
} fat_mem_writer_t;

static bool fat_get_mem_writer(const uint8_t *src, size_t len, void *ud) {
    fat_mem_writer_t *mw = (fat_mem_writer_t *)ud;
    if ((mw->pos + (uint32_t)len) > mw->cap) {
        return false;
    }
    memcpy(&mw->dst[mw->pos], src, len);
    mw->pos += (uint32_t)len;
    return true;
}

/* Downloads the file `ent` (first cluster and size known) of a mounted drive. `remote_path` is
 * only used in messages. */
bool fat_get_stream(
    olnk_client_t *cli,
    remote_fat_vol_t *volp,
    const fat_dirent_t *entp,
    const char *remote_path,
    fat_get_write_fn write_fn,
    void *ud,
    uint32_t *out_size,
    fat_get_prepare_fn prepare
) {
    int show_progress = 0;
    static uint8_t cluster_buf[OLNK_MAX_PAYLOAD_SIZE];
    const fat_dirent_t ent = *entp;
    uint16_t cur_cluster;
    uint32_t remaining;
    uint32_t visited = 0UL;

    if (prepare != NULL) {
        show_progress = prepare(&ent, ud);
        if (show_progress == 0) {
            return false;
        }
        show_progress = (show_progress == 1);
    }
    cur_cluster = ent.start_cluster;
    remaining = ent.file_size;
    if (show_progress && (ent.file_size > 0UL)) {
        cli_progress_begin(ent.name, (uint64_t)ent.file_size);
    }

    while (remaining > 0UL) {
        uint32_t lba;
        uint16_t secs_left;
        uint16_t max_secs;

        if ((cur_cluster < 2U) || ((uint32_t)cur_cluster > volp->max_cluster)) {
            break; /* end of chain or invalid cluster; reported below */
        }
        if (++visited > volp->max_cluster) {
            cli_error("FAT chain of %s is cyclic", remote_path);
            return false;
        }
        lba = volp->data_start_lba +
              ((uint32_t)(cur_cluster - 2U) * (uint32_t)volp->bpb.sectors_per_cluster);
        secs_left = (uint16_t)volp->bpb.sectors_per_cluster;
        max_secs = (uint16_t)(sizeof(cluster_buf) / (size_t)volp->bps);
        if (max_secs == 0U) {
            max_secs = 1U;
        }

        while ((secs_left > 0U) && (remaining > 0UL)) {
            uint16_t chunk = (secs_left > max_secs) ? max_secs : secs_left;
            olnk_sector_io_resp_t ior;
            uint32_t avail_bytes;
            uint32_t to_write;

            if (fat_stopped()) {
                return false;
            }

            if (sector_io_bad(olnk_client_read_sectors(
                     cli, volp->unit, volp->bpb.media_descriptor, lba, chunk, volp->bps,
                     cluster_buf, (uint32_t)sizeof(cluster_buf), &ior), &ior,
                     "reading from the drive")) {
                return false;
            }

            avail_bytes = (uint32_t)ior.sectors_transferred * (uint32_t)volp->bps;
            to_write = (remaining < avail_bytes) ? remaining : avail_bytes;
            if (!write_fn(cluster_buf, (size_t)to_write, ud)) {
                cli_error("local write failed");
                return false;
            }
            remaining -= to_write;
            cli_progress_update(g_progress_base + (uint64_t)(ent.file_size - remaining));
            lba += (uint32_t)chunk;
            secs_left = (uint16_t)(secs_left - chunk);
        }

        if (remaining > 0UL) {
            if (!remote_fat_next_cluster(cli, volp, cur_cluster, &cur_cluster)) {
                if (!cli_pending()) {
                    cli_error("failed reading FAT chain");
                }
                return false;
            }
        }
    }

    if (remaining > 0UL) {
        cli_error("FAT chain of %s ends early or is invalid (cluster 0x%04X): "
                "%lu of %lu bytes missing",
                remote_path, (unsigned int)cur_cluster, (unsigned long)remaining,
                (unsigned long)ent.file_size);
        return false;
    }

    if (out_size != NULL) {
        *out_size = ent.file_size;
    }
    return true;
}

bool fat_get_impl(
    olnk_client_t *cli,
    uint8_t unit,
    const char *remote_path,
    fat_get_write_fn write_fn,
    void *ud,
    uint32_t *out_size,
    fat_get_prepare_fn prepare, /* NULL: no hook, no progress display; the caller ends the display */
    bool hint_recursive         /* a folder was given: suggest -r */
) {
    remote_fat_vol_t vol;
    fat_dirent_t ent;

    memset(&ent, 0, sizeof(ent));
    if (!remote_fat_mount(cli, unit, &vol)) {
        return false;
    }
    if (!resolve_fat_path(cli, &vol, remote_path, &ent) || ent.is_dir) {
        if (!cli_pending()) {
            if (ent.found && ent.is_dir) {
                cli_error_code(CLI_EXIT_USAGE, "'%s' is a folder", remote_path);
                if (hint_recursive) {
                    cli_hint("use -r to download a folder");
                }
            } else {
                cli_error_code(CLI_EXIT_NOT_FOUND, "file not found: %s", remote_path);
            }
        }
        return false;
    }

    return fat_get_stream(cli, &vol, &ent, remote_path, write_fn, ud, out_size, prepare);
}

bool fat_get_bytes(
    olnk_client_t *cli,
    uint8_t unit,
    const char *remote_path,
    uint8_t *out_buf,
    uint32_t out_cap,
    uint32_t *out_size
) {
    fat_mem_writer_t mw;
    mw.dst = out_buf;
    mw.cap = out_cap;
    mw.pos = 0UL;
    if (!fat_get_impl(cli, unit, remote_path, fat_get_mem_writer, &mw, out_size, NULL, false)) {
        return false;
    }
    return true;
}

bool fat_put_fp_reader(uint8_t *dst, size_t len, void *ud) {
    FILE *fp = (FILE *)ud;
    return fread(dst, 1U, len, fp) == len;
}

bool fat_put_mem_reader(uint8_t *dst, size_t len, void *ud) {
    fat_mem_reader_t *mr = (fat_mem_reader_t *)ud;
    if ((mr->pos + (uint32_t)len) > mr->size) {
        return false;
    }
    memcpy(dst, &mr->src[mr->pos], len);
    mr->pos += (uint32_t)len;
    return true;
}

/* Writes the data of a file and its directory entry (at slot_lba/slot_off) on a mounted drive.
 * old_start_cluster: the chain of a file that is replaced (freed afterwards). */
bool fat_put_data(
    olnk_client_t *cli,
    remote_fat_vol_t *volp,
    const uint8_t pat83[11],
    uint32_t slot_lba,
    uint16_t slot_off,
    uint16_t old_start_cluster,
    uint32_t file_size,
    fat_put_read_fn read_fn,
    void *ud,
    const char *shown,
    const char *progress_label
) {
    static uint8_t io_buf[OLNK_MAX_PAYLOAD_SIZE];
    uint16_t first_cluster = 0U;
    uint16_t *chain = NULL;
    uint32_t needed_clusters = 0UL;
    uint32_t remaining = file_size;
    uint16_t max_secs;
    uint8_t ent32[32];
    uint16_t dtime = 0U;
    uint16_t ddate = 0U;

    max_secs = (uint16_t)(sizeof(io_buf) / (size_t)volp->bps);
    if (max_secs == 0U) {
        max_secs = 1U;
    }

    if ((progress_label != NULL) && (file_size > 0UL)) {
        cli_progress_begin(progress_label, (uint64_t)file_size);
    }

    if (file_size > 0UL) {
        fat_txn_t txn;
        uint32_t cluster_bytes = (uint32_t)volp->bpb.sectors_per_cluster * (uint32_t)volp->bps;
        uint32_t total;
        uint32_t start;
        uint32_t step;
        uint32_t found = 0UL;
        uint32_t cur_idx = 0UL;
        uint16_t last_cluster = 0U;

        if (volp->max_cluster < 2UL) {
            cli_error("no data clusters available on volume");
            return false;
        }
        needed_clusters = ((file_size - 1UL) / cluster_bytes) + 1UL;
        total = volp->max_cluster - 1UL;
        if (needed_clusters > total) {
            cli_error("remote volume is full (no free clusters)");
            return false;
        }

        chain = (uint16_t *)malloc((size_t)needed_clusters * sizeof(*chain));
        if (chain == NULL) {
            cli_error("out of memory while allocating cluster chain");
            return false;
        }
        if (!fat_txn_init(&txn, volp, max_secs)) {
            free(chain);
            return false;
        }

        /* 1. Allocate and link the entire cluster chain in memory. */
        start = ((volp->alloc_hint >= 2U) && ((uint32_t)volp->alloc_hint <= volp->max_cluster))
                    ? (uint32_t)(volp->alloc_hint - 2U)
                    : 0UL;
        for (step = 0UL; (step < total) && (found < needed_clusters); ++step) {
            uint16_t cand = (uint16_t)(2UL + ((start + step) % total));
            uint16_t val = 0U;
            if (!fat_txn_get(cli, volp, &txn, cand, &val)) {
                fat_txn_free(&txn);
                free(chain);
                return false;
            }
            if (val == 0U) {
                if (found > 0UL) {
                    if (!fat_txn_set(cli, volp, &txn, last_cluster, cand)) {
                        fat_txn_free(&txn);
                        free(chain);
                        return false;
                    }
                }
                if (!fat_txn_set(cli, volp, &txn, cand, remote_fat_eof_val(volp))) {
                    fat_txn_free(&txn);
                    free(chain);
                    return false;
                }
                chain[found] = cand;
                last_cluster = cand;
                found += 1UL;
            }
        }
        if (found < needed_clusters) {
            cli_error("remote volume is full (no free clusters)");
            fat_txn_free(&txn);
            free(chain);
            return false;
        }
        first_cluster = chain[0];

        /* 2. Write file data in contiguous runs of up to OLNK_MAX_PAYLOAD_SIZE. */
        while (cur_idx < needed_clusters) {
            uint32_t run_clusters = 1UL;
            uint32_t lba;
            uint32_t secs_left;

            while (((cur_idx + run_clusters) < needed_clusters) &&
                   (chain[cur_idx + run_clusters] ==
                    (uint16_t)(chain[cur_idx + run_clusters - 1UL] + 1U))) {
                run_clusters += 1UL;
            }

            lba = volp->data_start_lba +
                  ((uint32_t)(chain[cur_idx] - 2U) * (uint32_t)volp->bpb.sectors_per_cluster);
            secs_left = run_clusters * (uint32_t)volp->bpb.sectors_per_cluster;

            while (secs_left > 0UL) {
                uint16_t chunk = (secs_left > (uint32_t)max_secs) ? max_secs : (uint16_t)secs_left;
                uint32_t chunk_bytes = (uint32_t)chunk * (uint32_t)volp->bps;
                uint32_t to_read = (remaining < chunk_bytes) ? remaining : chunk_bytes;
                olnk_sector_io_resp_t ior;

                if (fat_stopped()) {
                    fat_txn_free(&txn);
                    free(chain);
                    return false;
                }
                memset(io_buf, 0, (size_t)chunk_bytes);
                if (to_read > 0UL) {
                    if (!read_fn(io_buf, (size_t)to_read, ud)) {
                        cli_error("local read failed");
                        fat_txn_free(&txn);
                        free(chain);
                        return false;
                    }
                    remaining -= to_read;
                }
                if (sector_io_bad(olnk_client_write_sectors_checked(
                         cli, volp->unit, volp->bpb.media_descriptor,
                         lba, chunk, volp->bps, io_buf, (uint32_t)sizeof(io_buf), false, &ior), &ior,
                         "writing to the drive")) {
                    fat_txn_free(&txn);
                    free(chain);
                    return false;
                }
                cli_progress_update(g_progress_base + (uint64_t)(file_size - remaining));
                lba += (uint32_t)chunk;
                secs_left -= (uint32_t)chunk;
            }

            cur_idx += run_clusters;
        }

        /* 3. Flush dirty FAT sectors to every FAT copy before making the entry live. */
        if (!fat_txn_flush(cli, volp, &txn)) {
            fat_txn_free(&txn);
            free(chain);
            return false;
        }
        volp->alloc_hint = (uint16_t)(last_cluster + 1U);
        fat_txn_free(&txn);
        free(chain);
    }

    memset(ent32, 0, sizeof(ent32));
    memcpy(&ent32[0], pat83, 11U);
    ent32[11] = 0x20U; /* Archive */
    fat_encode_now(&dtime, &ddate);
    olnk_write_u16_le(&ent32[22], dtime);
    olnk_write_u16_le(&ent32[24], ddate);
    olnk_write_u16_le(&ent32[26], first_cluster);
    olnk_write_u32_le(&ent32[28], file_size);

    if (!fat_write_dirent(cli, volp, slot_lba, slot_off, ent32)) {
        if (first_cluster >= 2U) {
            (void)remote_fat_free_chain(cli, volp, first_cluster);
        }
        return false;
    }
    /* New entry is live; the old chain is now unreferenced and can be released. */
    if (old_start_cluster >= 2U) {
        if (!remote_fat_free_chain(cli, volp, old_start_cluster)) {
            cli_warn("could not free the old data of %s on the remote drive", shown);
            cli_reset(); /* the upload itself succeeded */
        }
    }
    return true;
}

bool fat_put_impl(
    olnk_client_t *cli,
    uint8_t unit,
    fat_put_read_fn read_fn,
    void *ud,
    uint32_t file_size,
    const char *remote_path,   /* "" = root folder of the drive */
    const char *dir_local_name,    /* local file name, converted to 8.3 when remote_path is a folder */
    bool force,                /* replace an existing file */
    char *final_path,          /* receives the path written (for messages); may be NULL */
    size_t final_cap,
    const char *progress_label /* NULL: no progress display; the caller ends it */
) {
    remote_fat_vol_t vol;
    uint16_t parent_cluster = 0U;
    uint8_t pat83[11];
    char leaf_name[16];
    fat_dirent_t existing = {0};
    uint32_t slot_lba = 0UL;
    uint16_t slot_off = 0U;
    uint16_t old_start_cluster = 0U;

    bool want_dir = (remote_path[0] == '\0') || cli_xfer_ends_with_sep(remote_path);
    bool in_dir = false;
    char name83[16];
    char shown[160];

    if (!remote_fat_mount(cli, unit, &vol)) {
        return false;
    }
    existing.found = false;
    if (remote_path[0] == '\0') {
        in_dir = true; /* the root folder itself */
    } else {
        if (!resolve_parent_dir(cli, &vol, remote_path, &parent_cluster, pat83, leaf_name)) {
            if (!cli_pending()) {
                cli_error_code(CLI_EXIT_USAGE, "invalid remote path: %s", remote_path);
                cli_hint("file names must be DOS 8.3 names (up to 8 characters, a dot, up to 3)");
            }
            return false;
        }
        if (!scan_dir_entries(cli, &vol, parent_cluster, pat83, &existing)) {
            return false;
        }
        if (existing.found && existing.is_dir) {
            parent_cluster = existing.start_cluster;
            in_dir = true;
        } else if (want_dir) {
            cli_error_code(CLI_EXIT_NOT_FOUND, "folder not found: %s", remote_path);
            return false;
        }
    }
    (void)snprintf(shown, sizeof(shown), "%s", remote_path);
    if (in_dir) {
        size_t sl = strlen(shown);
        if ((dir_local_name == NULL) || !cli_xfer_local_to_83(dir_local_name, name83, sizeof(name83))) {
            cli_error_code(CLI_EXIT_USAGE, "'%s' is not a valid DOS file name",
                           (dir_local_name != NULL) ? cli_xfer_base_name(dir_local_name) : "");
            cli_hint("give a remote name explicitly, e.g. put <local> %s%sNAME.EXT",
                     remote_path, want_dir ? "" : "/");
            return false;
        }
        make_83_pattern(name83, pat83);
        {
            uint8_t tmp_ent[32];
            memset(tmp_ent, 0, sizeof(tmp_ent));
            memcpy(tmp_ent, pat83, 11U);
            format_83_name(tmp_ent, leaf_name);
        }
        while ((sl > 0U) && ((shown[sl - 1U] == '\\') || (shown[sl - 1U] == '/'))) {
            shown[--sl] = '\0';
        }
        (void)snprintf(shown + sl, sizeof(shown) - sl, "%s%s", (sl > 0U) ? "\\" : "", leaf_name);
        existing.found = false;
        if (!scan_dir_entries(cli, &vol, parent_cluster, pat83, &existing)) {
            return false;
        }
    }
    if (existing.found) {
        if (existing.is_dir) {
            cli_error("cannot overwrite directory: %s", shown);
            return false;
        }
        if (!force) {
            cli_error("'%s' already exists on the DOS PC", shown);
            cli_hint("use -f to overwrite");
            return false;
        }
        slot_lba = existing.entry_lba;
        slot_off = existing.entry_off;
        old_start_cluster = existing.start_cluster;
    } else {
        if (!fat_find_free_dirent_slot(cli, &vol, parent_cluster, &slot_lba, &slot_off)) {
            return false;
        }
    }
    if (final_path != NULL) {
        (void)snprintf(final_path, final_cap, "%s", shown);
    }

    return fat_put_data(cli, &vol, pat83, slot_lba, slot_off, old_start_cluster, file_size, read_fn, ud, shown,
                        progress_label);
}

bool fat_put_bytes(
    olnk_client_t *cli,
    uint8_t unit,
    const uint8_t *data,
    uint32_t size,
    const char *remote_path
) {
    fat_mem_reader_t mr;
    mr.src = data;
    mr.size = size;
    mr.pos = 0UL;
    return fat_put_impl(cli, unit, fat_put_mem_reader, &mr, size, remote_path, NULL, true, NULL, 0U, NULL);
}

/* Creates the folder with the 8.3 pattern pat83 inside the folder that starts at parent_cluster
 * (0 = root) of a mounted drive. The caller has checked that the name is free. */
bool fat_make_dir(
    olnk_client_t *cli,
    remote_fat_vol_t *volp,
    uint16_t parent_cluster,
    const uint8_t pat83[11],
    uint32_t *io_slot_sec,
    uint16_t *out_cluster
) {
    static uint8_t dir_sec[CLI_MAX_BPS];
    uint32_t slot_lba = 0UL;
    uint16_t slot_off = 0U;
    uint16_t dir_cluster = 0U;
    uint16_t dtime = 0U;
    uint16_t ddate = 0U;
    uint8_t ent32[32];
    uint32_t dir_lba;
    olnk_sector_io_resp_t ior;

    if (!fat_find_free_dirent_slot_from(cli, volp, parent_cluster, io_slot_sec, &slot_lba, &slot_off)) {
        return false;
    }
    if (!remote_fat_alloc_cluster(cli, volp, 2U, &dir_cluster)) {
        return false;
    }
    if (!fat_zero_cluster(cli, volp, dir_cluster)) {
        (void)remote_fat_set_cluster(cli, volp, dir_cluster, 0U);
        return false;
    }

    fat_encode_now(&dtime, &ddate);
    memset(dir_sec, 0, sizeof(dir_sec));

    /* '.' entry */
    memcpy(&dir_sec[0], ".          ", 11U);
    dir_sec[11] = 0x10U;
    olnk_write_u16_le(&dir_sec[22], dtime);
    olnk_write_u16_le(&dir_sec[24], ddate);
    olnk_write_u16_le(&dir_sec[26], dir_cluster);

    /* '..' entry */
    memcpy(&dir_sec[32], "..         ", 11U);
    dir_sec[43] = 0x10U;
    olnk_write_u16_le(&dir_sec[54], dtime);
    olnk_write_u16_le(&dir_sec[56], ddate);
    olnk_write_u16_le(&dir_sec[58], parent_cluster);

    dir_lba = volp->data_start_lba +
              ((uint32_t)(dir_cluster - 2U) * (uint32_t)volp->bpb.sectors_per_cluster);
    if (sector_io_bad(olnk_client_write_sectors_checked(
             cli, volp->unit, volp->bpb.media_descriptor,
             dir_lba, 1U, volp->bps, dir_sec, (uint32_t)sizeof(dir_sec), false, &ior), &ior, "writing to the drive")) {
        (void)remote_fat_set_cluster(cli, volp, dir_cluster, 0U);
        return false;
    }

    memset(ent32, 0, sizeof(ent32));
    memcpy(&ent32[0], pat83, 11U);
    ent32[11] = 0x10U;
    olnk_write_u16_le(&ent32[22], dtime);
    olnk_write_u16_le(&ent32[24], ddate);
    olnk_write_u16_le(&ent32[26], dir_cluster);
    olnk_write_u32_le(&ent32[28], 0UL);

    if (!fat_write_dirent(cli, volp, slot_lba, slot_off, ent32)) {
        (void)remote_fat_set_cluster(cli, volp, dir_cluster, 0U);
        return false;
    }
    *out_cluster = dir_cluster;
    return true;
}


