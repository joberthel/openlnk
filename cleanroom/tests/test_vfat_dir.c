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
