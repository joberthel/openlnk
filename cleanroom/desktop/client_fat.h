/* cleanroom/desktop/client_fat.h
 *
 * Remote FAT12 / FAT16 filesystem engine used by openlnk (ls, info, get, put,
 * mkdir, rm, get-tree, put-tree, shell, and self-test) over olnk_client_*
 * sector reads and writes.
 */
#ifndef OPENLNK_DESKTOP_CLIENT_FAT_H
#define OPENLNK_DESKTOP_CLIENT_FAT_H

#include "openlnk/client.h"
#include "client_view.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Largest/smallest sector sizes the FAT helpers handle (matches the server limit). */
#define CLI_MAX_BPS 4096U
#define CLI_MIN_BPS 128U

typedef struct {
    uint8_t unit;
    olnk_dos_bpb_t bpb;
    uint16_t bps;
    uint32_t total_sectors;
    uint32_t fat_start_lba;
    uint32_t root_start_lba;
    uint32_t root_sectors;
    uint32_t data_start_lba;
    uint32_t max_cluster;
    bool is_fat12;

    /* 2-sector FAT window cache (covers FAT12 entries spanning sector boundary) */
    uint8_t fat_cache[CLI_MAX_BPS * 2U];
    uint32_t fat_cache_lba;
    uint16_t fat_cache_secs;

    /* Where the next search for a free cluster starts (0: from the beginning); lets a folder
     * upload avoid walking over its own earlier clusters again for every file. */
    uint16_t alloc_hint;
} remote_fat_vol_t;

typedef struct {
    bool found;
    bool is_dir;
    uint8_t attr;
    uint16_t start_cluster;
    uint32_t file_size;
    uint32_t entry_lba;
    uint16_t entry_off;
    uint16_t dos_date;
    uint16_t dos_time;
    char name[16];
} fat_dirent_t;

typedef bool (*fat_get_write_fn)(const uint8_t *src, size_t len, void *ud);

/* Called once the remote file is known to exist, before any data is fetched.
 * Returns 0 to abort (after reporting why), 1 to go on with a progress display,
 * 2 to go on without one. */
typedef int (*fat_get_prepare_fn)(const fat_dirent_t *ent, void *ud);

typedef bool (*fat_put_read_fn)(uint8_t *dst, size_t len, void *ud);

typedef struct {
    const uint8_t *src;
    uint32_t size;
    uint32_t pos;
} fat_mem_reader_t;

/* Hooks registered by main_client.c (matching cli_tree_set_stop_check).
 * The stop_check callback reports the reason before returning non-zero. */
void client_fat_set_stop_check(int (*fn)(void));
void client_fat_set_progress_base(uint64_t base);

bool parse_unit_spec(const char *spec, uint8_t *out_unit);
const char *split_drive(const char *path, uint8_t *unit);
const char *dos_err_name(uint16_t status);
bool sector_io_bad(olnk_status_t st, const olnk_sector_io_resp_t *ior, const char *what);
void make_83_pattern(const char *comp, uint8_t pat[11]);

bool remote_fat_init_from_bpb(
    uint8_t unit,
    const olnk_dos_bpb_t *bpb,
    remote_fat_vol_t *vol
);
bool remote_fat_mount(olnk_client_t *cli, uint8_t unit, remote_fat_vol_t *vol);
bool remote_fat_next_cluster(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t cluster,
    uint16_t *out_next
);
bool remote_fat_set_cluster(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t cluster,
    uint16_t val
);
bool remote_fat_free_chain(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t start_cluster
);
bool remote_fat_free_bytes(olnk_client_t *cli, const remote_fat_vol_t *vol, int64_t *out_free);

bool scan_dir_impl(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    const uint8_t *match_83,
    fat_dirent_t *out_match,
    view_list_t *list
);
bool scan_dir_entries(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    const uint8_t *match_83,
    fat_dirent_t *out_match
);
bool resolve_fat_path(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    const char *path,
    fat_dirent_t *out_ent
);
bool resolve_parent_dir(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    const char *path,
    uint16_t *out_parent_cluster,
    uint8_t out_pat83[11],
    char out_leaf_name[16]
);
bool fat_is_dir_empty(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    bool *out_empty
);
bool fat_find_free_dirent_slot_from(
    olnk_client_t *cli,
    remote_fat_vol_t *vol,
    uint16_t dir_cluster,
    uint32_t *io_start_sec,
    uint32_t *out_lba,
    uint16_t *out_off
);
bool fat_make_dir(
    olnk_client_t *cli,
    remote_fat_vol_t *volp,
    uint16_t parent_cluster,
    const uint8_t pat83[11],
    uint32_t *io_slot_sec,
    uint16_t *out_cluster
);

bool fat_get_stream(
    olnk_client_t *cli,
    remote_fat_vol_t *volp,
    const fat_dirent_t *entp,
    const char *remote_path,
    fat_get_write_fn write_fn,
    void *ud,
    uint32_t *out_size,
    fat_get_prepare_fn prepare
);
bool fat_get_impl(
    olnk_client_t *cli,
    uint8_t unit,
    const char *remote_path,
    fat_get_write_fn write_fn,
    void *ud,
    uint32_t *out_size,
    fat_get_prepare_fn prepare,
    bool hint_recursive
);
bool fat_get_bytes(
    olnk_client_t *cli,
    uint8_t unit,
    const char *remote_path,
    uint8_t *out_buf,
    uint32_t out_cap,
    uint32_t *out_size
);

bool fat_put_fp_reader(uint8_t *dst, size_t len, void *ud);
bool fat_put_mem_reader(uint8_t *dst, size_t len, void *ud);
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
    const char *remote_path,
    const char *progress_label
);
bool fat_put_impl(
    olnk_client_t *cli,
    uint8_t unit,
    fat_put_read_fn read_fn,
    void *ud,
    uint32_t file_size,
    const char *remote_path,
    const char *fallback_name,
    bool force,
    char *final_path,
    size_t final_cap,
    const char *progress_label
);
bool fat_put_bytes(
    olnk_client_t *cli,
    uint8_t unit,
    const uint8_t *data,
    uint32_t size,
    const char *remote_path
);

#endif /* OPENLNK_DESKTOP_CLIENT_FAT_H */
