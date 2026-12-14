/* cleanroom/dos/dos_hal_disk.h
 *
 * Clean-room 16-bit Real-Mode MS-DOS Logical Sector Storage Backend
 * (INT 25h Absolute Disk Read / INT 26h Absolute Disk Write) for OPENSVR.EXE.
 *
 * Strictly ISO C99, zero dynamic memory allocation, zero floating-point,
 * 8086/8088 safe (Open Watcom v2 -ms -0 -za99 -wx -we).
 */
#ifndef OPENLNK_DOS_HAL_DISK_H
#define OPENLNK_DOS_HAL_DISK_H

#include <stdbool.h>
#include <stdint.h>

#include "openlnk/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* olnk_dos_drive_query_t result flags */
#define OLNK_DOS_DRIVE_VALID      0x01U  /* drive letter exists (INT 21h 4408h) */
#define OLNK_DOS_DRIVE_REMOVABLE  0x02U  /* removable media, e.g. floppy */
#define OLNK_DOS_DRIVE_REMOTE     0x04U  /* network / CD-ROM redirector (4409h) */
#define OLNK_DOS_DRIVE_SUBST      0x08U  /* SUBST alias (4409h) */
#define OLNK_DOS_DRIVE_ALIAS      0x10U  /* inactive letter of a shared device,
                                            e.g. B: with one floppy (440Eh) */

/* Largest bytes-per-sector the VBR/BPB parsers accept */
#define OLNK_DOS_MAX_NATIVE_SECTOR 4096U

/* Injectable raw INT 25h/26h (and drive query) hooks for host unit testing */
typedef struct {
    uint16_t (*abs_read)(uint8_t drive, uint32_t start_lba, uint16_t count, uint8_t *buf, void *ctx);
    uint16_t (*abs_write)(uint8_t drive, uint32_t start_lba, uint16_t count, const uint8_t *buf, void *ctx);
    /* Returns OLNK_DOS_DRIVE_* flags for 0-based `drive`; NULL = real INT 21h */
    uint8_t (*drive_query)(uint8_t drive, void *ctx);
    /* Upper bound of native bytes per sector for 0-based `drive` (0 = unknown).
     * NULL = real DOS: system maximum from the List of Lists (INT 21h AH=52h,
     * +10h, DOS 3.1+), 512 on host builds. <= 512: INT 25h is used; otherwise
     * the raw read is skipped and the IOCTL BPB path is used. */
    uint16_t (*sector_size)(uint8_t drive, void *ctx);
    void *ctx;
} olnk_dos_disk_hooks_t;

/* Per-unit cached state flags in olnk_dos_disk_set_t.unit_flags[] */
#define OLNK_DOS_UNIT_FIXED          0x01U /* known non-removable drive */
#define OLNK_DOS_UNIT_STD_IO         0x02U /* use 16-bit INT 25h/26h directly */
#define OLNK_DOS_UNIT_MEDIA_CHECKED  0x04U /* fresh probe_unit_vbr() from media_check */

typedef struct {
    bool enabled[OLNK_MAX_DRIVES];
    uint8_t unit_flags[OLNK_MAX_DRIVES];
    uint8_t drive_count;
    bool read_only;
#if !defined(__WATCOMC__) || !defined(__DOS__)
    olnk_dos_disk_hooks_t hooks;
#endif
    olnk_drive_info_t info[OLNK_MAX_DRIVES];
    /* INT 25h writes one NATIVE sector here. probe_unit_vbr() only reads when
     * the drive's sector size fits; keep it the LAST member (defense in depth
     * against overruns reaching hooks/info). */
    uint8_t vbr_scratch[OLNK_SECTOR_SIZE];
} olnk_dos_disk_set_t;

/**
 * Initialize a DOS disk set. Pass custom_hooks = NULL on real MS-DOS hardware
 * to use native 8086 INT 25h / INT 26h extended 32-bit sector I/O.
 */
void olnk_dos_disk_init(
    olnk_dos_disk_set_t *set,
    bool read_only,
    const olnk_dos_disk_hooks_t *custom_hooks
);

/**
 * Enable and probe a 0-based DOS drive unit (0=A:, 2=C:, ...).
 * Reads sector 0 (VBR) to populate FAT12/FAT16 BPB metadata if media is ready.
 */
bool olnk_dos_disk_add_unit(olnk_dos_disk_set_t *set, uint8_t unit);

/**
 * Enable every local DOS drive, like INTERSVR without drive arguments.
 * Skips letters that do not exist, network/CD-ROM and SUBST drives, and
 * inactive aliases (B: on a one-floppy PC, which would make DOS prompt for a
 * disk). Removable drives are probed on first access, not here, so an empty
 * floppy drive does not delay start-up. Returns the number of drives added.
 */
uint8_t olnk_dos_disk_add_all_local(olnk_dos_disk_set_t *set);

/**
 * Return an olnk_storage_ops_t vtable backed by MS-DOS INT 25h / INT 26h.
 */
olnk_storage_ops_t olnk_dos_disk_ops(olnk_dos_disk_set_t *set);

#ifdef __cplusplus
}
#endif

#endif /* OPENLNK_DOS_HAL_DISK_H */
