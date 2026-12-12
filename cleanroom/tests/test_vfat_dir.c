/* cleanroom/tests/test_vfat_dir.c
 *
 * Cross-platform unit test for desktop Virtual FAT16 (vfat_dir).
 * Strictly ISO C99, compatible with GCC/Clang (-Wall -Wextra -Werror -pedantic)
 * and MSVC (/W4 /WX) on both POSIX and Windows (_WIN32).
 */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#endif

#include "vfat_dir.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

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

static void sleep_ms(unsigned int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)(ms % 1000U) * 1000000L;
    (void)nanosleep(&ts, NULL);
#endif
}

static bool create_temp_dir(char *out_path, size_t out_cap) {
#ifdef _WIN32
    char tmp_base[512];
    DWORD len = GetTempPathA((DWORD)sizeof(tmp_base), tmp_base);
    DWORD pid = GetCurrentProcessId();
    int n;

    if ((len == 0U) || (len >= (DWORD)sizeof(tmp_base))) {
        return false;
    }
    n = snprintf(out_path, out_cap, "%sopenlnk_vfat_test_%lu", tmp_base, (unsigned long)pid);
    if ((n < 0) || ((size_t)n >= out_cap)) {
        return false;
    }
    if (_mkdir(out_path) != 0) {
        return false;
    }
    return true;
#else
    const char *tmpdir = getenv("TMPDIR");
    int n;

    if ((tmpdir == NULL) || (tmpdir[0] == '\0')) {
        tmpdir = "/tmp";
    }
    n = snprintf(out_path, out_cap, "%s/openlnk_vfat_test_XXXXXX", tmpdir);
    if ((n < 0) || ((size_t)n >= out_cap)) {
        return false;
    }
    return (mkdtemp(out_path) != NULL);
#endif
}

static bool write_host_file(const char *dir_path, const char *filename, const char *content) {
    char full_path[1024];
    FILE *fp;
    size_t len = strlen(content);
    int n;

#ifdef _WIN32
    n = snprintf(full_path, sizeof(full_path), "%s\\%s", dir_path, filename);
#else
    n = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, filename);
#endif
    if ((n < 0) || ((size_t)n >= sizeof(full_path))) {
        return false;
    }

    fp = fopen(full_path, "wb");
    if (fp == NULL) {
        return false;
    }
    if ((len > 0U) && (fwrite(content, 1U, len, fp) != len)) {
        fclose(fp);
        return false;
    }
    return (fclose(fp) == 0);
}

static void remove_host_file(const char *dir_path, const char *filename) {
    char full_path[1024];
    int n;

#ifdef _WIN32
    n = snprintf(full_path, sizeof(full_path), "%s\\%s", dir_path, filename);
    if ((n > 0) && ((size_t)n < sizeof(full_path))) {
        (void)DeleteFileA(full_path);
    }
#else
    n = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, filename);
    if ((n > 0) && ((size_t)n < sizeof(full_path))) {
        (void)remove(full_path);
    }
#endif
}

static void remove_temp_dir(const char *dir_path) {
#ifdef _WIN32
    (void)_rmdir(dir_path);
#else
    (void)rmdir(dir_path);
#endif
}

#ifndef _WIN32
static bool read_host_file(const char *dir_path, const char *filename, char *out, size_t cap) {
    char full_path[1024];
    FILE *fp;
    size_t n;
    snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, filename);
    fp = fopen(full_path, "rb");
    if (fp == NULL) {
        return false;
    }
    n = fread(out, 1U, cap - 1U, fp);
    out[n] = '\0';
    fclose(fp);
    return true;
}

static size_t count_dir_entries(const char *dir_path) {
    DIR *dp = opendir(dir_path);
    struct dirent *de;
    size_t n = 0U;
    if (dp == NULL) {
        return 0U;
    }
    while ((de = readdir(dp)) != NULL) {
        if ((strcmp(de->d_name, ".") != 0) && (strcmp(de->d_name, "..") != 0)) {
            n += 1U;
        }
    }
    closedir(dp);
    return n;
}

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)(v >> 8);
}

static void put_dirent(uint8_t *p, const char *name83, uint8_t attr, uint16_t cluster, uint32_t size) {
    memset(p, 0, 32U);
    memcpy(p, name83, 11U);
    p[11] = attr;
    put_le16(&p[26], cluster);
    put_le16(&p[28], (uint16_t)(size & 0xFFFFU));
    put_le16(&p[30], (uint16_t)(size >> 16));
}

