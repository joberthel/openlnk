/* cleanroom/desktop/client_help.c - help texts of openlnk (see client_help.h). */

#include "client_help.h"
#include "cli_out.h"

#include <string.h>

enum {
    SCOPE_BOTH = 0,   /* command line and shell */
    SCOPE_CLI = 1,    /* command line only */
    SCOPE_SHELL = 2   /* interactive shell only */
};

typedef struct {
    const char *name;
    const char *alias;           /* second accepted name, or NULL */
    int scope;
    const char *summary;         /* one line, for the command lists */
    const char *usage;           /* command-line form */
    const char *shell_usage;     /* shell form, or NULL if identical */
    const char *description;
    const char *examples;        /* command-line examples */
    const char *shell_examples;  /* shell examples, or NULL to reuse `examples` */
} help_entry_t;

#define PORT_EX "openlnk --port /dev/ttyUSB0"

static const help_entry_t k_commands[] = {
    { "info", NULL, SCOPE_BOTH,
      "Show the connection and the drives of the DOS PC",
      "openlnk [options] info [--free]", "info [--free]",
      "Shows the connection and the drives that the DOS PC shares, with size,\n"
      "file system and label. The free space of a drive is shown when it can be\n"
      "read in about 2 seconds; for large drives on a slow link it is left out\n"
      "unless you give --free. Add -v for technical details (sector and cluster\n"
      "sizes, media ID, serial number, protocol version).\n"
      "This is what openlnk does when no command is given.\n"
      "\n"
      "Options:\n"
      "  --free             Always show the free space (can take 10 s or more)\n",
      "  " PORT_EX " info\n",
      "  info\n" },

    { "ls", "dir", SCOPE_BOTH,
      "List the files in a folder (also: dir)",
      "openlnk [options] ls [-l] [folder]", "ls [-l] [folder]",
      "Lists the files and folders in a folder of the DOS PC. Without a folder,\n"
      "the root of the selected drive is listed (in the shell: the current\n"
      "folder). A drive letter may be part of the path; both / and \\ work.\n"
      "\n"
      "Folders come first, then files, each sorted by name. Sizes are shown in\n"
      "KB and MB; the date and time are the ones stored on the DOS PC. The\n"
      "entries '.' and '..' are not listed. With -v, a column shows which files\n"
      "are read-only (R), hidden (H) or system files (S).\n"
      "\n"
      "Options:\n"
      "  -l, --bytes        Show exact sizes in bytes\n",
      "  " PORT_EX " ls\n"
      "  " PORT_EX " ls C:/GAMES\n"
      "  " PORT_EX " --unit D ls\n",
      "  ls\n"
      "  ls GAMES\n"
      "  ls D:\\\n" },

    { "cat", NULL, SCOPE_BOTH,
      "Print a file to the terminal",
      "openlnk [options] cat <remote-file>", "cat <remote-file>",
      "Prints the contents of a file of the DOS PC. Use it for text files; to\n"
      "keep a file, use 'get'.\n",
      "  " PORT_EX " cat C:/AUTOEXEC.BAT\n",
      "  cat AUTOEXEC.BAT\n" },

    { "get", NULL, SCOPE_BOTH,
      "Download a file",
      "openlnk [options] get [-f] [-r] <remote-path> [<local>]",
      "get [-f] [-r] <remote-path> [<local>]",
      "Copies a file from the DOS PC to this computer.\n"
      "\n"
      "Without <local>, the file is saved in the current folder under its own\n"
      "name. If <local> is a folder (or ends with / or \\), the file is saved\n"
      "inside it. Use '-' to write the file to standard output instead.\n"
      "An existing file is never overwritten unless you give -f. The file\n"
      "appears only when the download is complete, with the date and time it\n"
      "has on the DOS PC.\n"
      "\n"
      "With -r, a whole folder is downloaded with everything in it. It goes to\n"
      "./<FOLDER> by default. If <local> is an existing folder, the folder is\n"
      "created inside it; otherwise <local> becomes the new folder (like cp -r).\n"
      "Existing folders are merged. Existing files are never overwritten unless\n"
      "you give -f, and they are all checked before anything is downloaded.\n"
      "A transfer that fails stops at that file and says how many were done.\n"
      "Names on the DOS PC that cannot be used here (such as CON or names with\n"
      "/ or : in them) are reported before anything is downloaded.\n"
      "Without -r, a folder is an error. -v lists every file.\n"
      "\n"
      "Options:\n"
      "  -r, --recursive    Download a folder with everything in it\n"
      "  -o, --out <local>  Same as giving <local> as an argument\n"
      "  -f, --force        Replace files that already exist\n",
      "  " PORT_EX " get C:/CONFIG.SYS\n"
      "  " PORT_EX " get C:/CONFIG.SYS config.bak\n"
      "  " PORT_EX " get D:/GAMES/README.TXT downloads/\n"
      "  " PORT_EX " get -f C:/AUTOEXEC.BAT backup.bat\n"
      "  " PORT_EX " get -r D:/GAMES\n"
      "  " PORT_EX " get -r D:/GAMES backup/\n",
      "  get CONFIG.SYS\n"
      "  get CONFIG.SYS config.bak\n"
      "  get D:\\GAMES\\README.TXT downloads/\n"
      "  get -f AUTOEXEC.BAT backup.bat\n"
      "  get -r GAMES\n"
      "  get -r D:\\GAMES backup/\n" },

    { "put", NULL, SCOPE_BOTH,
      "Upload a file",
      "openlnk [options] put [-f] [-r] <local-path> [<remote>]",
      "put [-f] [-r] <local-path> [<remote>]",
      "Copies a file from this computer to the DOS PC.\n"
      "\n"
      "Without <remote>, the file goes into the root folder of the drive (in the\n"
      "shell: the current folder) under its own name in capital letters, e.g.\n"
      "notes.txt becomes NOTES.TXT. The name must fit DOS (up to 8 characters,\n"
      "a dot, up to 3); otherwise give <remote> yourself. If <remote> is a\n"
      "folder (or ends with / or \\), the file goes inside it.\n"
      "An existing file is never overwritten unless you give -f.\n"
      "\n"
      "With -r, a whole folder is uploaded with everything in it. It goes to\n"
      "<current folder>\\<FOLDER> in capital letters by default. If <remote> is an\n"
      "existing folder, the folder is created inside it; otherwise <remote>\n"
      "becomes the new folder. Existing folders are merged. Names are never\n"
      "shortened: every file and folder must already have a valid DOS name and\n"
      "no two names of a folder may become the same in capital letters\n"
      "(a.txt and A.TXT), and a whole path may have 64 characters at most.\n"
      "All of this and the existing files are checked before anything is\n"
      "uploaded. Symbolic links and special files are skipped with a warning.\n"
      "A transfer that fails (for example when the disk is full) stops at that\n"
      "file and says how many were done. Without -r, a folder is an error.\n"
      "-v lists every file.\n"
      "\n"
      "Options:\n"
      "  -r, --recursive    Upload a folder with everything in it\n"
      "  -f, --force        Replace files that already exist\n",
      "  " PORT_EX " put notes.txt\n"
      "  " PORT_EX " put game.zip D:/GAMES/GAME.ZIP\n"
      "  " PORT_EX " put report.txt C:/DOCS/\n"
      "  " PORT_EX " put -f longfilename.txt LONGFILE.TXT\n"
      "  " PORT_EX " put -r mygame\n"
      "  " PORT_EX " put -r mygame D:/GAMES/\n",
      "  put notes.txt\n"
      "  put game.zip GAMES\\GAME.ZIP\n"
      "  put report.txt DOCS\\\n"
      "  put -f longfilename.txt LONGFILE.TXT\n"
      "  put -r mygame\n"
      "  put -r mygame D:\\GAMES\\\n" },

    { "mkdir", NULL, SCOPE_BOTH,
      "Create a folder",
      "openlnk [options] mkdir <remote-folder>", "mkdir <remote-folder>",
      "Creates a folder on the DOS PC.\n",
      "  " PORT_EX " mkdir C:/BACKUP\n",
      "  mkdir BACKUP\n" },

    { "rm", NULL, SCOPE_BOTH,
      "Delete a file or an empty folder",
      "openlnk [options] rm <remote-path>", "rm <remote-path>",
      "Deletes a file or an empty folder on the DOS PC. This cannot be undone.\n",
      "  " PORT_EX " rm C:/TEMP/OLD.TXT\n",
      "  rm OLD.TXT\n" },

    { "dump", NULL, SCOPE_BOTH,
      "Save a whole drive as a disk image file",
      "openlnk [options] dump -o <image> [--start <sector>] [--count <n>]",
      "dump <image-file> [sector-count]",
      "Reads the raw sectors of a drive of the DOS PC into an image file.\n"
      "Without a sector count, the whole drive is saved.\n"
      "\n"
      "Options:\n"
      "  -o, --out <file>   Image file to write (required)\n"
      "  --start <sector>   First sector to read (default 0)\n"
      "  --count <n>        Number of sectors to read (default: to the end)\n",
      "  " PORT_EX " --unit C dump -o c-drive.img\n"
      "  " PORT_EX " dump -o boot.img --start 0 --count 64\n",
      "  dump c-drive.img\n"
      "  dump boot.img 64\n" },

    { "write-sector", NULL, SCOPE_CLI,
      "Write raw sectors to a drive (experts only)",
      "openlnk [options] write-sector --lba <sector> --in <file> [--verify]",
      NULL,
      "Writes the contents of a file (up to 8 KiB) to a drive of the DOS PC,\n"
      "starting at the given sector. This bypasses the file system and can\n"
      "destroy data; use it only if you know what you are doing.\n"
      "\n"
      "Options:\n"
      "  --lba <sector>     First sector to write (default 0)\n"
      "  --in <file>        File with the data to write (required)\n"
      "  --verify           Read the sectors back and compare\n",
      "  " PORT_EX " --unit D write-sector --lba 100 --in x.bin\n",
      NULL },

    { "shell", NULL, SCOPE_CLI,
      "Interactive session; stays connected while you are idle",
      "openlnk [options] shell", NULL,
      "Opens a prompt where you move around like in DOS ('D:', 'cd GAMES') and\n"
      "run commands without reconnecting. Type 'help' there for the commands.\n"
      "The connection is kept alive while you are idle.\n",
      "  " PORT_EX " shell\n",
      NULL },

    { "cd", "chdir", SCOPE_SHELL,
      "Change the current folder, or show it (also: chdir)",
      "cd [folder]", NULL,
      "Changes the current folder of the DOS PC. Without a folder, the current\n"
      "folder is shown. Typing a drive letter such as 'D:' switches drives.\n"
      "Relative paths start from the current folder.\n",
      NULL,
      "  cd GAMES\n"
      "  cd ..\n"
      "  D:\n" },

    { "unit", NULL, SCOPE_SHELL,
      "Switch to another drive",
      "unit <letter | number>", NULL,
      "Switches to another drive of the DOS PC, given as a letter (C) or a unit\n"
      "number (0 to 25). Typing 'C:' does the same.\n",
      NULL,
      "  unit D\n" },

    { "ping", NULL, SCOPE_SHELL,
      "Check that the other side still answers",
      "ping", NULL,
      "Sends a keepalive and reports whether the DOS PC answered.\n",
      NULL,
      "  ping\n" },

    { "help", NULL, SCOPE_BOTH,
      "Show help for a command",
      "openlnk help [command]", "help [command]",
      "Without a command, shows the list of commands. With a command, shows how\n"
      "to use it. 'openlnk <command> --help' shows the same text.\n",
      "  openlnk help get\n",
      "  help\n"
      "  help get\n" },

    { "quit", "exit", SCOPE_SHELL,
      "Leave the shell",
      "quit", NULL,
      "Closes the connection and leaves the shell (also: exit, Ctrl-D).\n"
      "Ctrl-C stops the running command only; it does not leave the shell.\n",
      NULL,
      "  quit\n" }
};

