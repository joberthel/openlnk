# cleanroom/Makefile - Portable POSIX fallback when CMake is not installed
CC      ?= cc
AR      ?= ar
CFLAGS  ?= -std=c99 -Wall -Wextra -Werror -pedantic -O2
INCLUDES := -Iinclude

# Git revision shown by --version (empty when git or a checkout is missing).
GIT_REV := $(shell git rev-parse --short HEAD 2>/dev/null)
ifneq ($(GIT_REV),)
GIT_DIRTY := $(shell git update-index -q --refresh >/dev/null 2>&1; git diff-index --quiet HEAD -- 2>/dev/null || echo -dirty)
VERSION_DEFS := -DOPENLNK_GIT_REV=\"$(GIT_REV)$(GIT_DIRTY)\"
endif

CORE_SRCS := src/openlnk.c src/crc16.c src/protocol.c src/storage_mem.c src/server.c src/client.c src/fxb.c
CORE_OBJS := $(CORE_SRCS:.c=.o)

OPENSVR_SRCS := desktop/main_server.c desktop/desktop_hal.c desktop/vfat_dir.c desktop/cli_out.c desktop/cli_progress.c desktop/server_help.c desktop/server_status.c
OPENSVR_HDRS := desktop/desktop_hal.h desktop/vfat_dir.h desktop/cli_out.h desktop/cli_progress.h desktop/server_help.h desktop/server_status.h include/openlnk/version.h

OPENLNK_SRCS := desktop/main_client.c desktop/desktop_hal.c desktop/client_fat.c desktop/cli_out.c desktop/cli_progress.c desktop/cli_xfer.c desktop/cli_tree.c desktop/client_help.c desktop/client_view.c
OPENLNK_HDRS := desktop/desktop_hal.h desktop/client_fat.h desktop/cli_out.h desktop/cli_progress.h desktop/cli_xfer.h desktop/cli_tree.h desktop/client_help.h desktop/client_view.h include/openlnk/version.h

ESP32_HAL_SRCS := ../esp32/src/esp32_hal_uart.c ../esp32/src/esp32_hal_sd.c ../esp32/src/esp32_hal_img.c ../esp32/src/esp32_server.c ../esp32/src/esp32_client.c ../esp32/src/esp32_client_vfs.c

.PHONY: all test clean

all: libopenlnk.a opensvr openlnk openlnk-vector-check test_libopenlnk test_dos_hal test_esp32_hal test_vfat_dir

%.o: %.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

libopenlnk.a: $(CORE_OBJS)
	$(AR) rcs $@ $(CORE_OBJS)

opensvr: $(OPENSVR_SRCS) $(OPENSVR_HDRS) libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) $(VERSION_DEFS) $(OPENSVR_SRCS) libopenlnk.a -o $@

openlnk: $(OPENLNK_SRCS) $(OPENLNK_HDRS) libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) $(VERSION_DEFS) $(OPENLNK_SRCS) libopenlnk.a -o $@

openlnk-vector-check: desktop/vector_check.c libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) desktop/vector_check.c libopenlnk.a -o $@

test_libopenlnk: tests/test_libopenlnk.c libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) tests/test_libopenlnk.c libopenlnk.a -o $@

test_dos_hal: tests/test_dos_hal.c dos/dos_hal_uart.c dos/dos_hal_disk.c dos/dos_hal_io.c dos/openlnk_sys_stub.c libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) -Idos tests/test_dos_hal.c dos/dos_hal_uart.c dos/dos_hal_disk.c dos/dos_hal_io.c dos/openlnk_sys_stub.c libopenlnk.a -o $@

test_esp32_hal: tests/test_esp32_hal.c $(ESP32_HAL_SRCS) ../esp32/include/openlnk_esp32.h libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) -I../esp32/include tests/test_esp32_hal.c $(ESP32_HAL_SRCS) libopenlnk.a -o $@

test_vfat_dir: tests/test_vfat_dir.c desktop/vfat_dir.c desktop/vfat_dir.h libopenlnk.a
	$(CC) $(CFLAGS) $(INCLUDES) -Idesktop tests/test_vfat_dir.c desktop/vfat_dir.c libopenlnk.a -o $@

test: all
	./test_libopenlnk
	./test_dos_hal
	./test_esp32_hal
	./test_vfat_dir
	./opensvr --self-test
	./openlnk --self-test

clean:
	rm -f $(CORE_OBJS) libopenlnk.a opensvr openlnk openlnk-vector-check test_libopenlnk test_dos_hal test_esp32_hal test_vfat_dir
