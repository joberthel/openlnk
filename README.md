# OpenLNK

**A modern, open-source replacement for MS-DOS `INTERLNK` / `INTERSVR`, fully compatible with the original protocol.**

MS-DOS 6.x shipped with `INTERLNK.EXE` and `INTERSVR.EXE`: connect two PCs with a serial cable, and the drives of one PC show up as drive letters on the other. OpenLNK speaks the same protocol, so you can connect a vintage DOS PC to a modern Mac, Linux or Windows machine, or use it as a drop-in replacement on the DOS side.

- **Share a folder from your modern PC** as a drive letter on a DOS PC (`D:`, `E:`, ...).
- **Read and write the drives of a DOS PC** from macOS, Linux or Windows.
- **Mix and match freely:** every OpenLNK program works with the original Microsoft tools and with every other OpenLNK program.
- **Only a 3-wire null-modem cable is needed**, at up to 115200 bps.
- **Tested on real hardware:** real MS-DOS PCs, 86Box, and an ESP32 connected to an NEC V30 (see [COMPATIBILITY.md](COMPATIBILITY.md)).

| Program | Runs on | Replaces | What it does |
| :--- | :--- | :--- | :--- |
| `opensvr` | macOS / Linux / Windows | `INTERSVR.EXE` | Shares folders or disk images with a DOS PC |
| `openlnk` | macOS / Linux / Windows | `INTERLNK.EXE` | Reads and writes the drives of a DOS PC |
| `OPENLNK.SYS` | MS-DOS | `INTERLNK.EXE` | `CONFIG.SYS` driver that adds remote drives as drive letters |
| `OPENSVR.EXE` | MS-DOS | `INTERSVR.EXE` | Shares local DOS drives over COM1–COM4 |
| `OPENLNK.EXE` | MS-DOS | – | Small client for the DOS prompt (list files, download files), no reboot needed |
| `FXB.COM` | MS-DOS | `INTERSVR /RCOPY` | Copies OpenLNK onto a DOS PC that has nothing installed yet |
| ESP32 firmware | ESP32 | both | Server or client on a microcontroller (see [esp32/README.md](esp32/README.md)) |

---

## Installation

### Prebuilt binaries