/* F7: DOS creating LINK/ and LINK/TEST.TXT must not write through a hidden host symlink. */
static void test_symlink_not_followed(void) {
    char base[512];
    char share[600];
    char outside[600];
    char link_path[700];
    char buf[64];
    vfat_dir_drive_t *drv;
    olnk_drive_info_t info;
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint32_t fat1, fat2, root, data;
    uint16_t spf, spc;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    snprintf(outside, sizeof(outside), "%s/outside", base);
    snprintf(link_path, sizeof(link_path), "%s/LINK", share);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    EXPECT_TRUE(mkdir(outside, 0755) == 0);
    EXPECT_TRUE(write_host_file(outside, "TEST.TXT", "ORIG"));
    EXPECT_TRUE(symlink("../outside", link_path) == 0);

    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        memset(&info, 0, sizeof(info));
        EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
        spf = info.bpb.sectors_per_fat;
        spc = info.bpb.sectors_per_cluster;
        fat1 = info.bpb.reserved_sectors;
        fat2 = fat1 + spf;
        root = fat2 + spf;
        data = root + (((uint32_t)info.bpb.root_entries * 32U) / 512U);

        /* Dir LINK at cluster 200 containing TEST.TXT (cluster 201, 5 bytes). */
        memset(sec, 0, sizeof(sec));
        memcpy(sec, "PWNED", 5U);
        EXPECT_EQ_U32(vfat_dir_write_sectors(drv, data + (201UL - 2UL) * spc, 1U, sec, &xfer, false),
                      OLNK_DOS_STATUS_DONE);
        memset(sec, 0, sizeof(sec));
        put_dirent(&sec[0], "TEST    TXT", 0x20U, 201U, 5UL);
        EXPECT_EQ_U32(vfat_dir_write_sectors(drv, data + (200UL - 2UL) * spc, 1U, sec, &xfer, false),
                      OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(vfat_dir_read_sectors(drv, fat1, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
        put_le16(&sec[200U * 2U], 0xFFFFU);
        put_le16(&sec[201U * 2U], 0xFFFFU);
        EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat1, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat2, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
        /* Root is empty (LINK is hidden), so entry 0 is free. */
        EXPECT_EQ_U32(vfat_dir_read_sectors(drv, root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
        put_dirent(&sec[0], "LINK       ", 0x10U, 200U, 0UL);
        EXPECT_EQ_U32(vfat_dir_write_sectors(drv, root, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
        vfat_dir_close(drv);
    }

    EXPECT_TRUE(read_host_file(outside, "TEST.TXT", buf, sizeof(buf)));
    EXPECT_TRUE(strcmp(buf, "ORIG") == 0);
    EXPECT_EQ_U32(count_dir_entries(outside), 1U);

    remove_host_file(outside, "TEST.TXT");
    remove_host_file(share, "LINK");
    (void)rmdir(outside);
    (void)rmdir(share);
    remove_temp_dir(base);
}

/* DOS creates a 5-byte file "PWNED" named name83 in the (empty) root via raw FAT16 writes. */
static void dos_create_root_file(vfat_dir_drive_t *drv, const char *name83, const char *late_dir, const char *late_name) {
    olnk_drive_info_t info;
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint32_t fat1, fat2, root, data;

    memset(&info, 0, sizeof(info));
    EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
    fat1 = info.bpb.reserved_sectors;
    fat2 = fat1 + info.bpb.sectors_per_fat;
    root = fat2 + info.bpb.sectors_per_fat;
    data = root + (((uint32_t)info.bpb.root_entries * 32U) / 512U);

    memset(sec, 0, sizeof(sec));
    memcpy(sec, "PWNED", 5U);
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, data + (201UL - 2UL) * info.bpb.sectors_per_cluster, 1U, sec,
                                         &xfer, false), OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, fat1, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    put_le16(&sec[201U * 2U], 0xFFFFU);
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat1, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat2, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    put_dirent(&sec[0], name83, 0x20U, 201U, 5UL);
    if (late_name != NULL) {
        /* Host creates the file after the last collision-free sync, just before DOS commits the entry. */
        EXPECT_TRUE(write_host_file(late_dir, late_name, "HOST"));
    }
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, root, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
}

static void expect_media_changed(vfat_dir_drive_t *drv) {
    olnk_drive_info_t info;
    uint8_t status = 0U;
    sleep_ms(200U); /* past VFAT_RESCAN_MIN_MS */
    memset(&info, 0, sizeof(info));
    EXPECT_EQ_U32(vfat_dir_media_check(drv, 0xF8U, &status, &info), OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(status, OLNK_MEDIA_CHANGED);
}

/* DOS file colliding with a hidden file symlink or a host-created file: host wins, nothing overwritten. */
static void test_file_collisions(void) {
    char base[512];
    char share[600];
    char outside[600];
    char path[700];
    char buf[64];
    vfat_dir_drive_t *drv;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    snprintf(outside, sizeof(outside), "%s/outside", base);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    EXPECT_TRUE(mkdir(outside, 0755) == 0);
    EXPECT_TRUE(write_host_file(outside, "TEST.TXT", "ORIG"));

    /* File symlink: share/FOO.TXT -> ../outside/TEST.TXT */
    snprintf(path, sizeof(path), "%s/FOO.TXT", share);
    EXPECT_TRUE(symlink("../outside/TEST.TXT", path) == 0);
    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        dos_create_root_file(drv, "FOO     TXT", NULL, NULL);
        vfat_dir_close(drv);
    }
    EXPECT_TRUE(read_host_file(outside, "TEST.TXT", buf, sizeof(buf)));
    EXPECT_TRUE(strcmp(buf, "ORIG") == 0);
    EXPECT_EQ_U32(count_dir_entries(outside), 1U);
    remove_host_file(share, "FOO.TXT");

    /* Untracked host file created after open; DOS creates the same name. */
    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        dos_create_root_file(drv, "HOSTF   TXT", share, "HOSTF.TXT");
        EXPECT_TRUE(read_host_file(share, "HOSTF.TXT", buf, sizeof(buf)));
        EXPECT_TRUE(strcmp(buf, "HOST") == 0);
        expect_media_changed(drv); /* detection must still work after a collision */
        vfat_dir_close(drv);
    }
    EXPECT_TRUE(read_host_file(share, "HOSTF.TXT", buf, sizeof(buf)));
    EXPECT_TRUE(strcmp(buf, "HOST") == 0);
    EXPECT_EQ_U32(count_dir_entries(share), 1U);

    remove_host_file(share, "HOSTF.TXT");
    remove_host_file(outside, "TEST.TXT");
    (void)rmdir(outside);
    (void)rmdir(share);
    remove_temp_dir(base);
}

static bool host_exists(const char *dir, const char *name) {
    char path[700];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return (stat(path, &st) == 0);
}

/* F15: DOS-created names are transcoded (CP437 -> UTF-8) or skipped when not portable. */
static void test_dos_name_mapping(void) {
    static const char *const bad[] = {
        "A:B     TXT", "A*B     TXT", "A\x01" "B     TXT", ".SSH       ", "A?B     TXT",
        "CON     TXT", "COM1       ", "LPT9    TXT", "NUL        ", "A|B     TXT",
        "A\x7F" "B     TXT"
    };
    static const char umlaut[] = "\xC3\x84RGER.TXT";
    char base[512];
    char share[600];
    char buf[64];
    size_t i;
    vfat_dir_drive_t *drv;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    EXPECT_TRUE(mkdir(share, 0755) == 0);

    for (i = 0U; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        drv = vfat_dir_open(share, false, "TESTVOL");
        EXPECT_TRUE(drv != NULL);
        if (drv != NULL) {
            dos_create_root_file(drv, bad[i], NULL, NULL);
            vfat_dir_close(drv);
        }
        EXPECT_EQ_U32(count_dir_entries(share), 0U);
    }

    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        dos_create_root_file(drv, "!#$%&'()-@^", NULL, NULL);
        vfat_dir_close(drv);
    }
    EXPECT_TRUE(read_host_file(share, "!#$%&'().-@^", buf, sizeof(buf)));
    EXPECT_TRUE(strcmp(buf, "PWNED") == 0);
    remove_host_file(share, "!#$%&'().-@^");

    /* CP437 0x8E is A-umlaut; it must reach the host as UTF-8 and survive a rebuild. */
    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        dos_create_root_file(drv, "\x8E" "RGER   TXT", NULL, NULL);
        EXPECT_TRUE(read_host_file(share, umlaut, buf, sizeof(buf)));
        EXPECT_TRUE(strcmp(buf, "PWNED") == 0);
        EXPECT_TRUE(write_host_file(share, "OTHER.TXT", "X"));
        expect_media_changed(drv); /* rebuild: host name now seen by DOS as ASCII ~N */
        EXPECT_TRUE(host_exists(share, umlaut));
        vfat_dir_close(drv);
    }
    EXPECT_TRUE(read_host_file(share, umlaut, buf, sizeof(buf)));
    EXPECT_TRUE(strcmp(buf, "PWNED") == 0);
    EXPECT_EQ_U32(count_dir_entries(share), 2U);

    remove_host_file(share, umlaut);
    remove_host_file(share, "OTHER.TXT");
    (void)rmdir(share);
    remove_temp_dir(base);
}

/* DOS renames the root entry from83 to to83 (raw directory sector edit). */
static void dos_rename_root_entry(vfat_dir_drive_t *drv, const char *from83, const char *to83) {
    olnk_drive_info_t info;
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint32_t root;
    size_t off;
    bool found = false;

    memset(&info, 0, sizeof(info));
    EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
    root = info.bpb.reserved_sectors + 2UL * info.bpb.sectors_per_fat;
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    for (off = 0U; off < 512U; off += 32U) {
        if (memcmp(&sec[off], from83, 11U) == 0) {
            memcpy(&sec[off], to83, 11U);
            found = true;
            break;
        }
    }
    EXPECT_TRUE(found);
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, root, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
}

/* A DOS rename of a tracked entry to a rejected or occupied name must not delete the host source. */
static void test_rename_keeps_source(void) {
    char base[512];
    char share[600];
    char sub[700];
    char buf[64];
    vfat_dir_drive_t *drv;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    snprintf(sub, sizeof(sub), "%s/SUB", share);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    EXPECT_TRUE(mkdir(sub, 0755) == 0);
    EXPECT_TRUE(write_host_file(share, "GOOD.TXT", "GOODDATA"));
    EXPECT_TRUE(write_host_file(sub, "IN.TXT", "INSIDE"));

    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        dos_rename_root_entry(drv, "GOOD    TXT", "CON     TXT");
        EXPECT_TRUE(read_host_file(share, "GOOD.TXT", buf, sizeof(buf)));
        EXPECT_TRUE(strcmp(buf, "GOODDATA") == 0);
        dos_rename_root_entry(drv, "SUB        ", "A:B        ");
        EXPECT_TRUE(read_host_file(sub, "IN.TXT", buf, sizeof(buf)));
        EXPECT_TRUE(strcmp(buf, "INSIDE") == 0);
        /* Collision variant: rename onto a name taken by an untracked host file. */
        EXPECT_TRUE(write_host_file(share, "OCC.TXT", "HOST"));
        dos_rename_root_entry(drv, "CON     TXT", "OCC     TXT");
        EXPECT_TRUE(read_host_file(share, "GOOD.TXT", buf, sizeof(buf)));
        EXPECT_TRUE(strcmp(buf, "GOODDATA") == 0);
        EXPECT_TRUE(read_host_file(share, "OCC.TXT", buf, sizeof(buf)));
        EXPECT_TRUE(strcmp(buf, "HOST") == 0);
        vfat_dir_close(drv);
    }
    EXPECT_TRUE(host_exists(share, "GOOD.TXT"));
    EXPECT_TRUE(host_exists(sub, "IN.TXT"));

    remove_host_file(share, "GOOD.TXT");
    remove_host_file(share, "OCC.TXT");
    remove_host_file(sub, "IN.TXT");
    (void)rmdir(sub);
    (void)rmdir(share);
    remove_temp_dir(base);
}

/* F8: a subdirectory whose start cluster is transiently invalid must not lose its host files. */
static void test_subdir_in_flight(void) {
    char base[512];
    char share[600];
    char sub[700];
    vfat_dir_drive_t *drv;
    olnk_drive_info_t info;
    uint8_t orig[512];
    uint8_t sec[512];
    uint8_t fat[512];
    uint16_t xfer = 0U;
    uint32_t fat1, fat2, root;
    uint16_t sub_clus = 0U, b_clus = 0U;
    unsigned int i, sub_off = 0xFFFFU, b_off = 0xFFFFU;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    snprintf(sub, sizeof(sub), "%s/SUB", share);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    EXPECT_TRUE(mkdir(sub, 0755) == 0);
    EXPECT_TRUE(write_host_file(sub, "A.TXT", "AAA"));
    EXPECT_TRUE(write_host_file(share, "B.TXT", "BBB"));

    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        memset(&info, 0, sizeof(info));
        EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
        fat1 = info.bpb.reserved_sectors;
        fat2 = fat1 + info.bpb.sectors_per_fat;
        root = fat2 + info.bpb.sectors_per_fat;

        EXPECT_EQ_U32(vfat_dir_read_sectors(drv, root, 1U, orig, &xfer), OLNK_DOS_STATUS_DONE);
        for (i = 0U; i < 16U; ++i) {
            if (memcmp(&orig[i * 32U], "SUB        ", 11U) == 0) {
                sub_off = i * 32U;
                sub_clus = (uint16_t)(orig[sub_off + 26U] | (orig[sub_off + 27U] << 8));
            } else if (memcmp(&orig[i * 32U], "B       TXT", 11U) == 0) {
                b_off = i * 32U;
                b_clus = (uint16_t)(orig[b_off + 26U] | (orig[b_off + 27U] << 8));
            }
        }
        EXPECT_TRUE(sub_off != 0xFFFFU);
        EXPECT_TRUE(b_off != 0xFFFFU);

        if ((sub_off != 0xFFFFU) && (b_off != 0xFFFFU)) {
            /* SUB -> free cluster 300 (FAT entry 0): in flight. */
            memcpy(sec, orig, sizeof(sec));
            put_le16(&sec[sub_off + 26U], 300U);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, root, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
            EXPECT_TRUE(host_exists(sub, "A.TXT"));
            EXPECT_TRUE(host_exists(share, "SUB"));

            /* Consistent again. */
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, root, 1U, orig, &xfer, false), OLNK_DOS_STATUS_DONE);
            EXPECT_TRUE(host_exists(sub, "A.TXT"));

            /* Real DOS delete of B.TXT: entry 0xE5 + FAT chain freed. */
            EXPECT_EQ_U32(vfat_dir_read_sectors(drv, fat1, 1U, fat, &xfer), OLNK_DOS_STATUS_DONE);
            put_le16(&fat[b_clus * 2U], 0U);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat1, 1U, fat, &xfer, false), OLNK_DOS_STATUS_DONE);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat2, 1U, fat, &xfer, false), OLNK_DOS_STATUS_DONE);
            memcpy(sec, orig, sizeof(sec));
            sec[b_off] = 0xE5U;
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, root, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
            EXPECT_TRUE(!host_exists(share, "B.TXT"));
            EXPECT_TRUE(host_exists(sub, "A.TXT"));
            (void)sub_clus;
        }
        vfat_dir_close(drv);
    }
    EXPECT_TRUE(host_exists(sub, "A.TXT"));
    EXPECT_TRUE(!host_exists(share, "B.TXT"));

    remove_host_file(sub, "A.TXT");
    remove_host_file(share, "B.TXT");
    (void)rmdir(sub);
    (void)rmdir(share);
    remove_temp_dir(base);
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* Walks a directory (start 0 = root) through the FAT chain with raw sector reads.
 * Counts used entries (excluding label, '.', '..', deleted). Optionally returns the
 * LBA/offset of the first free slot. */
