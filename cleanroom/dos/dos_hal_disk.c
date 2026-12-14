/* cleanroom/dos/dos_hal_disk.c
 *
 * Clean-room 16-bit Real-Mode MS-DOS INT 25h / INT 26h Storage Backend.
 * Supports DOS 4.0+/6.22 32-bit extended packet I/O (CX=0xFFFF) with
 * automatic fallback to 16-bit LBA for DOS 3.x volumes <= 32 MiB.
 */
#include "dos_hal_disk.h"

#include <string.h>

#if defined(__WATCOMC__) && defined(__DOS__)

/* MS-DOS 4.0+ Extended Disk I/O Packet (10 bytes, packed) */
#pragma pack(push, 1)
typedef struct {
    uint32_t start_sector;
    uint16_t sector_count;
    uint16_t buf_off;
    uint16_t buf_seg;
} dos_ext_io_pkt_t;
#pragma pack(pop)

/*
 * Branchless, 8086-safe INT 25h read / INT 26h write:
 *   Standard 16-bit : AL=drive, CX=count,  DX=lba16, BX=near buf  (DS=DGROUP)
 *   Extended 32-bit : AL=drive, CX=0xFFFF, DX=0,     BX=near &pkt (DS=DGROUP)
 *   Output: AX = 0x0100 (DONE) on CF=0, or 0x8100|AL (ERROR|DONE|code) on CF=1.
 *   Note  : INT 25h/26h leave old FLAGS on stack (popped into DX without
 *           altering CF) and may clobber BP (saved/restored safely).
 */
static uint16_t watcom_int25_raw(uint8_t drive, uint16_t cx, uint16_t dx, const void *bx);
#pragma aux watcom_int25_raw = \
    "push bp"                  \
    "int 25h"                  \
    "pop dx"                   \
    "pop bp"                   \
    "sbb dx, dx"               \
    "and ax, 00ffh"            \
    "and ax, dx"               \
    "and dx, 8000h"            \
    "or ax, dx"                \
    "or ax, 0100h"             \
    parm [al] [cx] [dx] [bx]   \
    value [ax]                 \
    modify [bx cx dx si di];

static uint16_t watcom_int26_raw(uint8_t drive, uint16_t cx, uint16_t dx, const void *bx);
#pragma aux watcom_int26_raw = \
    "push bp"                  \
    "int 26h"                  \
    "pop dx"                   \
    "pop bp"                   \
    "sbb dx, dx"               \
    "and ax, 00ffh"            \
    "and ax, dx"               \
    "and dx, 8000h"            \
    "or ax, dx"                \
    "or ax, 0100h"             \
    parm [al] [cx] [dx] [bx]   \
    value [ax]                 \
    modify [bx cx dx si di];

static uint16_t dos_get_ds(void);
#pragma aux dos_get_ds = \
    "mov ax, ds"         \
    value [ax];

/*
 * MS-DOS 3.2+ Generic IOCTL Get Device Parameters (INT 21h AX=440Dh CX=0860h)
 * and Get Media ID (CX=0866h): returns 1 on CF=0 (success), 0 on CF=1 (error).
 */
static uint8_t watcom_ioctl_get_dev_params(uint16_t drive_1based, void *buf);
#pragma aux watcom_ioctl_get_dev_params = \
    "mov ax, 440dh"                       \
    "mov cx, 0860h"                       \
    "int 21h"                             \
    "sbb al, al"                          \
    "inc al"                              \
    parm [bx] [dx]                        \
    value [al]                            \
    modify [ax cx];

static uint8_t watcom_ioctl_get_media_id(uint16_t drive_1based, void *buf);
#pragma aux watcom_ioctl_get_media_id = \
    "mov ax, 440dh"                     \
    "mov cx, 0866h"                     \
    "int 21h"                           \
    "sbb al, al"                        \
    "inc al"                            \
    parm [bx] [dx]                      \
    value [al]                          \
    modify [ax cx];

/* INT 21h AX=4408h: is drive BL (1-based) removable? AX = 0 removable,
 * 1 fixed. Only error 0Fh (invalid drive) returns 0FFFFh: drivers that do
 * not support this call (e.g. VDISK.SYS RAM disks) fail with 01h and are
 * treated as fixed drives (seen on hardware). */