#define N_COMMANDS (sizeof(k_commands) / sizeof(k_commands[0]))

static const help_entry_t *find_entry(const char *name) {
    size_t n;
    for (n = 0U; n < N_COMMANDS; ++n) {
        const help_entry_t *e = &k_commands[n];
        if ((strcmp(name, e->name) == 0) ||
            ((e->alias != NULL) && (strcmp(name, e->alias) == 0))) {
            return e;
        }
    }
    return NULL;
}

void client_help_print_short_usage(FILE *out) {
    fputs("usage: openlnk [options] <command> [args]\n"
          "run 'openlnk --help' for details\n", out);
}

static void print_command_list(FILE *out, int in_shell) {
    size_t n;
    for (n = 0U; n < N_COMMANDS; ++n) {
        const help_entry_t *e = &k_commands[n];
        if (in_shell ? (e->scope == SCOPE_CLI) : (e->scope == SCOPE_SHELL)) {
            continue;
        }
        fprintf(out, "  %-13s %s\n", e->name, e->summary);
    }
}

void client_help_print_full(FILE *out) {
    fputs("openlnk - access the drives of a DOS PC over a serial cable\n"
          "\n"
          "Lists, downloads and uploads files on a DOS PC that runs OPENSVR.EXE or\n"
          "Microsoft INTERSVR (INTERLNK compatible), or on a PC running opensvr.\n"
          "\n"
          "Usage:\n"
          "  openlnk --port <device> [options] <command> [args]\n"
          "  openlnk <command> --help       Help for one command\n"
          "  openlnk help <command>         (same)\n"
          "  openlnk --version\n"
          "\n"
          "Commands (without a command, 'info' is run):\n", out);
    print_command_list(out, 0);
    fputs("\n"
          "Options:\n"
          "  --port <device>      Serial port, e.g. /dev/ttyUSB0 or COM3\n"
          "  --unit <drive>       Drive of the DOS PC to use: a letter (C) or a\n"
          "                       number (0..25). Default: the first drive that\n"
          "                       is ready. A drive in the path (D:/FILE) wins.\n"
          "  --baud <rate>        Highest speed to use, 1200 to 115200\n"
          "                       (default 115200)\n"
          "  --force-echo         Slower but safer transfers for very old PCs\n"
          "                       (XT / 8250 serial chip)\n"
          "  -o, --out <file>     Local file (get, dump)\n"
          "  -f, --force          Overwrite existing files (get, put)\n"
          "  -r, --recursive      A whole folder with everything in it (get, put)\n"
          "  -l, --bytes          Exact sizes in bytes (ls)\n"
          "  --free               Always show the free space (info)\n"
          "  --in <file>          Input file (write-sector)\n"
          "  --lba <sector>       First sector (write-sector)\n"
          "  --start <sector>     First sector (dump)\n"
          "  --count <n>          Number of sectors (dump)\n"
          "  --verify             Read back and compare (write-sector)\n", out);
    fputs(CLI_COMMON_OPTIONS_HELP, out);
    fputs("  -h, --help           Show this help\n"
          "  --version            Show the version\n"
          "\n"
          "Examples:\n"
          "  " PORT_EX " info\n"
          "  " PORT_EX " ls C:/GAMES\n"
          "  " PORT_EX " get C:/CONFIG.SYS\n"
          "  " PORT_EX " put notes.txt D:/NOTES.TXT\n"
          "  " PORT_EX " shell\n"
          "\n"
          "Advanced options (for developers and testing):\n"
          "  --pipe <prefix>      Use named pipes <prefix>.in/.out instead of a\n"
          "                       serial port (for 86Box; Linux and macOS)\n"
          "  --peer-pipe <prefix> Same, but connect to 'opensvr --pipe <prefix>'\n"
          "                       running on this computer\n"
          "  --burst              Do not ask for byte-by-byte echo when receiving\n"
          "                       (default; use --force-echo to require echo)\n"
          "  --pace-us <us>       Wait this many microseconds after each byte\n"
          "                       sent, in pipe modes (default 0)\n"
          "  --retries <n>        Connection attempts before giving up\n"
          "                       (default 25)\n"
          "  --self-test          Run the built-in self-test and exit\n"
          "\n", out);
    fputs(CLI_EXIT_STATUS_HELP, out);
}