static size_t walk_dir_chain(vfat_dir_drive_t *drv, uint16_t start, uint32_t *free_lba, size_t *free_off) {
    olnk_drive_info_t info;
    uint8_t sec[512];
    uint8_t fatsec[512];
    uint16_t xfer = 0U;
    uint32_t fat1, root, data, spc;
    uint16_t c = start;
    size_t used = 0U;
    unsigned int guard = 0U;

    memset(&info, 0, sizeof(info));
    EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
    fat1 = info.bpb.reserved_sectors;
    root = fat1 + 2U * info.bpb.sectors_per_fat;
    data = root + (((uint32_t)info.bpb.root_entries * 32U) / 512U);
    spc = info.bpb.sectors_per_cluster;
    if (free_lba != NULL) {
        *free_lba = 0xFFFFFFFFUL;
    }
    for (;;) {
        uint32_t n_sec = (start == 0U) ? (((uint32_t)info.bpb.root_entries * 32U) / 512U) : spc;
        uint32_t base = (start == 0U) ? root : (data + ((uint32_t)c - 2U) * spc);
        uint32_t s;
        for (s = 0U; s < n_sec; ++s) {
            size_t off;
            EXPECT_EQ_U32(vfat_dir_read_sectors(drv, base + s, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
            for (off = 0U; off < 512U; off += 32U) {
                if (sec[off] == 0x00U) {
                    if ((free_lba != NULL) && (*free_lba == 0xFFFFFFFFUL)) {
                        *free_lba = base + s;
                        *free_off = off;
                    }
                    continue;
                }
                if ((sec[off] == 0xE5U) || ((sec[off + 11U] & 0x08U) != 0U) || (sec[off] == '.')) {
                    continue;
                }
                used += 1U;
            }
        }
        if (start == 0U) {
            break;
        }
        EXPECT_EQ_U32(vfat_dir_read_sectors(drv, fat1 + (((uint32_t)c * 2U) / 512U), 1U, fatsec, &xfer),
                      OLNK_DOS_STATUS_DONE);
        c = rd_le16(&fatsec[((uint32_t)c * 2U) % 512U]);
        if ((c >= 0xFFF8U) || (c < 2U) || (++guard > 1000U)) {
            break;
        }
    }
    return used;
}

/* Subfolder with 200 files spans several clusters; DOS can still add a file there. */
static void test_large_subdir(void) {
    char base[512], share[600], sub[700], name[32];
    vfat_dir_drive_t *drv;
    olnk_drive_info_t info;
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint32_t fat1, root, data, lba = 0U;
    size_t off = 0U, i;
    uint16_t sub_clus = 0U;
    uint32_t newc;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    snprintf(sub, sizeof(sub), "%s/SUB", share);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    EXPECT_TRUE(mkdir(sub, 0755) == 0);
    for (i = 0U; i < 200U; ++i) {
        snprintf(name, sizeof(name), "F%03u.TXT", (unsigned int)i);
        EXPECT_TRUE(write_host_file(sub, name, "x"));
    }

    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        uint32_t spc;
        memset(&info, 0, sizeof(info));
        EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
        fat1 = info.bpb.reserved_sectors;
        root = fat1 + 2U * info.bpb.sectors_per_fat;
        data = root + (((uint32_t)info.bpb.root_entries * 32U) / 512U);
        spc = info.bpb.sectors_per_cluster;
        EXPECT_EQ_U32(vfat_dir_read_sectors(drv, root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
        EXPECT_TRUE(memcmp(&sec[32], "SUB        ", 11U) == 0);
        sub_clus = rd_le16(&sec[32U + 26U]);
        EXPECT_EQ_U32(walk_dir_chain(drv, sub_clus, &lba, &off), 200U);

        /* DOS creates NEW.TXT (5 bytes) in the first free slot of the chain. */
        if (lba != 0xFFFFFFFFUL) {
            uint8_t fatsec[512];
            uint32_t c;
            for (c = 2U; c < 8000U; ++c) {
                EXPECT_EQ_U32(vfat_dir_read_sectors(drv, fat1 + ((c * 2U) / 512U), 1U, fatsec, &xfer),
                              OLNK_DOS_STATUS_DONE);
                if (rd_le16(&fatsec[(c * 2U) % 512U]) == 0U) {
                    break;
                }
            }
            newc = c;
            memset(sec, 0, sizeof(sec));
            memcpy(sec, "HELLO", 5U);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, data + (newc - 2U) * spc, 1U, sec, &xfer, false),
                          OLNK_DOS_STATUS_DONE);
            EXPECT_EQ_U32(vfat_dir_read_sectors(drv, fat1 + ((newc * 2U) / 512U), 1U, fatsec, &xfer),
                          OLNK_DOS_STATUS_DONE);
            put_le16(&fatsec[(newc * 2U) % 512U], 0xFFFFU);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat1 + ((newc * 2U) / 512U), 1U, fatsec, &xfer, false),
                          OLNK_DOS_STATUS_DONE);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, fat1 + info.bpb.sectors_per_fat + ((newc * 2U) / 512U),
                                                 1U, fatsec, &xfer, false), OLNK_DOS_STATUS_DONE);
            EXPECT_EQ_U32(vfat_dir_read_sectors(drv, lba, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
            put_dirent(&sec[off], "NEW     TXT", 0x20U, (uint16_t)newc, 5UL);
            EXPECT_EQ_U32(vfat_dir_write_sectors(drv, lba, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
            {
                char buf[16];
                EXPECT_TRUE(read_host_file(sub, "NEW.TXT", buf, sizeof(buf)));
                EXPECT_TRUE(strcmp(buf, "HELLO") == 0);
            }
        }
        vfat_dir_close(drv);
    }

    for (i = 0U; i < 200U; ++i) {
        snprintf(name, sizeof(name), "F%03u.TXT", (unsigned int)i);
        remove_host_file(sub, name);
    }
    remove_host_file(sub, "NEW.TXT");
    (void)rmdir(sub);
    (void)rmdir(share);
    remove_temp_dir(base);
}

/* More host entries than the fixed FAT16 root holds: no crash, first 511 visible. */
static void test_root_overflow(void) {
    char base[512], share[600], name[32];
    vfat_dir_drive_t *drv;
    size_t i;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    for (i = 0U; i < 600U; ++i) {
        snprintf(name, sizeof(name), "G%03u.TXT", (unsigned int)i);
        EXPECT_TRUE(write_host_file(share, name, "x"));
    }
    drv = vfat_dir_open(share, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);
    if (drv != NULL) {
        EXPECT_EQ_U32(walk_dir_chain(drv, 0U, NULL, NULL), 511U);
        vfat_dir_close(drv);
    }
    for (i = 0U; i < 600U; ++i) {
        snprintf(name, sizeof(name), "G%03u.TXT", (unsigned int)i);
        remove_host_file(share, name);
    }
    (void)rmdir(share);
    remove_temp_dir(base);
}

/* Files >= 4 GiB cannot be represented in FAT16: hidden from DOS and never overwritten. */
static void test_oversize_files(void) {
    char base[512], share[600], path[700];
    uint64_t sizes[4];
    const char *names[4] = {"HUGE4G.BIN", "HUGE45G.BIN", "NEAR4G.BIN", "NEAR4G2.BIN"};
    const char *names83[4] = {"HUGE4G  BIN", "HUGE45G BIN", "NEAR4G  BIN", "NEAR4G2 BIN"};
    vfat_dir_drive_t *drv;
    struct stat st;
    size_t i;
    bool ok = true;

    sizes[0] = 0x100000000ULL;
    sizes[1] = 0x100000000ULL + 4096ULL;
    sizes[2] = 0xFFFFFFFFULL;
    sizes[3] = 0xFFFFF800ULL;
    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(share, sizeof(share), "%s/share", base);
    EXPECT_TRUE(mkdir(share, 0755) == 0);
    for (i = 0U; i < 4U; ++i) {
        FILE *f;
        snprintf(path, sizeof(path), "%s/%s", share, names[i]);
        f = fopen(path, "wb");
        if ((f == NULL) || (fclose(f) != 0) || (truncate(path, (off_t)sizes[i]) != 0) ||
            (stat(path, &st) != 0) || ((uint64_t)st.st_size != sizes[i])) {
            ok = false;
        }
    }
    if (!ok) {
        printf("test_vfat_dir: sparse >4 GiB files unsupported here, skipping oversize test\n");
    } else {
        EXPECT_TRUE(write_host_file(share, "SMALL.TXT", "x"));
        drv = vfat_dir_open(share, false, "TESTVOL");
        EXPECT_TRUE(drv != NULL);
        if (drv != NULL) {
            EXPECT_EQ_U32(walk_dir_chain(drv, 0U, NULL, NULL), 1U); /* only SMALL.TXT */
            dos_create_root_file(drv, names83[0], NULL, NULL);
            vfat_dir_close(drv);
        }
        drv = vfat_dir_open(share, false, "TESTVOL");
        EXPECT_TRUE(drv != NULL);
        if (drv != NULL) {
            dos_create_root_file(drv, names83[2], NULL, NULL);
            vfat_dir_close(drv);
        }
        drv = vfat_dir_open(share, false, "TESTVOL");
        EXPECT_TRUE(drv != NULL);
        if (drv != NULL) {
            dos_create_root_file(drv, names83[3], NULL, NULL);
            vfat_dir_close(drv);
        }
        snprintf(path, sizeof(path), "%s/%s", share, names[0]);
        EXPECT_TRUE((stat(path, &st) == 0) && ((uint64_t)st.st_size == sizes[0]));
        for (i = 1U; i < 4U; ++i) {
            snprintf(path, sizeof(path), "%s/%s", share, names[i]);
            EXPECT_TRUE((stat(path, &st) == 0) && ((uint64_t)st.st_size == sizes[i]));
        }
        remove_host_file(share, "SMALL.TXT");
    }
    for (i = 0U; i < 4U; ++i) {
        remove_host_file(share, names[i]);
    }
    (void)rmdir(share);
    remove_temp_dir(base);
}
#endif

#ifndef _WIN32
/* ---- In-place host file updates and sector-exact reads ---- */

static size_t slurp_host_file(const char *dir, const char *name, uint8_t *out, size_t cap) {
    char path[1024];
    FILE *fp;
    size_t n;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fp = fopen(path, "rb");
    if (fp == NULL) {
        return (size_t)-1;
    }
    n = fread(out, 1U, cap, fp);
    fclose(fp);
    return n;
}

typedef struct {
    uint32_t fat1, fat2, root, data, spc;
} geom_t;

static geom_t get_geom(vfat_dir_drive_t *drv) {
    olnk_drive_info_t info;
    geom_t g;
    memset(&info, 0, sizeof(info));
    EXPECT_EQ_U32(vfat_dir_get_info(drv, &info), OLNK_DOS_STATUS_DONE);
    g.fat1 = info.bpb.reserved_sectors;
    g.fat2 = g.fat1 + info.bpb.sectors_per_fat;
    g.root = g.fat2 + info.bpb.sectors_per_fat;
    g.data = g.root + (((uint32_t)info.bpb.root_entries * 32U) / 512U);
    g.spc = info.bpb.sectors_per_cluster;
    return g;
}

/* Set FAT entry (both copies) of one cluster. */
static void dos_set_fat(vfat_dir_drive_t *drv, const geom_t *g, uint16_t cluster, uint16_t val) {
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint32_t lba = g->fat1 + ((uint32_t)cluster * 2U) / 512U;
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, lba, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    put_le16(&sec[((uint32_t)cluster * 2U) % 512U], val);
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, lba, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, lba - g->fat1 + g->fat2, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
}

/* Set the size of root entry 1 (entry 0 is the volume label). */
static void dos_set_size(vfat_dir_drive_t *drv, const geom_t *g, uint32_t size) {
    uint8_t sec[512];
    uint16_t xfer = 0U;
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g->root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    put_le16(&sec[32U + 28U], (uint16_t)(size & 0xFFFFU));
    put_le16(&sec[32U + 30U], (uint16_t)(size >> 16));
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, g->root, 1U, sec, &xfer, false), OLNK_DOS_STATUS_DONE);
}