static uint16_t watcom_ioctl_removable(uint16_t drive_1based);
#pragma aux watcom_ioctl_removable = \
    "mov ax, 4408h"                  \
    "int 21h"                        \
    "jnc rm_ok"                      \
    "cmp ax, 0fh"                    \
    "mov ax, 1"                      \
    "jne rm_ok"                      \
    "mov ax, 0ffffh"                 \
    "rm_ok:"                         \
    parm [bx]                        \
    value [ax]                       \
    modify [ax dx];

/* INT 21h AX=4409h: device attribute word in DX (0 on error) */
static uint16_t watcom_ioctl_remote(uint16_t drive_1based);
#pragma aux watcom_ioctl_remote = \
    "mov ax, 4409h"               \
    "int 21h"                     \
    "jnc rt_ok"                   \
    "xor dx, dx"                  \
    "rt_ok:"                      \
    parm [bx]                     \
    value [dx]                    \
    modify [ax dx];

/* INT 21h AH=52h List of Lists, word at +10h: maximum bytes per sector of
 * any block device in the system (DOS 3.1+). Never touches the disk (AH=32h
 * would trigger a media check / INT 24h on an empty floppy) and DOS sizes its
 * sector buffers from it, so it bounds every drive's native sector size.
 * The drive parameter (DX) is unused; kept for the hw_sector_size() signature. */
static uint16_t watcom_dos_sector_size(uint16_t drive_1based);
#pragma aux watcom_dos_sector_size = \
    "mov ah, 52h"                    \
    "int 21h"                        \
    "mov ax, es:[bx+10h]"            \
    parm [dx]                        \
    value [ax]                       \
    modify [bx es];

/* INT 21h AX=440Eh: active letter (1-based) of the device, 0 = only one */
static uint8_t watcom_ioctl_logical_map(uint16_t drive_1based);
#pragma aux watcom_ioctl_logical_map = \
    "mov ax, 440eh"                    \
    "int 21h"                          \
    "jnc lm_ok"                        \
    "xor al, al"                       \
    "lm_ok:"                           \
    parm [bx]                          \
    value [al]                         \
    modify [ax];
static uint16_t dos_int25_26_call(uint8_t drive, uint16_t cx, uint16_t dx, const void *bx, bool is_write) {
    return is_write ? watcom_int26_raw(drive, cx, dx, bx) : watcom_int25_raw(drive, cx, dx, bx);
}

static uint16_t dos_int25_26(
    olnk_dos_disk_set_t *set,
    uint8_t drive,
    uint32_t start_lba,
    uint16_t count,
    uint8_t *buf,
    bool is_write
) {
    dos_ext_io_pkt_t pkt;
    uint16_t st = OLNK_DOS_STATUS_DONE;
    bool lba16_ok = (start_lba <= 0xFFFFUL);
    bool use_std = lba16_ok && ((set->unit_flags[drive] & OLNK_DOS_UNIT_STD_IO) != 0U);

    if (!use_std) {
        pkt.start_sector = start_lba;
        pkt.sector_count = count;
        pkt.buf_off = (uint16_t)(uintptr_t)buf;
        pkt.buf_seg = dos_get_ds();
        st = dos_int25_26_call(drive, 0xFFFFU, 0U, &pkt, is_write);
        if (lba16_ok && ((st & OLNK_DOS_STATUS_ERROR) != 0U) &&
            (((st & 0x00FFU) == (uint16_t)OLNK_DOS_ERR_UNKNOWN_MEDIA) ||
             ((st & 0x00FFU) == (uint16_t)OLNK_DOS_ERR_SECTOR_NOT_FOUND))) {
            use_std = true;
        }
    }
    if (use_std) {
        st = dos_int25_26_call(drive, count, (uint16_t)start_lba, buf, is_write);
        if ((st & OLNK_DOS_STATUS_ERROR) == 0U) {
            set->unit_flags[drive] |= OLNK_DOS_UNIT_STD_IO;
        }
    }
    return st;
}
#endif /* __WATCOMC__ && __DOS__ */

static uint16_t hw_sector_size(olnk_dos_disk_set_t *set, uint8_t drive) {
#if defined(__WATCOMC__) && defined(__DOS__)
    (void)set;
    return watcom_dos_sector_size((uint16_t)drive + 1U);
#else
    if (set->hooks.sector_size != NULL) {
        return set->hooks.sector_size(drive, set->hooks.ctx);
    }
    (void)drive;
    return (uint16_t)OLNK_SECTOR_SIZE;
#endif
}

