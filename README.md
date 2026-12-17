# lucid

Lucid dreaming, for a Dreamcast: a suite for driving a running console from a PC. Push a program and run it, read its log as it runs, send it
commands and get replies, give it the PC's files, take screenshots, debug it with GDB, reboot it, all without swapping a disc. Over the serial
port (a coder cable) for now; the transport is a layer of its own, so a Broadband Adapter can be another.

AGPL-3.0 (`LICENSE`).

## Parts

- The link (`include/lucid/core.h`, `src/core/`), the part both ends share: frames over a byte stream (COBS, CRC32), delivered once and in
  order (sequence numbers, cumulative acknowledgements, a window of resends), on numbered channels (control, log, console lines, files,
  uploads, screenshots, GDB, a program's own), and a session that starts again when either end does. Freestanding C11: no allocation and no
  OS, fed bytes and the time by its caller, so the same code runs in the PC's tools, in a KallistiOS program, while GDB has the console
  stopped with interrupts off, and in a loader with no OS at all. What the channels carry: `include/lucid/messages.h`.
- The PC's daemon and its commands (`src/host/`, C++17, Linux and Windows): it holds the transport (a serial port at any baud, a pty such as
  Flycast's serial port, or a TCP connection), answers the console's dcload syscalls from a directory (its `/pc`; a path never leaves it),
  and offers TCP ports: control (push, status, ping, reboot, exit, shot, log), the console's lines, and GDB's remote protocol.

- The stub (`src/stub/`, no OS, the serial port polled): resident at 0x8c004000 where dcload is, it takes programs from the PC (written where
  their ELF says, the caches purged before they run), runs them, and answers their dcload syscalls over the link while they run: their
  output on the log channel (not waited for), `/pc`'s files and directories, GDB's bytes. A program's EXIT syscall brings it back (its exit
  code is passed on), and the PC can reboot the console through it. About 7 KB of code and 17 KB of data, below its 4 KB stack.
- The loader (`src/loader/`): the disc's program. It puts the stub it carries in place and starts it, so a disc of the loader and any data
  (`/cd`) is booted once and every program after it comes over the cable.

- The library (`include/lucid/lucid.h`, `src/console/lucid.c`, `liblucid.a`): lucid in a KallistiOS program the stub runs. The serial port
  is the program's then (interrupts fill and empty rings, so nothing waits on its 16-byte FIFO), a thread owns the link, and dcload's
  transport is replaced, so KallistiOS's `/pc`, console output and GDB stub go over it without holding the program: output is queued, a
  file request waits on a semaphore while the link carries it. It adds the console's lines (`lucid_console_read` / `_write`), a
  screenshot of what is displayed (from the display's registers: its address, size, depth and fields), and the PC's requests: stop so
  another program can run (`lucid_on_exit`, called from `lucid_poll` in the program's thread), reboot. A program that never calls
  `lucid_init` still has all of the stub's.

```c
#include <lucid/lucid.h>

lucid_init( "my program" );          // early in main
lucid_on_exit( stopTheMainLoop );    // (else the PC's push ends it for it)
for ( ;; ) {
	lucid_poll();
	char line[256];
	if ( lucid_console_read( line, sizeof( line ) ) ) { /* a command */ }
	...
}
```

dcload's interface is kept: KallistiOS programs find `/pc`, their console output and GDB through it whether it is answered by lucid's loader
on the console or by a program's own lucid library.

## Use

    lucid serve /dev/ttyUSB0 --baud 781250 --root ~/dc/files     # (COM5 on Windows; tcp:host:port for a port served elsewhere)
    lucid push program.elf          # upload and run it (a running program is asked to go back to the loader first)
    lucid log                       # its log as it comes
    lucid console                   # its console's lines, both ways
    lucid shot screen.png
    lucid status | ping | reboot | exit
    sh-elf-gdb program.elf -ex "target remote 127.0.0.1:7772"

The commands ask a daemon through its control port (`--at host:port` or `LUCID_AT`, 127.0.0.1:7770 by default), so the daemon can run on
the PC the cable is plugged into and be driven from another (`lucid serve ... --listen 0.0.0.0`). A program pushed or a shot taken travels
over that connection, not as a path. An FTDI cable holds what it receives up to 16 ms by default: the daemon sets it to 1 ms on Linux (its
sysfs file; root may be needed); on Windows it is the port's advanced settings.

## Build

The PC's (the tools and the tests):

    cmake -S . -B build && cmake --build build -j4 && ./build/test_core

The console's (KallistiOS's toolchain, its `environ.sh` sourced):

    cmake -S . -B build_dc -DCMAKE_TOOLCHAIN_FILE=$KOS_CMAKE_TOOLCHAIN && cmake --build build_dc -j4

The code style is in `.clang-format` (tabs, `f( x )`, attached braces).

The console's side (the stub, the loader, `liblucid.a`, and three programs to try: `lucid-hello` knows nothing of lucid, `lucid-program`
uses the library, `lucid-gdb` waits for GDB; `cmake --install build_dc` puts the library and its header in KallistiOS's addons):

    cmake -S . -B build_dc -DCMAKE_TOOLCHAIN_FILE=$KOS_CMAKE_TOOLCHAIN -DLUCID_BAUD=781250 && cmake --build build_dc
    $KOS_BASE/utils/gd-rom/bin/gd-rom --elf build_dc/lucid-loader.elf --output lucid.cdi -g LUCID data/   # (the disc: the loader and /cd)

`lucid-gdb` stops in KallistiOS's GDB stub (`gdb_init`) until GDB attaches: `sh-elf-gdb build_dc/lucid-gdb.elf -ex "target remote :7772"`.

In Flycast, the serial port as a pty: `flycast -config config:Debug.SerialConsoleEnabled=yes,config:Debug.SerialPTY=yes lucid.cdi` says
where the pty is (`Pseudoterminal is at /dev/pts/N`), which is what `lucid serve` is given.

## Tests

- `tests/test_core.cpp`: COBS and CRC32 against known values, then two links over simulated pipes that drop, corrupt, duplicate, delay and
  split what they carry, sending messages of up to 5 KB both ways on four channels with a receiver that sometimes refuses: everything
  arrives, once, in order. An end that starts again mid-stream, and a HELLO that arrives twice.
- `tests/test_host.cpp`: the daemon against a fake console over a pty pair: dcload's file syscalls (and paths that try to leave the root),
  the program's output in the log, a push to the loader and one through a running program, a shot, console lines and GDB's bytes both ways.