/* Fill one whole cluster with byte v. */
static void dos_fill_cluster(vfat_dir_drive_t *drv, const geom_t *g, uint16_t cluster, uint8_t v) {
    uint8_t buf[512];
    uint32_t i;
    uint16_t xfer = 0U;
    memset(buf, v, sizeof(buf));
    for (i = 0U; i < g->spc; ++i) {
        EXPECT_EQ_U32(vfat_dir_write_sectors(drv, g->data + ((uint32_t)cluster - 2U) * g->spc + i, 1U, buf,
                                             &xfer, false), OLNK_DOS_STATUS_DONE);
    }
}

static void expect_unchanged(vfat_dir_drive_t *drv) {
    olnk_drive_info_t info;
    uint8_t status = 0U;
    sleep_ms(200U);
    memset(&info, 0, sizeof(info));
    EXPECT_EQ_U32(vfat_dir_media_check(drv, 0xF8U, &status, &info), OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(status, OLNK_MEDIA_UNCHANGED);
}

static void test_inplace_update(void) {
    char base[512];
    uint8_t exp[40000];
    uint8_t got[40000];
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint16_t c0;
    uint32_t cb;
    size_t i;
    geom_t g;
    vfat_dir_drive_t *drv;
    char path[1024];

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    for (i = 0U; i < 10000U; ++i) {
        exp[i] = (uint8_t)('a' + (i % 23U));
    }
    snprintf(path, sizeof(path), "%s/DATA.BIN", base);
    {
        FILE *fp = fopen(path, "wb");
        EXPECT_TRUE(fp != NULL);
        if (fp != NULL) {
            fwrite(exp, 1U, 10000U, fp);
            fclose(fp);
        }
    }
    drv = vfat_dir_open(base, false, "INPLACE");
    EXPECT_TRUE(drv != NULL);
    if (drv == NULL) {
        return;
    }
    g = get_geom(drv);
    cb = g.spc * 512U;
    EXPECT_EQ_U32(cb, 4096U);
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    c0 = (uint16_t)(sec[32U + 26U] | (sec[32U + 27U] << 8));

    /* Reads are sector exact, also when the cluster is not the first one of a request. */
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.data + ((uint32_t)c0 - 2U) * g.spc + 9U, 1U, sec, &xfer),
                  OLNK_DOS_STATUS_DONE);
    EXPECT_TRUE(memcmp(sec, &exp[4096U + 512U], 512U) == 0);

    /* 1. DOS rewrites the middle cluster only. */
    memset(sec, 'M', sizeof(sec));
    EXPECT_EQ_U32(vfat_dir_write_sectors(drv, g.data + ((uint32_t)(c0 + 1U) - 2U) * g.spc + 2U, 1U, sec, &xfer,
                                         false), OLNK_DOS_STATUS_DONE);
    memset(&exp[4096U + 1024U], 'M', 512U);
    EXPECT_EQ_U32(slurp_host_file(base, "DATA.BIN", got, sizeof(got)), 10000U);
    EXPECT_TRUE(memcmp(got, exp, 10000U) == 0);
    expect_unchanged(drv);

    /* 2. Shrink to 5000 bytes. */
    dos_set_size(drv, &g, 5000UL);
    EXPECT_EQ_U32(slurp_host_file(base, "DATA.BIN", got, sizeof(got)), 5000U);
    EXPECT_TRUE(memcmp(got, exp, 5000U) == 0);

    /* 3. Grow to 14000 bytes: chain c0 -> c0+1 -> 200 -> 201, data of 200/201 written first. */
    dos_fill_cluster(drv, &g, 200U, 'X');
    dos_fill_cluster(drv, &g, 201U, 'Y');
    dos_set_fat(drv, &g, 201U, 0xFFFFU);
    dos_set_fat(drv, &g, 200U, 201U);
    dos_set_fat(drv, &g, (uint16_t)(c0 + 1U), 200U);
    dos_set_size(drv, &g, 14000UL);
    /* bytes 5000..8191 are the rest of cluster c0+1 (unchanged host data, never lost by the shrink) */
    memset(&exp[8192], 'X', 4096U);
    memset(&exp[12288], 'Y', 14000U - 12288U);
    EXPECT_EQ_U32(slurp_host_file(base, "DATA.BIN", got, sizeof(got)), 14000U);
    EXPECT_TRUE(memcmp(got, exp, 14000U) == 0);

    /* 4. Rewrite the last cluster only, then truncate to zero. */
    dos_fill_cluster(drv, &g, 201U, 'Z');
    memset(&exp[12288], 'Z', 14000U - 12288U);
    EXPECT_EQ_U32(slurp_host_file(base, "DATA.BIN", got, sizeof(got)), 14000U);
    EXPECT_TRUE(memcmp(got, exp, 14000U) == 0);
    dos_set_size(drv, &g, 0UL);
    EXPECT_EQ_U32(slurp_host_file(base, "DATA.BIN", got, sizeof(got)), 0U);
    expect_unchanged(drv);

    /* 5. A symlink swapped in at the host path is never written through. */
    {
        char victim[1024];
        FILE *fp;
        uint8_t v[16];
        snprintf(victim, sizeof(victim), "%s/VICTIM.TXT", base);
        fp = fopen(victim, "wb");
        if (fp != NULL) {
            fputs("SAFE", fp);
            fclose(fp);
        }
        remove_host_file(base, "DATA.BIN");
        EXPECT_TRUE(symlink(victim, path) == 0);
        dos_fill_cluster(drv, &g, 201U, 'W');
        dos_set_size(drv, &g, 14000UL);
        EXPECT_EQ_U32(slurp_host_file(base, "VICTIM.TXT", v, sizeof(v)), 4U);
        EXPECT_TRUE(memcmp(v, "SAFE", 4U) == 0);
        remove_host_file(base, "VICTIM.TXT");
    }
    vfat_dir_close(drv);
    remove_host_file(base, "DATA.BIN");
    remove_temp_dir(base);
}