static uint8_t hw_drive_query(olnk_dos_disk_set_t *set, uint8_t drive) {
#if defined(__WATCOMC__) && defined(__DOS__)
    (void)set;
    {
        uint16_t d1 = (uint16_t)drive + 1U;
        uint16_t rm = watcom_ioctl_removable(d1);
        uint16_t attr;
        uint8_t active;
        uint8_t flags;

        if (rm == 0xFFFFU) {
            return 0U;
        }
        flags = (uint8_t)OLNK_DOS_DRIVE_VALID;
        if (rm == 0U) {
            flags = (uint8_t)(flags | OLNK_DOS_DRIVE_REMOVABLE);
        }
        attr = watcom_ioctl_remote(d1);
        if ((attr & 0x1000U) != 0U) {
            flags = (uint8_t)(flags | OLNK_DOS_DRIVE_REMOTE);
        }
        if ((attr & 0x8000U) != 0U) {
            flags = (uint8_t)(flags | OLNK_DOS_DRIVE_SUBST);
        }
        active = watcom_ioctl_logical_map(d1);
        if ((active != 0U) && (active != (uint8_t)d1)) {
            flags = (uint8_t)(flags | OLNK_DOS_DRIVE_ALIAS);
        }
        return flags;
    }
#else
    if (set->hooks.drive_query != NULL) {
        return set->hooks.drive_query(drive, set->hooks.ctx);
    }
    (void)drive;
    return 0U;
#endif
}

static uint16_t hw_abs_read(
    olnk_dos_disk_set_t *set,
    uint8_t drive,
    uint32_t start_lba,
    uint16_t count,
    uint8_t *buf
) {
#if defined(__WATCOMC__) && defined(__DOS__)
    return dos_int25_26(set, drive, start_lba, count, buf, false);
#else
    if (set->hooks.abs_read != NULL) {
        return set->hooks.abs_read(drive, start_lba, count, buf, set->hooks.ctx);
    }
    (void)drive;
    (void)start_lba;
    (void)count;
    (void)buf;
    return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_DRIVE_NOT_READY);
#endif
}

static uint16_t hw_abs_write(
    olnk_dos_disk_set_t *set,
    uint8_t drive,
    uint32_t start_lba,
    uint16_t count,
    const uint8_t *buf
) {
#if defined(__WATCOMC__) && defined(__DOS__)
    return dos_int25_26(set, drive, start_lba, count, (uint8_t *)(uintptr_t)buf, true);
#else
    if (set->hooks.abs_write != NULL) {
        return set->hooks.abs_write(drive, start_lba, count, buf, set->hooks.ctx);
    }
    (void)drive;
    (void)start_lba;
    (void)count;
    (void)buf;
    return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_DRIVE_NOT_READY);
#endif
}

static bool is_pow2_u16(uint16_t v) {
    return (v != 0U) && ((v & (uint16_t)(v - 1U)) == 0U);
}

static bool is_pow2_u8(uint8_t v) {
    return (v != 0U) && ((v & (uint8_t)(v - 1U)) == 0U);
}

/*
 * Populate olnk_drive_info_t from a validated 25-byte MS-DOS BPB (used for
 * non-bootable volumes such as RAMDRIVE.SYS "RDV 1.20" that omit 0x55 0xAA
 * or use a 19-byte DOS 3.x BPB, as well as INT 21h 440Dh/0860h fallback).
 */
