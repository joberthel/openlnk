# `opensvr` and `openlnk` reference

The [README](../README.md) covers installation and everyday use. This page lists every option and the exact behavior of both desktop tools.

## `opensvr`

### Options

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

Advanced options, for developers and testing:

| Option | Description |
| :--- | :--- |
| `--pipe <prefix>` | Use named pipes `<prefix>.in` / `<prefix>.out` instead of a serial port, e.g. for 86Box (Linux and macOS) |
| `--burst` | Accept data without byte-by-byte echo (faster on good links) |
| `--pace-us <us>` | Wait this many microseconds after each byte sent, in pipe mode (default `0`) |
| `--self-test` | Run the built-in self-test and exit |

### Output while it runs

`opensvr` first lists what it shares, then prints one line per DOS PC connection with the local time (it does not log individual requests):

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

### Stopping

Press Ctrl-C (also Ctrl-Break or closing the window on Windows; `SIGTERM` and `SIGHUP` on Linux and macOS; when started with `nohup`, `SIGHUP` stays ignored). `opensvr` drops the request it is working on, saves everything the DOS PC changed in `--dir` folders to the host folder, closes the printer files and the serial port, and prints one line, for example `Stopped after 1 h 12 min - 3 sessions, 2.1 MB read, 340 KB written`. Everything the DOS PC has finished writing is saved on a normal stop. A second Ctrl-C during that last step quits immediately (unsaved changes may then be lost). Exit status is `0` after a stop you asked for, and `3` if the serial port disappeared (for example the USB adapter was unplugged; no "Stopped" line is printed then, only the error). Pressing Ctrl-C during `--rcopy` aborts the copy with an error message and exit status `1`; the DOS PC may then need a reset.

### Limits of `--dir` shares

The folder becomes a virtual FAT16 drive of up to about 500 MiB. Files beyond that are not visible to DOS, and the FAT16 root directory holds 511 entries (subfolders can have any number). `opensvr` prints a warning when something is left out. File names are mapped to 8.3 names (long names get unique `NAME~1.EXT`-style names). DOS-created names with characters above 0x7F are assumed to be CP437 and stored as UTF-8 on the host (skipped on Windows hosts); names with special characters (`: * ? " < > |`, control characters, leading `.`) or reserved device names (`CON`, `NUL`, `COM1`, ...) are not synced.

### `--rcopy`