/* Host rewrites a tracked file between two syncs: the next DOS write must merge with the host
 * file as it is now (full rewrite), not patch only the changed cluster into the host's version. */
static void test_host_edit_between_syncs(void) {
    char base[512];
    uint8_t buf[12288];
    uint8_t got[12288];
    uint8_t sec[512];
    uint16_t xfer = 0U;
    uint16_t c0;
    geom_t g;
    vfat_dir_drive_t *drv;
    char path[1024];
    FILE *fp;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    snprintf(path, sizeof(path), "%s/EDIT.BIN", base);
    memset(buf, 'O', sizeof(buf));
    fp = fopen(path, "wb");
    if (fp != NULL) {
        fwrite(buf, 1U, sizeof(buf), fp);
        fclose(fp);
    }
    drv = vfat_dir_open(base, false, "EDIT");
    EXPECT_TRUE(drv != NULL);
    if (drv == NULL) {
        return;
    }
    g = get_geom(drv);
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    c0 = (uint16_t)(sec[32U + 26U] | (sec[32U + 27U] << 8));

    dos_fill_cluster(drv, &g, (uint16_t)(c0 + 1U), 'D');
    sleep_ms(30U);
    memset(buf, 'H', sizeof(buf));
    fp = fopen(path, "wb");
    if (fp != NULL) {
        fwrite(buf, 1U, sizeof(buf), fp);
        fclose(fp);
    }
    dos_fill_cluster(drv, &g, c0, 'E');

    memset(buf, 'E', 4096U);
    memset(&buf[4096], 'D', 4096U);
    memset(&buf[8192], 'H', 4096U);
    EXPECT_EQ_U32(slurp_host_file(base, "EDIT.BIN", got, sizeof(got)), 12288U);
    EXPECT_TRUE(memcmp(got, buf, 12288U) == 0);

    vfat_dir_close(drv);
    remove_host_file(base, "EDIT.BIN");
    remove_temp_dir(base);
}