static bool fill_drive_info_from_bpb(const olnk_dos_bpb_t *in_bpb, olnk_drive_info_t *out) {
    olnk_dos_bpb_t bpb = *in_bpb;
    uint32_t total_sec;
    uint32_t root_sec;
    uint32_t data_start;
    uint32_t data_sec;
    uint32_t clusters;

    if ((bpb.bytes_per_sector < 128U) || (bpb.bytes_per_sector > OLNK_DOS_MAX_NATIVE_SECTOR) ||
        (!is_pow2_u16(bpb.bytes_per_sector)) || (!is_pow2_u8(bpb.sectors_per_cluster)) ||
        (bpb.reserved_sectors == 0U) || (bpb.num_fats == 0U) || (bpb.num_fats > 2U) ||
        (bpb.root_entries == 0U) || (bpb.sectors_per_fat == 0U) ||
        (bpb.media_descriptor < 0xF0U)) {
        return false;
    }

    total_sec = (bpb.total_sectors_16 != 0U)
                    ? (uint32_t)bpb.total_sectors_16
                    : bpb.total_sectors_32;
    if (total_sec == 0UL) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->bpb = bpb;
    out->total_sectors = total_sec;
    out->drive_attrs = OLNK_DRIVE_ATTR_DEFAULT;
    out->present = true;
    out->ready = true;
    out->removable = (bpb.media_descriptor != 0xF8U);

    root_sec = ((uint32_t)bpb.root_entries * 32UL + (uint32_t)bpb.bytes_per_sector - 1UL) /
               (uint32_t)bpb.bytes_per_sector;
    data_start = (uint32_t)bpb.reserved_sectors +
                 ((uint32_t)bpb.num_fats * (uint32_t)bpb.sectors_per_fat) + root_sec;
    data_sec = (total_sec > data_start) ? (total_sec - data_start) : 0UL;
    clusters = data_sec / (uint32_t)bpb.sectors_per_cluster;

    out->volume_label[0] = '\0';
    memcpy(out->filesystem_type, (clusters < 4085UL) ? "FAT12   " : "FAT16   ", 8U);
    out->filesystem_type[8] = '\0';
    return true;
}

static bool parse_relaxed_dos_vbr(const uint8_t *vbr, olnk_drive_info_t *out) {
    olnk_dos_bpb_t bpb;

    if ((vbr[0] != 0xEBU) && (vbr[0] != 0xE9U)) {
        return false;
    }
    if (olnk_decode_dos_bpb(&vbr[11], OLNK_LEN_DOS_BPB, &bpb) != OLNK_OK) {
        return false;
    }
    /* DOS 3.x / RAMDRIVE.SYS 19-byte BPB places boot code at offset 0x1E..0x23 */
    if ((bpb.total_sectors_16 != 0U) && (vbr[38] != 0x29U)) {
        bpb.hidden_sectors = (uint32_t)olnk_read_u16_le(&vbr[28]);
        bpb.total_sectors_32 = 0UL;
    }
    if (!fill_drive_info_from_bpb(&bpb, out)) {
        return false;
    }
    if (vbr[38] == 0x29U) {
        out->volume_serial = olnk_read_u32_le(&vbr[39]);
        if (memcmp(&vbr[43], "NO NAME    ", 11U) != 0) {
            memcpy(out->volume_label, &vbr[43], 11U);
            out->volume_label[11] = '\0';
        }
        memcpy(out->filesystem_type, &vbr[54], 8U);
        out->filesystem_type[8] = '\0';
    }
    return true;
}

/* Scan the FAT12/FAT16 root directory for an ATTR_VOLUME_ID (0x08) entry.
 * This is the authoritative MS-DOS volume label (works on DOS 3.x / ROM-DOS
 * without a 0x29 extended VBR, and picks up labels changed by LABEL.EXE). */
static void probe_root_volume_label(
    olnk_dos_disk_set_t *set,
    uint8_t unit,
    olnk_drive_info_t *di
) {
    uint16_t bps = di->bpb.bytes_per_sector;
    uint32_t root_lba;
    uint16_t root_secs;
    uint16_t s;

    if ((bps < 32U) || (bps > (uint16_t)sizeof(set->vbr_scratch))) {
        return;
    }
    root_lba = (uint32_t)di->bpb.reserved_sectors +
               ((uint32_t)di->bpb.num_fats * (uint32_t)di->bpb.sectors_per_fat);
    root_secs = (uint16_t)(((uint32_t)di->bpb.root_entries * 32UL + (uint32_t)bps - 1UL) /
                           (uint32_t)bps);
    if (root_secs > 32U) {
        root_secs = 32U;
    }
    for (s = 0U; s < root_secs; ++s) {
        uint16_t off;
        if ((hw_abs_read(set, unit, root_lba + (uint32_t)s, 1U, set->vbr_scratch) &
             OLNK_DOS_STATUS_ERROR) != 0U) {
            return;
        }
        for (off = 0U; (uint16_t)(off + 32U) <= bps; off = (uint16_t)(off + 32U)) {
            const uint8_t *ent = &set->vbr_scratch[off];
            if (ent[0] == 0x00U) {
                return;
            }
            if (ent[0] == 0xE5U) {
                continue;
            }
            if ((ent[11] != 0x0FU) && ((ent[11] & 0x08U) != 0U)) {
                memcpy(di->volume_label, ent, 11U);
                di->volume_label[11] = '\0';
                return;
            }
        }
    }
}