Needs a full 7-wire null-modem cable (`RTS`/`CTS` and `DTR`/`DSR`/`DCD` connected), like `INTERSVR /RCOPY`. `CTTY COM1` on the DOS PC waits for the handshake lines, so with a 3-wire cable it hangs. See [README](../README.md#connecting-the-cable).

The `,P` in `MODE COM1:2400,N,8,1,P` matters: without it, DOS inserts junk bytes into the upload whenever the line is idle for a moment. `opensvr` types the receiver at 2400 bps; the receiver then fetches the files at 38400 bps. On slow PCs (8088/V30) `opensvr` automatically switches to a slower, byte-by-byte confirmed transfer. Ctrl-C aborts the copy (exit status `1`); the DOS PC may then need a reset.

The release binaries have `FXB.COM` built in. If you built `opensvr` yourself, embed it at build time with `-DOPENLNK_FXB_COM=path/to/FXB.COM` (otherwise `--rcopy` exits with an error).

## `openlnk`

### Options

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

Advanced options, for developers and testing:

| Option | Description |
| :--- | :--- |
| `--pipe <prefix>` | Use named pipes `<prefix>.in` / `<prefix>.out` instead of a serial port, e.g. for 86Box (Linux and macOS) |
| `--peer-pipe <prefix>` | Like `--pipe`, but connect to an `opensvr --pipe <prefix>` running on the same computer |
| `--burst` | Don't ask for byte-by-byte echo when receiving (default; use `--force-echo` to require echo) |
| `--pace-us <us>` | Wait this many microseconds after each byte sent, in pipe modes (default `0`) |
| `--retries <n>` | Connection attempts before giving up (default `25`) |
| `--self-test` | Run the built-in self-test and exit |

Remote paths can include the drive letter and subfolders, e.g. `openlnk --port COM3 get D:/GAMES/README.TXT` (`/` and `\` both work). A drive in the path overrides `--unit`.

Help is built in: `openlnk --help` lists all commands and options, and `openlnk <command> --help` (or `openlnk help <command>`) shows usage, a description and examples for one command without connecting. Inside the `shell`, `help` lists the commands and `help <command>` shows the same text. Running `openlnk` without arguments prints a short usage and exits with `2`. The version is shown with `--version`; the Git revision in brackets (with `-dirty` for uncommitted changes) is left out when the program was built outside a Git checkout.

### `ls` and `info`

`ls` (or `dir`) prints one line per entry: name, size and the date and time stored on the DOS PC. Folders come first, then files, each sorted by name; `.` and `..` are not shown (also in the shell). Sizes are in KB/MB; `-l` (or `--bytes`) gives exact bytes, `-v` adds a column with `R` (read-only), `H` (hidden) and `S` (system) for files that have those flags. The first line is the folder and the volume label; the last line is the total.

`info -v` adds a "Details" block (sector and cluster sizes, FAT layout, media ID, serial number, protocol version). Free space is shown by `info` only. It needs the whole allocation table of each drive (12 KB or less for a floppy, up to 128 KB for a large drive), which takes 1 to 12 seconds at 115200 baud, and `ls` never reads it. `info` reads it only when that takes about 2 seconds or less; otherwise the drive line has no free value and a hint on stderr says so. `info --free` always reads it. A drive that cannot be read is shown as `unreadable (...)` and does not stop `info`.

### Progress line

Long transfers (`get`, `put`, `dump`, and `opensvr --rcopy`) show a progress line on the terminal: a bar, percentage, size, speed and time left. It appears only when the messages go to a terminal and `-q` is not used, so scripts and pipes see no extra output. `cat` and `get <file> -` show it only when their data is redirected, not when it goes to the same screen.

### `get` and `put`

- `get` without a local name saves the file in the current folder under its name on the DOS PC. `<local>` may also be given as `-o <local>`.
- `put` without a remote name uses the local file name in capital letters (`notes.txt` becomes `NOTES.TXT`) and puts it in the root folder of the drive (in the `shell`: the current folder). If the name does not fit DOS 8.3 (too long, more than one dot, spaces or other special characters), `put` stops with exit status `2` and asks for an explicit remote name; it never invents `~1` names.
- A folder given as the target (an existing folder, or a name ending in `/` or `\`) receives the file under its own name.
- Existing files are never overwritten unless you add `-f`/`--force`; otherwise the command fails with exit status `1` and the hint `use -f to overwrite`, before anything is transferred.
- A name that starts with `-` needs `--` in front of it, e.g. `openlnk --port /dev/ttyUSB0 get -- -NOTES.TXT`.
- A download is written to a temporary file next to the target and renamed when it is complete, so an interrupted or failed `get` leaves neither a partial file nor damages an existing one (also with `-f`). Because of this, a symbolic link at the destination is replaced by the downloaded file, not written through.
- To print a file on the screen or pipe it, use `cat <file>` (or `get <file> -`).
- Downloaded files get the date and time they have on the DOS PC.
- Without `-r`, `get` and `put` refuse a folder (exit status `2`, hint `use -r to download a folder` / `use -r to upload a folder`). Press Ctrl-C to stop a transfer: the partial download is removed and the command exits with status `1`.

### `get -r` and `put -r`

Both give one progress bar for the whole folder (the label shows the current file and `(n/N)`), and a result line such as `Downloaded GAMES (12 files, 3 folders, 1.2 MB in 14 s, 85 KB/s) to ./GAMES`. `-v` also prints a line per file, `-q` prints nothing. The rules are those of `cp -r`:

- The target is `<local>/<FOLDER>` if `<local>` is an existing folder (or ends in `/`), otherwise `<local>` itself is the new folder; without `<local>` it is `./<FOLDER>` (`put`: `<FOLDER>` in capital letters in the root folder of the drive, in the `shell` the current folder). The parent folder must exist. Existing folders are merged into. `get -r` of a file is a plain `get`; `get -r` of a whole drive (`get -r D:/ target`) needs the target folder.
- Everything is checked before the first byte is transferred. Existing files stop the command with exit status `1` and a list of up to 5 of them, unless you add `-f`; a file where a folder is needed (or the other way round) always stops it.
- `put -r` never shortens names: every file and folder name must be a valid DOS 8.3 name (capital letters are added automatically) and no two names in one folder may become the same (`a.txt` and `A.TXT`), and a whole DOS path may have 64 characters at most. Otherwise the command stops with exit status `2` and lists up to 10 offending paths; nothing has been uploaded. Rename them and try again.
- `put -r` skips symbolic links and special files with a warning, and does not follow links to folders.
- `get -r` checks the names on the DOS PC while it reads the folder, before anything is downloaded. Characters above 127 are read as code page 437 and written as UTF-8 (not on Windows, where such names are refused). Names that cannot be used as file names here (`/ \ : * ? " < > |`, control characters, an empty name or one that starts with a dot, the Windows device names `CON`, `NUL`, `COM1` and so on) and names that would become equal on this computer stop the command with exit status `2` and a list of the offending paths.
- Ctrl-C stops a running transfer. In the `shell` it ends only that command (the file being downloaded is removed) and you stay at the prompt; Ctrl-C at an idle prompt only reminds you to type `quit`.
- The transfer stops at the first error (or Ctrl-C), names the file and says how many files were done (`stopped at SUB/A.TXT: 3 of 12 files uploaded`); the exit status is that of the error (for example `3` when the connection is lost). When the drive is full or the root folder has no free entry, some files may already be on the DOS PC. A download never leaves a partial file behind.

## Both tools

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

### Testing

Set `OPENLNK_PROGRESS=always` to draw the progress line on stderr even when it is not a terminal (`-q` still turns it off).