int client_help_print_command(FILE *out, const char *name, int in_shell) {
    const help_entry_t *e = find_entry(name);
    const char *usage;
    const char *examples;

    if (e == NULL) {
        return 0;
    }
    usage = (in_shell && (e->shell_usage != NULL)) ? e->shell_usage : e->usage;
    examples = (in_shell && (e->shell_examples != NULL)) ? e->shell_examples : e->examples;
    if ((e->scope == SCOPE_CLI) && in_shell) {
        examples = NULL;
    }
    if ((e->scope == SCOPE_SHELL) && !in_shell) {
        examples = NULL;
    }

    fprintf(out, "Usage: %s\n\n%s", usage, e->description);
    if (examples != NULL) {
        fprintf(out, "\nExamples:\n%s", examples);
    }
    if ((e->scope == SCOPE_CLI) && in_shell) {
        fputs("\nThis command is not available inside the shell; run it from the\n"
              "command line.\n", out);
    } else if ((e->scope == SCOPE_SHELL) && !in_shell) {
        fputs("\nThis command is only available inside 'openlnk shell'.\n", out);
    }
    return 1;
}

void client_help_print_shell_overview(FILE *out) {
    fputs("Commands:\n", out);
    print_command_list(out, 1);
    fputs("\n"
          "Type 'help <command>' for details. Typing a drive letter such as 'D:'\n"
          "switches drives. Remote paths may include a drive (D:\\GAMES) and are\n"
          "relative to the current folder unless they start with \\ or /.\n", out);
}