static uint16_t probe_unit_vbr(olnk_dos_disk_set_t *set, uint8_t unit) {
    olnk_drive_info_t *di = &set->info[unit];
    uint16_t ssz = hw_sector_size(set, unit);
    /* A native sector larger than vbr_scratch must never be read with INT 25h
     * (DOS would overrun the buffer); unknown size (0) is treated the same.
     * Such drives are described by the IOCTL BPB below, or marked unknown. */
    bool can_read = (ssz != 0U) && (ssz <= (uint16_t)sizeof(set->vbr_scratch));
    uint16_t st = can_read ? hw_abs_read(set, unit, 0UL, 1U, set->vbr_scratch) : 0U;
    bool parsed = false;

    if ((st & OLNK_DOS_STATUS_ERROR) == 0U) {
        if (can_read && (set->vbr_scratch[510] == 0x55U) && (set->vbr_scratch[511] == 0xAAU) &&
            parse_relaxed_dos_vbr(set->vbr_scratch, di)) {
            parsed = true;
        }
#if defined(__WATCOMC__) && defined(__DOS__)
        if (!parsed) {
            uint8_t dp_buf[64];
            olnk_dos_bpb_t ioctl_bpb;
            memset(dp_buf, 0, sizeof(dp_buf));
            dp_buf[0] = 0x01U; /* Current medium BPB */
            if ((watcom_ioctl_get_dev_params((uint16_t)(unit + 1U), dp_buf) != 0U) &&
                (olnk_decode_dos_bpb(&dp_buf[7], OLNK_LEN_DOS_BPB, &ioctl_bpb) == OLNK_OK)) {
                if (ioctl_bpb.total_sectors_16 != 0U) {
                    ioctl_bpb.total_sectors_32 = 0UL;
                }
                if (fill_drive_info_from_bpb(&ioctl_bpb, di)) {
                    uint8_t mid_buf[OLNK_LEN_GENERIC_IOCTL_MID];
                    olnk_generic_ioctl_mid_t mid;
                    memset(mid_buf, 0, sizeof(mid_buf));
                    if ((watcom_ioctl_get_media_id((uint16_t)(unit + 1U), mid_buf) != 0U) &&
                        (olnk_decode_generic_ioctl_mid(mid_buf, sizeof(mid_buf), &mid) == OLNK_OK)) {
                        di->volume_serial = mid.serial_number;
                        if (memcmp(mid.volume_label, "NO NAME    ", 11U) != 0) {
                            memcpy(di->volume_label, mid.volume_label, 11U);
                            di->volume_label[11] = '\0';
                        }
                        memcpy(di->filesystem_type, mid.filesystem_type, 8U);
                        di->filesystem_type[8] = '\0';
                    }
                    parsed = true;
                }
            }
        }
#endif
        if (!parsed && can_read) {
            parsed = parse_relaxed_dos_vbr(set->vbr_scratch, di);
        }
        if (parsed && can_read) {
            probe_root_volume_label(set, unit, di);
        }
        if (!parsed) {
            st = OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_MEDIA);
        }
    }

    di->write_protected = set->read_only;
    if (!parsed) {
        di->present = true;
        di->ready = false;
        di->drive_attrs = OLNK_DRIVE_ATTR_DEFAULT;
        return st;
    }
    return OLNK_DOS_STATUS_DONE;
}

void olnk_dos_disk_init(
    olnk_dos_disk_set_t *set,
    bool read_only,
    const olnk_dos_disk_hooks_t *custom_hooks
) {
    if (set == NULL) {
        return;
    }
    memset(set, 0, sizeof(*set));
    set->read_only = read_only;
#if defined(__WATCOMC__) && defined(__DOS__)
    (void)custom_hooks;
#else
    if (custom_hooks != NULL) {
        set->hooks = *custom_hooks;
    }
#endif
}