Download the archive for your platform from [GitHub Releases](https://github.com/joberthel/openlnk/releases):

| Archive | Contents |
| :--- | :--- |
| `openlnk-vX.Y.Z-linux-x86_64.tar.gz` / `-linux-arm64.tar.gz` | `opensvr`, `openlnk` |
| `openlnk-vX.Y.Z-macos-universal.tar.gz` | `opensvr`, `openlnk` (Intel + Apple Silicon) |
| `openlnk-vX.Y.Z-windows-x86_64.zip` | `opensvr.exe`, `openlnk.exe` |
| `openlnk-vX.Y.Z-dos16.zip` | `OPENLNK.SYS`, `OPENSVR.EXE`, `OPENLNK.EXE`, `FXB.COM` |
| `openlnk-vX.Y.Z-arduino-esp32.zip` | Arduino / PlatformIO library for ESP32 |

Unpack the archive and put the binaries somewhere on your `PATH`.

> **macOS:** The binaries are signed but not notarized by Apple. If you downloaded the archive in a browser, remove the quarantine flag before unpacking:
> ```bash
> xattr -c openlnk-vX.Y.Z-macos-universal.tar.gz
> tar -xzf openlnk-vX.Y.Z-macos-universal.tar.gz
> ```

**No floppy or CF card needed for the DOS PC:** [`opensvr --rcopy`](#copy-openlnk-onto-a-bare-dos-pc---rcopy) copies the DOS programs over the serial cable, even when nothing is installed on the DOS PC yet.

### Build from source

**Desktop tools (`opensvr`, `openlnk`):** you need CMake and a C99 compiler (GCC, Clang or MSVC).

```bash
git clone https://github.com/joberthel/openlnk.git
cd openlnk
cmake -S cleanroom -B cleanroom/build -DCMAKE_BUILD_TYPE=Release
cmake --build cleanroom/build
ctest --test-dir cleanroom/build --output-on-failure   # optional: run the tests
```

The binaries end up in `cleanroom/build/` (on Windows/MSVC in `cleanroom/build/Release/`). Without CMake on Linux/macOS, `make -C cleanroom` works too.

**DOS programs:** these are built with Open Watcom v2. The easiest way is the provided Docker image:

```bash
docker build --platform linux/amd64 -t openlnk-watcom -f tools/docker/Dockerfile.watcom .
docker run --rm --platform linux/amd64 -v "$PWD:/workspace" openlnk-watcom
```

The results end up in `cleanroom/dos/build/`. For a local Open Watcom installation, see [cleanroom/dos/README.md](cleanroom/dos/README.md#building-from-source-open-watcom-v2).

**ESP32:** see [esp32/README.md](esp32/README.md) (ESP-IDF, PlatformIO and Arduino).

---

## Connecting the cable

- Use a **null-modem cable** (crossover cable), not a straight-through modem cable. Three wires are enough: TXD↔RXD, RXD↔TXD, GND↔GND.
- On a modern PC, any USB-to-RS232 adapter works (e.g. PL2303 or FTDI). The port is `/dev/cu.usbserial-*` on macOS, `/dev/ttyUSB0` on Linux, and `COM3` (or similar) on Windows.
- Both sides connect at 9600 bps and then automatically switch up to the fastest speed that works reliably (up to 115200 bps).
- Old PCs without a 16550A UART (e.g. 8088/XT) can lose data at high speeds. Limit the speed with `--baud 9600` (modern) or `/BAUD:9600` (DOS).

Pinouts and troubleshooting: [cleanroom/dos/README.md](cleanroom/dos/README.md#hardware-requirements--null-modem-wiring).

---

## Example 1: Use a modern PC as a drive for a DOS PC

On the modern PC, share a folder:

```bash
opensvr --port /dev/ttyUSB0 --dir ~/dos_share
```

On the DOS PC, add the driver to `CONFIG.SYS` and reboot (the original `DEVICE=C:\DOS\INTERLNK.EXE` works too):

```dosini
DEVICE=C:\OPENLNK\OPENLNK.SYS /COM1
```

The folder now shows up as a normal drive on the DOS PC:

```bat
DIR D:
COPY C:\AUTOEXEC.BAT D:\
```

Changes you make in the folder on the modern PC show up on the DOS PC right away.

## Example 2: Access a DOS PC from a modern PC

On the DOS PC, start the server. Without drive letters it shares all local drives (the original `INTERSVR` works too):

```bat
OPENSVR /COM1
```

On the modern PC:

```bash
openlnk --port /dev/ttyUSB0 info                       # show remote drives
openlnk --port /dev/ttyUSB0 ls C:                      # list files on C:
openlnk --port /dev/ttyUSB0 get C:/CONFIG.SYS -o config.sys
openlnk --port /dev/ttyUSB0 shell                      # interactive session
```

---

## `opensvr` – the server (macOS / Linux / Windows)

`opensvr` shares folders, disk images or printers with a DOS PC. The DOS PC uses `OPENLNK.SYS`, `INTERLNK.EXE`, `OPENLNK.EXE` or an ESP32 client to connect.

```bash
# Share a folder as a FAT16 drive (read-write, live updates)
opensvr --port /dev/ttyUSB0 --dir ~/dos_share --label MYSHARE

# Share a disk image (raw FAT12/FAT16 .img or fixed-size .vhd)
opensvr --port /dev/ttyUSB0 --image games.vhd

# Several drives with fixed server letters (C: and D:), write-protected
opensvr --port /dev/ttyUSB0 --drive C:~/dos_share --drive D:tools.img --read-only

# Catch DOS print jobs (LPT1) in a file, or print them to the terminal with "-"
opensvr --port /dev/ttyUSB0 --dir ~/dos_share --lpt1 printout.txt

# Windows
opensvr.exe --port COM3 --dir C:\dos_share
```

| Option | Description |
| :--- | :--- |
| `--port <device>` | Serial port (`/dev/ttyUSB0`, `/dev/cu.usbserial-*`, `COM3`, ...) |
| `--dir <folder>` | Share a folder as a virtual FAT16 drive |
| `--image <file>` | Share a raw `.img` (FAT12/FAT16) or a fixed-size `.vhd` |
| `--drive <L>:<path>` | Share a folder or image as server drive `<L>:` (the letter `openlnk` uses; on the DOS PC it sets the order; can be repeated) |
| `--label <name>` | Volume label for `--dir` shares (up to 11 characters) |
| `--read-only` | Write-protect all shared drives |
| `--lpt1` / `--lpt2` / `--lpt3 <file\|->` | Redirect a DOS printer port to a file or to the terminal |
| `--baud <rate>` | Maximum speed (default `115200`) |
| `--idle-timeout <ms>` | Drop back to 9600 bps after this much idle time (default `60000`, `0` = never) |
| `--rcopy <files...>` | Copy files onto a bare DOS PC (see below) |
| `-q`, `--quiet` | Print only errors and warnings |
| `-v`, `--verbose` | Show more detail (`-vv`: protocol events) |
| `--color <when>` | `auto` (default), `always` or `never` |
| `-h`, `--help` | Show the help (running `opensvr` without arguments prints a short usage and exits with `2`) |
| `--version` | Show the version and the Git revision, e.g. `opensvr 0.3.2 (abc1234)` |

Advanced options, for developers and testing (also listed in `opensvr --help`):

| Option | Description |
| :--- | :--- |
| `--pipe <prefix>` | Use named pipes `<prefix>.in` / `<prefix>.out` instead of a serial port, e.g. for 86Box (Linux and macOS) |
| `--burst` | Accept data without byte-by-byte echo (faster on good links) |
| `--pace-us <us>` | Wait this many microseconds after each byte sent, in pipe mode (default `0`) |
| `--self-test` | Run the built-in self-test and exit |

**What you see while it runs.** `opensvr` first lists what it shares, then prints one line per DOS PC connection with the local time (it does not log individual requests):

```
opensvr 0.3.2 - sharing 2 drives on /dev/ttyUSB0 (up to 115200 baud)
  A:  ~/dos_share  folder, 31.3 MB, read-write
  B:  games.img    disk image, 1.4 MB, read-only
  openlnk and INTERLNK use these letters; on the DOS PC, OPENLNK.SYS gives the drives its next free letters in this order.
  LPT1 -> print.txt
Waiting for the DOS PC... (press Ctrl-C to stop)
14:02:11  DOS PC connected (115200 baud)
14:09:40  DOS PC idle for a while; link back to 9600 baud
```

The letters shown are the server drive letters: shares get `A:`, `B:`, ... in the order given, or the letter you set with `--drive`. `openlnk` and `INTERLNK` use these letters. On the DOS PC, `OPENLNK.SYS` gives the drives its own next free letters, in the same order. `-q` prints nothing at all (errors and warnings still appear), `-v` adds details such as the frame mode, idle timeout and speed changes plus a short summary per session. The server keeps running between DOS sessions, so you can reboot or reconnect the DOS PC at any time. Problems while saving DOS changes to a `--dir` folder (name clashes, unusable names, files that do not fit) are reported as warnings, a limited number of each kind.

**Stopping.** Press Ctrl-C (also Ctrl-Break or closing the window on Windows; `SIGTERM` and `SIGHUP` on Linux and macOS; when started with `nohup`, `SIGHUP` stays ignored). `opensvr` drops the request it is working on, saves everything the DOS PC changed in `--dir` folders to the host folder, closes the printer files and the serial port, and prints one line, for example `Stopped after 1 h 12 min - 3 sessions, 2.1 MB read, 340 KB written`. Everything the DOS PC has finished writing is saved on a normal stop. A second Ctrl-C during that last step quits immediately (unsaved changes may then be lost). Exit status is `0` after a stop you asked for, and `3` if the serial port disappeared (for example the USB adapter was unplugged; no "Stopped" line is printed then, only the error). Pressing Ctrl-C during `--rcopy` aborts the copy with an error message and exit status `1`; the DOS PC may then need a reset.

**Limits of `--dir` shares:** the folder becomes a virtual FAT16 drive of up to about 500 MiB. Files beyond that are not visible to DOS, and the FAT16 root directory holds 511 entries (subfolders can have any number). `opensvr` prints a warning when something is left out. File names are mapped to 8.3 names (long names get unique `NAME~1.EXT`-style names). DOS-created names with characters above 0x7F are assumed to be CP437 and stored as UTF-8 on the host (skipped on Windows hosts); names with special characters (`: * ? " < > |`, control characters, leading `.`) or reserved device names (`CON`, `NUL`, `COM1`, ...) are not synced.

### Copy OpenLNK onto a bare DOS PC (`--rcopy`)

Works like `INTERSVR /RCOPY`. This lets you copy files onto a DOS PC that has nothing installed yet, using only the serial cable.

1. On the DOS PC, redirect the console to the serial port. Don't leave out the `,P`: without it, DOS inserts junk bytes into the upload whenever the line is idle for a moment.
   ```bat
   MODE COM1:2400,N,8,1,P
   CTTY COM1
   ```
2. On the modern PC, list the files to copy:
   ```bash
   opensvr --port /dev/ttyUSB0 --rcopy OPENLNK.SYS OPENLNK.EXE OPENSVR.EXE
   ```

`opensvr` first types a small receiver (`FXB.COM`) into the DOS PC at 2400 bps. The receiver then fetches the files at 38400 bps with checksums and gives the console back to the DOS PC when it's done. On slow PCs (8088/V30) this takes a little longer, since `opensvr` automatically switches to a slower, byte-by-byte confirmed transfer.

The release binaries have `FXB.COM` built in. If you built `opensvr` yourself, either pass the receiver as the first file (`--rcopy path/to/FXB.COM OPENLNK.SYS ...`; the help then shows `--rcopy <fxb.com> <file>...`) or embed it at build time with `-DOPENLNK_FXB_COM=path/to/FXB.COM`.

---

## `openlnk` – the client (macOS / Linux / Windows)

`openlnk` connects to a DOS PC running `OPENSVR.EXE` or `INTERSVR.EXE` (or to another `opensvr`) and works with its drives.

```text
openlnk --port <device> [--unit <drive>] <command> [args...]
```

| Command | Description |
| :--- | :--- |
| `info [--free]` | Show the connection and the remote drives with size, label and free space (default) |
| `ls [-l] [folder]` | List files (also `dir`); `-l` shows exact sizes in bytes |
| `cat <file>` | Print a file to the terminal |
| `get [-f] [-r] <path> [<local>]` | Download a file (into the current folder, or to `<local>`); `-r` downloads a whole folder |
| `put [-f] [-r] <local> [<remote>]` | Upload a file (to the root folder, or to `<remote>`); `-r` uploads a whole folder |
| `mkdir <folder>` | Create a folder |
| `rm <path>` | Delete a file or an empty folder |
| `dump -o <image.img>` | Save a whole remote drive as a disk image |
| `write-sector --lba <n> --in <file>` | Write raw sectors (for experts) |
| `shell` | Interactive session; the connection stays open while you're idle |
| `help [command]` | Show help for a command (same as `<command> --help`) |

### Listing files and drives

`ls` (or `dir`) prints one line per entry: name, size and the date and time stored on the DOS PC. Folders come first, then files, each sorted by name; `.` and `..` are not shown (also in the shell). Sizes are in KB/MB; `-l` (or `--bytes`) gives exact bytes, `-v` adds a column with `R` (read-only), `H` (hidden) and `S` (system) for files that have those flags. The first line is the folder and the volume label; the last line is the total.

```text
$ openlnk --port /dev/ttyUSB0 ls C:/GAMES
C:\GAMES  (label MYSHARE)

  DOOM          <DIR>  1994-03-02 18:10
  SAVES         <DIR>  1994-03-02 18:12
  README.TXT   1.2 KB  1994-03-02 18:10
  SETUP.EXE   48.0 KB  1994-03-02 18:09

2 files (49.2 KB), 2 folders
```

`info` shows the connection and the drives, in the drive letters of the DOS PC:

```text
$ openlnk --port /dev/ttyUSB0 info
Connected to the DOS PC on /dev/ttyUSB0 at 115200 baud
Drives:
  C:  32.0 MB  FAT16  label MYSHARE  (12.3 MB free)
  D:  not ready
```

`info -v` adds a "Details" block (sector and cluster sizes, FAT layout, media ID, serial number, protocol version). Free space is shown by `info` only. It needs the whole allocation table of each drive (12 KB or less for a floppy, up to 128 KB for a large drive), which takes 1 to 12 seconds at 115200 baud, and `ls` never reads it. `info` reads it only when that takes about 2 seconds or less; otherwise the drive line has no free value and a hint on stderr says so. `info --free` always reads it. A drive that cannot be read is shown as `unreadable (...)` and does not stop `info`.

Long transfers (`get`, `put`, `dump`, and `opensvr --rcopy`) show a progress line on the terminal: a bar, percentage, size, speed and time left. It appears only when the messages go to a terminal and `-q` is not used, so scripts and pipes see no extra output. `cat` and `get <file> -` show it only when their data is redirected, not when it goes to the same screen.

| Option | Description |
| :--- | :--- |
| `--port <device>` | Serial port |
| `--unit <L>` | Remote drive letter (`C`) or unit number (`0`–`25`); default: the first drive that's ready |
| `--baud <rate>` | Maximum speed (default `115200`) |
| `--force-echo` | Slower but safer transfers for very old PCs (XT/8250) |
| `-o`, `--out <file>` | Local file (`get`, `dump`) |
| `-f`, `--force` | Overwrite existing files (`get`, `put`) |
| `-r`, `--recursive` | A whole folder with everything in it (`get`, `put`) |
| `--in <file>`, `--lba <sector>`, `--verify` | Input file, first sector and read-back check for `write-sector` |
| `--start <sector>`, `--count <n>` | Sector range for `dump` |
| `-q`, `--quiet` | Print only errors, warnings and the requested data |
| `-v`, `--verbose` | Also show connection details |
| `--color <when>` | `auto` (default), `always` or `never` |
| `-h`, `--help` | Show the help |
| `--version` | Show the version and the Git revision, e.g. `openlnk 0.3.2 (abc1234)` |

Advanced options, for developers and testing (also listed in `openlnk --help`):

| Option | Description |
| :--- | :--- |
| `--pipe <prefix>` | Use named pipes `<prefix>.in` / `<prefix>.out` instead of a serial port, e.g. for 86Box (Linux and macOS) |
| `--peer-pipe <prefix>` | Like `--pipe`, but connect to an `opensvr --pipe <prefix>` running on the same computer |
| `--burst` | Don't ask for byte-by-byte echo when receiving (faster on good links) |
| `--pace-us <us>` | Wait this many microseconds after each byte sent, in pipe modes (default `0`) |
| `--retries <n>` | Connection attempts before giving up (default `25`) |
| `--self-test` | Run the built-in self-test and exit |

Remote paths can include the drive letter and subfolders, e.g. `openlnk --port COM3 get D:/GAMES/README.TXT` (`/` and `\` both work). A drive in the path overrides `--unit`.

Help is built in: `openlnk --help` lists all commands and options, and `openlnk <command> --help` (or `openlnk help <command>`) shows usage, a description and examples for one command without connecting. Inside the `shell`, `help` lists the commands and `help <command>` shows the same text. Running `openlnk` without arguments prints a short usage and exits with `2`. The version is shown with `--version`; the Git revision in brackets (with `-dirty` for uncommitted changes) is left out when the program was built outside a Git checkout.

In the `shell`, you move around like in DOS: `D:` switches drives, `cd GAMES`, `cd ..` and `cd \` change the directory, and relative paths start from there:

```text
openlnk C:\> D:
openlnk D:\> cd GAMES
openlnk D:\GAMES> get README.TXT readme.txt
openlnk D:\GAMES> put savegame.dat
```

### Downloading and uploading files

`get` and `put` work the same on the command line and in the `shell`:

```sh
openlnk --port /dev/ttyUSB0 get C:/CONFIG.SYS              # saved as CONFIG.SYS in the current folder
openlnk --port /dev/ttyUSB0 get C:/CONFIG.SYS config.bak   # saved under another name
openlnk --port /dev/ttyUSB0 get C:/CONFIG.SYS downloads/   # saved inside the folder 'downloads'
openlnk --port /dev/ttyUSB0 get C:/CONFIG.SYS -            # written to standard output (like cat)
openlnk --port /dev/ttyUSB0 put notes.txt                  # uploaded as NOTES.TXT
openlnk --port /dev/ttyUSB0 put notes.txt D:/DOCS/         # uploaded into the folder D:\DOCS
openlnk --port /dev/ttyUSB0 put long-name.txt LONGNAME.TXT # DOS name given explicitly
```

- `get` without a local name saves the file in the current folder under its name on the DOS PC. `<local>` may also be given as `-o <local>`.
- `put` without a remote name uses the local file name in capital letters (`notes.txt` becomes `NOTES.TXT`) and puts it in the root folder of the drive (in the `shell`: the current folder). If the name does not fit DOS 8.3 (too long, more than one dot, spaces or other special characters), `put` stops with exit status `2` and asks for an explicit remote name; it never invents `~1` names.
- A folder given as the target (an existing folder, or a name ending in `/` or `\`) receives the file under its own name.
- Existing files are never overwritten unless you add `-f`/`--force`; otherwise the command fails with exit status `1` and the hint `use -f to overwrite`, before anything is transferred.
- A name that starts with `-` needs `--` in front of it, e.g. `openlnk --port /dev/ttyUSB0 get -- -NOTES.TXT`.
- A download is written to a temporary file next to the target and renamed when it is complete, so an interrupted or failed `get` leaves neither a partial file nor damages an existing one (also with `-f`). Because of this, a symbolic link at the destination is replaced by the downloaded file, not written through.
- To print a file on the screen or pipe it, use `cat <file>` (or `get <file> -`).
- Downloaded files get the date and time they have on the DOS PC.
- Without `-r`, `get` and `put` refuse a folder (exit status `2`, hint `use -r to download a folder` / `use -r to upload a folder`). Press Ctrl-C to stop a transfer: the partial download is removed and the command exits with status `1`.

### Whole folders: `get -r` and `put -r`

```
openlnk --port /dev/ttyUSB0 get -r D:/GAMES                # creates ./GAMES with everything from D:\GAMES
openlnk --port /dev/ttyUSB0 get -r D:/GAMES backup/        # backup/ exists: creates backup/GAMES
openlnk --port /dev/ttyUSB0 get -r D:/GAMES mygames        # mygames does not exist: it becomes the new folder
openlnk --port /dev/ttyUSB0 put -r mygame                  # uploads to \MYGAME on the drive (in the shell: in the current folder)
openlnk --port /dev/ttyUSB0 put -r mygame D:/GAMES/        # D:\GAMES exists: creates D:\GAMES\MYGAME
openlnk --port /dev/ttyUSB0 put -r -f mygame D:/OLD        # D:\OLD does not exist: it becomes the new folder, files are replaced
```

Both give one progress bar for the whole folder (the label shows the current file and `(n/N)`), and a result line such as `Downloaded GAMES (12 files, 3 folders, 1.2 MB in 14 s, 85 KB/s) to ./GAMES`. `-v` also prints a line per file, `-q` prints nothing. The rules are those of `cp -r`:

- The target is `<local>/<FOLDER>` if `<local>` is an existing folder (or ends in `/`), otherwise `<local>` itself is the new folder; without `<local>` it is `./<FOLDER>` (`put`: `<FOLDER>` in capital letters in the root folder of the drive, in the `shell` the current folder). The parent folder must exist. Existing folders are merged into. `get -r` of a file is a plain `get`; `get -r` of a whole drive (`get -r D:/ target`) needs the target folder.
- Everything is checked before the first byte is transferred. Existing files stop the command with exit status `1` and a list of up to 5 of them, unless you add `-f`; a file where a folder is needed (or the other way round) always stops it.
- `put -r` never shortens names: every file and folder name must be a valid DOS 8.3 name (capital letters are added automatically) and no two names in one folder may become the same (`a.txt` and `A.TXT`), and a whole DOS path may have 64 characters at most. Otherwise the command stops with exit status `2` and lists up to 10 offending paths; nothing has been uploaded. Rename them and try again.
- `put -r` skips symbolic links and special files with a warning, and does not follow links to folders.
- `get -r` checks the names on the DOS PC while it reads the folder, before anything is downloaded. Characters above 127 are read as code page 437 and written as UTF-8 (not on Windows, where such names are refused). Names that cannot be used as file names here (`/ \ : * ? " < > |`, control characters, an empty name or one that starts with a dot, the Windows device names `CON`, `NUL`, `COM1` and so on) and names that would become equal on this computer stop the command with exit status `2` and a list of the offending paths.
- Ctrl-C stops a running transfer. In the `shell` it ends only that command (the file being downloaded is removed) and you stay at the prompt; Ctrl-C at an idle prompt only reminds you to type `quit`.
- The transfer stops at the first error (or Ctrl-C), names the file and says how many files were done (`stopped at SUB/A.TXT: 3 of 12 files uploaded`); the exit status is that of the error (for example `3` when the connection is lost). When the drive is full or the root folder has no free entry, some files may already be on the DOS PC. A download never leaves a partial file behind.

### Quiet and verbose output

Both tools write only the data you asked for to stdout (file contents for `cat` and `get <file> -`, listings for `ls`, the output of `info`), so it can be piped or redirected safely. Everything else, such as the short result line after a transfer (`Downloaded HELLO.TXT (1.2 KB) to hello.txt`), goes to stderr.

- `-q` / `--quiet`: no result or progress lines; errors and warnings are still shown.
- `-v` / `--verbose`: also show connection details. `-vv` adds protocol events (`opensvr`).
- Color: the `error:`, `warning:` and `hint:` labels are colored only when stderr is a terminal. Set the `NO_COLOR` environment variable, or use `--color never`, to turn it off; `--color always` forces it.

### Errors and exit codes

Both `openlnk` and `opensvr` report problems on the error output (stderr) in one format, optionally followed by a hint, and leave the normal output (stdout) clean:

```text
openlnk: error: no such serial port '/dev/ttyUSB9'
openlnk: hint: check the device name (on Linux usually /dev/ttyUSB0 or /dev/ttyS0, on macOS /dev/cu.usbserial-*)
```

The exit status tells scripts what happened:

| Code | Meaning |
| :--- | :--- |
| `0` | Success |
| `1` | Failure (transfer or I/O error, a file that already exists and `-f` was not given, error reported by the other side) |
| `2` | Usage error (unknown option or command, missing or invalid argument) |
| `3` | Cannot connect (port cannot be opened, no answer from the other computer, connection lost) |
| `4` | Not found (remote or local file or folder does not exist) |

In the interactive `shell`, a failing command prints its error and the shell carries on; the shell exits with `0` unless the connection was lost (`3`).

---

## The DOS programs

The DOS versions run on any PC from the 8086/8088 onward with MS-DOS 5.0 or later. They need very little memory and talk to the UART (8250/16450/16550A) directly. Full reference: [cleanroom/dos/README.md](cleanroom/dos/README.md).

### `OPENLNK.SYS` – remote drives as drive letters

Replaces `DEVICE=INTERLNK.EXE` in `CONFIG.SYS`:

```dosini
DEVICE=C:\OPENLNK\OPENLNK.SYS /COM1 /BAUD:115200 /DRIVES:4
```

| Switch | Default | Description |
| :--- | :--- | :--- |
| `/COM1` … `/COM4` | `COM1` | Serial port |
| `/BAUD:<rate>` | `115200` | Maximum speed |
| `/DRIVES:<n>` | `4` | How many drive letters to reserve (1–8) |

**How it differs from the modern tools:**
- It's a driver, not a program: the drives become real DOS drive letters, so `DIR`, `COPY`, `CHKDSK` and starting programs all work as usual.
- **The server doesn't need to be running at boot.** If no server answers at boot, `OPENLNK.SYS` shows `[standby]`, reserves the drive letters anyway, and connects the first time you access one of them.
- It doesn't send keepalives in the background. If the connection drops after a long pause, the next drive access reconnects automatically (if you see "Not ready", press `R` for Retry).
- It uses about 13.7 KiB of conventional memory.

### `OPENSVR.EXE` – share DOS drives

Replaces `INTERSVR.EXE`:

```bat
OPENSVR /COM1
OPENSVR A: C: D: /COM2 /RO
```

| Switch | Default | Description |
| :--- | :--- | :--- |
| `A:` `C:` … | all local drives | Drives to share (hard disks, floppies, RAM drives). Without any, it shares all local drives like `INTERSVR`, leaving out network, CD-ROM and `SUBST` drives |
| `/COM1` … `/COM4` | `COM1` | Serial port |
| `/BAUD:<rate>` | `115200` | Maximum speed |
| `/RO` | off | Write-protect |

Press `ESC` or `Q` to quit.

**How it differs from the modern `opensvr`:** it shares real DOS drives (FAT12/FAT16, including floppies and RAM drives) instead of folders or images. It has no printer redirection and no `/RCOPY`. It needs about 31 KiB of memory, 4–5× less than `INTERSVR.EXE`.

### `OPENLNK.EXE` – quick client for the DOS prompt

Has no counterpart in MS-DOS. Useful when you want to fetch a file without editing `CONFIG.SYS` and rebooting:

```bat
OPENLNK /COM1                           (show remote drives)
OPENLNK /COM1 /DIR                      (list the root folder)
OPENLNK /COM1 /DIR D:                   (list remote drive D:)
OPENLNK /COM1 /GET TOOLS.ZIP            (download a file)
OPENLNK /COM1 /GET TOOLS.ZIP C:\T.ZIP   (download under a different name)
```

**How it differs from the modern `openlnk`:** it's deliberately minimal, only listing and downloading files in the **root folder** (8.3 filenames). It has no upload, no subfolders and no shell. For full access, use `OPENLNK.SYS`.

### `FXB.COM` – bootstrap helper

`FXB.COM` isn't something you start yourself. `opensvr --rcopy` uses it to copy files onto a bare DOS PC (see [above](#copy-openlnk-onto-a-bare-dos-pc---rcopy)).

---

## ESP32

OpenLNK also runs on ESP32 microcontrollers (ESP32, -S2, -S3, -C3, -C6) with a MAX3232 level shifter:

- **As a server:** serves an SD card or `.img`/`.vhd` files to a DOS PC.
- **As a client:** mounts the drives of a DOS PC under `/dos`, so you can use them with `fopen`/`fread`.

Wiring, setup and examples: [esp32/README.md](esp32/README.md).

---

## Development

- **Protocol specification:** [docs/protocol.md](docs/protocol.md) and [specs/interlnk_wire.ksy](specs/interlnk_wire.ksy) (Kaitai Struct)
- **Compatibility and test evidence:** [COMPATIBILITY.md](COMPATIBILITY.md)
- **DOS memory benchmark:** [docs/dos_ram_benchmark.md](docs/dos_ram_benchmark.md)
- **Tests:** `ctest --test-dir cleanroom/build` or `make -C cleanroom test`. The Python harness lives in `tests/` and the 86Box/serial-sniffer tools in `tools/`.
- **Progress display in tests:** set `OPENLNK_PROGRESS=always` to draw the progress line on stderr even when it is not a terminal (`-q` still turns it off). Not part of the normal user interface.

### Clean-room process

OpenLNK is a clean-room reimplementation. The analysis of the original programs (`analysis/`) and the implementation (`cleanroom/`, `esp32/`) are kept strictly separate. The implementation is based only on the published specification in `specs/`, `docs/protocol.md` and `tests/fixtures/`. Before contributing, install the pre-commit hook:

```bash
./tools/ci/install_hooks.sh
```

Details: [docs/LEGAL_COMPLIANCE.md](docs/LEGAL_COMPLIANCE.md).

## License

[MIT](LICENSE)