/* Host replaces a backing file: after the rebuild no stale data is read. */
static void test_host_replace_not_stale(void) {
    char base[512];
    char path[1024];
    char tmp[1024];
    uint8_t sec[512];
    uint8_t buf[8192];
    uint16_t xfer = 0U;
    uint16_t c0;
    geom_t g;
    vfat_dir_drive_t *drv;

    if (!create_temp_dir(base, sizeof(base))) {
        EXPECT_TRUE(false);
        return;
    }
    memset(buf, 'O', sizeof(buf));
    snprintf(path, sizeof(path), "%s/REPL.BIN", base);
    snprintf(tmp, sizeof(tmp), "%s/NEW.TMP", base);
    {
        FILE *fp = fopen(path, "wb");
        if (fp != NULL) {
            fwrite(buf, 1U, sizeof(buf), fp);
            fclose(fp);
        }
    }
    drv = vfat_dir_open(base, false, "REPL");
    EXPECT_TRUE(drv != NULL);
    if (drv == NULL) {
        return;
    }
    g = get_geom(drv);
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    c0 = (uint16_t)(sec[32U + 26U] | (sec[32U + 27U] << 8));
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.data + ((uint32_t)c0 - 2U) * g.spc, 1U, sec, &xfer),
                  OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(sec[0], 'O');

    memset(buf, 'N', sizeof(buf));
    {
        FILE *fp = fopen(tmp, "wb");
        if (fp != NULL) {
            fwrite(buf, 1U, 8000U, fp);
            fclose(fp);
        }
    }
    EXPECT_TRUE(rename(tmp, path) == 0);
    expect_media_changed(drv);
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.root, 1U, sec, &xfer), OLNK_DOS_STATUS_DONE);
    c0 = (uint16_t)(sec[32U + 26U] | (sec[32U + 27U] << 8));
    EXPECT_EQ_U32(vfat_dir_read_sectors(drv, g.data + ((uint32_t)c0 - 2U) * g.spc, 1U, sec, &xfer),
                  OLNK_DOS_STATUS_DONE);
    EXPECT_EQ_U32(sec[0], 'N');
    EXPECT_EQ_U32(sec[511], 'N');
    vfat_dir_close(drv);
    remove_host_file(base, "REPL.BIN");
    remove_temp_dir(base);
}
#endif