bool olnk_dos_disk_add_unit(olnk_dos_disk_set_t *set, uint8_t unit) {
    if ((set == NULL) || (unit >= OLNK_MAX_DRIVES)) {
        return false;
    }
    set->enabled[unit] = true;
    set->unit_flags[unit] = 0U;
#if defined(__WATCOMC__) && defined(__DOS__)
    if (watcom_ioctl_removable((uint16_t)unit + 1U) == 1U) {
        set->unit_flags[unit] = OLNK_DOS_UNIT_FIXED;
    }
#endif
    set->info[unit].present = true;
    set->info[unit].drive_attrs = OLNK_DRIVE_ATTR_DEFAULT;
    set->info[unit].write_protected = set->read_only;
    if ((uint8_t)(unit + 1U) > set->drive_count) {
        set->drive_count = (uint8_t)(unit + 1U);
    }
    (void)probe_unit_vbr(set, unit);
    return true;
}

uint8_t olnk_dos_disk_add_all_local(olnk_dos_disk_set_t *set) {
    uint8_t unit;
    uint8_t added = 0U;

    if (set == NULL) {
        return 0U;
    }
    for (unit = 0U; unit < OLNK_MAX_DRIVES; ++unit) {
        uint8_t flags = hw_drive_query(set, unit);
        if (((flags & OLNK_DOS_DRIVE_VALID) == 0U) ||
            ((flags & (OLNK_DOS_DRIVE_REMOTE | OLNK_DOS_DRIVE_SUBST | OLNK_DOS_DRIVE_ALIAS)) != 0U)) {
            continue;
        }
        if ((flags & OLNK_DOS_DRIVE_REMOVABLE) != 0U) {
            /* Probed lazily by get_info/media_check on first access */
            set->enabled[unit] = true;
            set->unit_flags[unit] = 0U;
            set->info[unit].present = true;
            set->info[unit].ready = false;
            set->info[unit].drive_attrs = OLNK_DRIVE_ATTR_DEFAULT;
            set->info[unit].write_protected = set->read_only;
            if ((uint8_t)(unit + 1U) > set->drive_count) {
                set->drive_count = (uint8_t)(unit + 1U);
            }
        } else {
            (void)olnk_dos_disk_add_unit(set, unit);
            set->unit_flags[unit] |= OLNK_DOS_UNIT_FIXED;
        }
        added = (uint8_t)(added + 1U);
    }
    return added;
}

/* =========================================================================
 * olnk_storage_ops_t Vtable Implementation
 * ========================================================================= */

static uint8_t ddisk_drive_count(void *ud) {
    const olnk_dos_disk_set_t *set = (const olnk_dos_disk_set_t *)ud;
    return (set != NULL) ? set->drive_count : 0U;
}

static bool ddisk_unit_valid(const olnk_dos_disk_set_t *set, uint8_t unit) {
    return (set != NULL) && (unit < OLNK_MAX_DRIVES) && set->enabled[unit];
}

