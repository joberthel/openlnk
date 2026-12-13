/* cleanroom/desktop/server_help.c - help texts of opensvr (see server_help.h). */

#include "server_help.h"
#include "cli_out.h"

void server_help_print_short_usage(FILE *out) {
    fputs("usage: opensvr --port <device> (--dir <folder> | --image <file>) [options]\n"
          "run 'opensvr --help' for details\n", out);
}

void server_help_print_full(FILE *out) {
    fputs("opensvr - share folders or disk images with a DOS PC over a serial cable\n"
          "\n"
          "The DOS PC sees the shares as extra drives (INTERLNK / INTERSVR compatible:\n"
          "use OPENLNK.SYS, INTERLNK.EXE or OPENLNK.EXE there). Can also copy files to\n"
          "a DOS PC that has nothing installed yet (--rcopy).\n"
          "\n"
          "Usage:\n"
          "  opensvr --port <device> --dir <folder> [options]\n"
          "  opensvr --port <device> --image <file> [options]\n"
#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
          "  opensvr --port <device> --rcopy <file>...\n"
#else
          "  opensvr --port <device> --rcopy <fxb.com> <file>...\n"
#endif
          "  opensvr --version | --help\n"
          "\n"
          "Options:\n"
          "  --port <device>      Serial port, e.g. /dev/ttyUSB0 or COM3\n"
          "  --dir <folder>       Share a folder as a drive (read-write; changes on\n"
          "                       either side show up on the other)\n"
          "  --image <file>       Share a disk image (raw FAT12/FAT16 or fixed-size\n"
          "                       VHD) as a drive\n"
          "  --drive <L>:<path>   Share a folder or image as server drive <L>: (the letter\n"
          "                       openlnk uses; on the DOS PC it sets the order), e.g.\n"
          "                       C:~/dos_share (can be repeated)\n"
          "  --label <name>       Volume label of --dir shares (up to 11 characters)\n"
          "  --read-only          Write-protect all shared drives\n"
          "  --lpt1 <file|->      Save DOS print jobs for LPT1 to a file (appended),\n"
          "                       or print them to the terminal with '-'\n"
          "  --lpt2, --lpt3       Same for LPT2 and LPT3\n"
          "  --baud <rate>        Highest speed to use, 1200 to 115200\n"
          "                       (default 115200)\n"
          "  --idle-timeout <ms>  Drop back to 9600 bps after this much idle time\n"
          "                       (default 60000, 0 = never)\n"
#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
          "  --rcopy <file>...    Copy files to a bare DOS PC. The receiver program\n"
          "                       (FXB.COM) is built in. See below.\n"
#else
          "  --rcopy <fxb.com> <file>...\n"
          "                       Copy files to a bare DOS PC. This build has no\n"
          "                       built-in receiver, so the first file must be\n"
          "                       FXB.COM. See below.\n"
#endif
          , out);
    fputs(CLI_COMMON_OPTIONS_HELP, out);
    fputs("  -h, --help           Show this help\n"
          "  --version            Show the version\n"
          "\n"
          "While running:\n"
          "  opensvr lists what it shares, then prints one line each time the DOS PC\n"
          "  connects. Press Ctrl-C (or send SIGTERM) to stop: changes the DOS PC made\n"
          "  in --dir folders are saved first, then it prints how long it ran and how\n"
          "  much was transferred. -q prints nothing; -v adds connection details.\n"
          "\n"
          "Copying files to a bare DOS PC (--rcopy):\n"
          "  On the DOS PC type 'MODE COM1:2400,N,8,1,P' and then 'CTTY COM1', then\n"
          "  run opensvr here. It sends a small receiver and then the files.\n"
          "\n"
          "Examples:\n"
          "  opensvr --port /dev/ttyUSB0 --dir ~/dos_share\n"
          "  opensvr --port COM3 --dir C:\\dos_share --label MYSHARE\n"
          "  opensvr --port /dev/ttyUSB0 --image games.vhd --read-only\n"
          "  opensvr --port /dev/ttyUSB0 --drive C:~/dos_share --drive D:tools.img\n"
#if defined(OPENLNK_HAVE_EMBEDDED_FXB)
          "  opensvr --port /dev/ttyUSB0 --rcopy OPENLNK.SYS OPENLNK.EXE\n"
#else
          "  opensvr --port /dev/ttyUSB0 --rcopy FXB.COM OPENLNK.SYS OPENLNK.EXE\n"
#endif
          "\n"
          "Advanced options (for developers and testing):\n"
          "  --pipe <prefix>      Use named pipes <prefix>.in/.out instead of a\n"
          "                       serial port (for 86Box; Linux and macOS)\n"
          "  --burst              Accept data without byte-by-byte echo (faster on\n"
          "                       good links; default: echo)\n"
          "  --pace-us <us>       Wait this many microseconds after each byte\n"
          "                       sent, in pipe mode (default 0)\n"
          "  --self-test          Run the built-in self-test and exit\n"
          "\n", out);
    fputs(CLI_EXIT_STATUS_HELP, out);
}