int main(void) {
    char dir_path[512];
    vfat_dir_drive_t *drv = NULL;
    olnk_drive_info_t info;
    uint8_t sector_buf[512];
    uint16_t transferred = 0U;
    uint8_t media_status = 0U;
    uint16_t dos_st;

    if (!create_temp_dir(dir_path, sizeof(dir_path))) {
        fprintf(stderr, "FAIL: could not create temporary directory\n");
        return 1;
    }

    EXPECT_TRUE(write_host_file(dir_path, "SAMPLE.TXT", "Hello Virtual FAT16!\r\n"));

    drv = vfat_dir_open(dir_path, false, "TESTVOL");
    EXPECT_TRUE(drv != NULL);

    if (drv != NULL) {
        memset(&info, 0, sizeof(info));
        dos_st = vfat_dir_get_info(drv, &info);
        EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
        EXPECT_TRUE(info.present);
        EXPECT_EQ_U32(info.bpb.bytes_per_sector, 512U);

        memset(sector_buf, 0, sizeof(sector_buf));
        transferred = 0U;
        dos_st = vfat_dir_read_sectors(drv, 0UL, 1U, sector_buf, &transferred);
        EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(transferred, 1U);
        EXPECT_EQ_U32(sector_buf[510], 0x55U);
        EXPECT_EQ_U32(sector_buf[511], 0xAAU);

        media_status = 0U;
        memset(&info, 0, sizeof(info));
        dos_st = vfat_dir_media_check(drv, 0xF8U, &media_status, &info);
        EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(media_status, OLNK_MEDIA_UNCHANGED);

        EXPECT_TRUE(write_host_file(dir_path, "ADDED.TXT", "External host addition\r\n"));
        /* Wait past VFAT_RESCAN_MIN_MS (150 ms) so media_check rescans host dir. */
        sleep_ms(200U);

        media_status = 0U;
        memset(&info, 0, sizeof(info));
        dos_st = vfat_dir_media_check(drv, 0xF8U, &media_status, &info);
        EXPECT_EQ_U32(dos_st, OLNK_DOS_STATUS_DONE);
        EXPECT_EQ_U32(media_status, OLNK_MEDIA_CHANGED);

        vfat_dir_close(drv);
        drv = NULL;
    }

#ifndef _WIN32
    test_symlink_not_followed();
    test_file_collisions();
    test_subdir_in_flight();
    test_large_subdir();
    test_root_overflow();
    test_oversize_files();
    test_dos_name_mapping();
    test_rename_keeps_source();
    test_inplace_update();
    test_host_replace_not_stale();
    test_host_edit_between_syncs();
#endif

    remove_host_file(dir_path, "ADDED.TXT");
    remove_host_file(dir_path, "SAMPLE.TXT");
    remove_temp_dir(dir_path);

    if (g_failures != 0) {
        fprintf(stderr, "test_vfat_dir: %d failure(s)\n", g_failures);
        return 1;
    }

    printf("test_vfat_dir PASSED\n");
    return 0;
}