static uint16_t ddisk_get_info(uint8_t unit, olnk_drive_info_t *out, void *ud) {
    olnk_dos_disk_set_t *set = (olnk_dos_disk_set_t *)ud;
    if ((out == NULL) || (!ddisk_unit_valid(set, unit))) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    *out = set->info[unit];
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t ddisk_media_check(
    uint8_t unit,
    uint8_t media_desc,
    uint8_t *out_ms,
    olnk_drive_info_t *out_info,
    void *ud
) {
    olnk_dos_disk_set_t *set = (olnk_dos_disk_set_t *)ud;
    uint32_t prev_serial;
    bool prev_ready;
    uint16_t st;
    (void)media_desc;

    if ((out_ms == NULL) || (out_info == NULL) || (!ddisk_unit_valid(set, unit))) {
        if (out_ms != NULL) {
            *out_ms = (uint8_t)OLNK_MEDIA_UNSURE;
        }
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }

    if (((set->unit_flags[unit] & OLNK_DOS_UNIT_FIXED) != 0U) && set->info[unit].ready) {
        *out_info = set->info[unit];
        *out_ms = (uint8_t)OLNK_MEDIA_UNCHANGED;
        return OLNK_DOS_STATUS_DONE;
    }

    prev_serial = set->info[unit].volume_serial;
    prev_ready = set->info[unit].ready;
    st = probe_unit_vbr(set, unit);
    *out_info = set->info[unit];

    if ((st & OLNK_DOS_STATUS_ERROR) != 0U) {
        set->unit_flags[unit] &= (uint8_t)(0xFFU & ~OLNK_DOS_UNIT_MEDIA_CHECKED);
        *out_ms = (uint8_t)OLNK_MEDIA_UNSURE;
        return st;
    }

    set->unit_flags[unit] |= OLNK_DOS_UNIT_MEDIA_CHECKED;
    if ((!prev_ready) || (set->info[unit].volume_serial != prev_serial)) {
        *out_ms = (uint8_t)OLNK_MEDIA_CHANGED;
    } else {
        *out_ms = (uint8_t)OLNK_MEDIA_UNCHANGED;
    }
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t ddisk_build_bpb(
    uint8_t unit,
    uint8_t media_desc,
    olnk_dos_bpb_t *out_bpb,
    void *ud
) {
    olnk_dos_disk_set_t *set = (olnk_dos_disk_set_t *)ud;
    (void)media_desc;

    if ((out_bpb == NULL) || (!ddisk_unit_valid(set, unit))) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (((set->unit_flags[unit] & OLNK_DOS_UNIT_FIXED) != 0U) && set->info[unit].ready) {
        /* Fixed drive already probed and ready: reuse cached BPB */
    } else if ((set->unit_flags[unit] & OLNK_DOS_UNIT_MEDIA_CHECKED) != 0U) {
        set->unit_flags[unit] &= (uint8_t)(0xFFU & ~OLNK_DOS_UNIT_MEDIA_CHECKED);
    } else {
        uint16_t st = probe_unit_vbr(set, unit);
        if ((st & OLNK_DOS_STATUS_ERROR) != 0U) {
            return st;
        }
    }
    *out_bpb = set->info[unit].bpb;
    return OLNK_DOS_STATUS_DONE;
}

static uint16_t ddisk_read_sectors(
    uint8_t unit,
    uint32_t start_lba,
    uint16_t sector_count,
    uint8_t *out_buf,
    uint16_t *out_xfer,
    void *ud
) {
    olnk_dos_disk_set_t *set = (olnk_dos_disk_set_t *)ud;
    uint16_t st;

    if (out_xfer != NULL) {
        *out_xfer = 0U;
    }
    if (!ddisk_unit_valid(set, unit)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (sector_count == 0U) {
        return OLNK_DOS_STATUS_DONE;
    }
    set->unit_flags[unit] &= (uint8_t)(0xFFU & ~OLNK_DOS_UNIT_MEDIA_CHECKED);
    st = hw_abs_read(set, unit, start_lba, sector_count, out_buf);
    if (((st & OLNK_DOS_STATUS_ERROR) == 0U) && (out_xfer != NULL)) {
        *out_xfer = sector_count;
    }
    return st;
}

static uint16_t ddisk_write_sectors(
    uint8_t unit,
    uint32_t start_lba,
    uint16_t sector_count,
    const uint8_t *in_buf,
    uint16_t *out_xfer,
    bool verify,
    void *ud
) {
    olnk_dos_disk_set_t *set = (olnk_dos_disk_set_t *)ud;
    uint16_t st;
    (void)verify;

    if (out_xfer != NULL) {
        *out_xfer = 0U;
    }
    if (!ddisk_unit_valid(set, unit)) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_UNKNOWN_UNIT);
    }
    if (set->read_only) {
        return OLNK_DOS_MAKE_ERROR(OLNK_DOS_ERR_WRITE_PROTECT);
    }
    if (sector_count == 0U) {
        return OLNK_DOS_STATUS_DONE;
    }
    set->unit_flags[unit] &= (uint8_t)(0xFFU & ~OLNK_DOS_UNIT_MEDIA_CHECKED);
    st = hw_abs_write(set, unit, start_lba, sector_count, in_buf);
    if ((st & OLNK_DOS_STATUS_ERROR) == 0U) {
        if (start_lba == 0UL) {
            (void)probe_unit_vbr(set, unit);
        }
        if (out_xfer != NULL) {
            *out_xfer = sector_count;
        }
    }
    return st;
}

olnk_storage_ops_t olnk_dos_disk_ops(olnk_dos_disk_set_t *set) {
    olnk_storage_ops_t ops;
    ops.drive_count = ddisk_drive_count;
    ops.get_drive_info = ddisk_get_info;
    ops.media_check = ddisk_media_check;
    ops.build_bpb = ddisk_build_bpb;
    ops.read_sectors = ddisk_read_sectors;
    ops.write_sectors = ddisk_write_sectors;
    ops.set_media_id = NULL;
    ops.user_data = set;
    return ops;
}
