# lucid

Drives a running Dreamcast from a PC: push a program and run it, read its log, send it commands, give it the PC's files, take screenshots,
debug it with GDB, reboot it, all without swapping a disc. Over a coder cable for now; the transport is its own layer, so a Broadband
Adapter can be another.

## Parts

- **`lucid`** (`src/host/`, C++17, Linux and Windows): the daemon and its commands. It holds the serial port (or a pty, or a TCP
  connection), serves a directory as the console's `/pc`, and offers TCP ports for control, the program's console and GDB.
- **The loader and stub** (`src/loader/`, `src/stub/`, no OS): the disc's boot program puts the stub where dcload lives (0x8c004000) and
  speaks dcload's interface, so any KallistiOS program gets its console output, `/pc` and GDB through it. Boot the disc once; every program
  after comes over the cable, and returns to the stub when it exits. The stub's screen says whether the PC is there and what came of the
  last program.
- **`liblucid`** (`include/lucid/lucid.h`, `src/console/`): optional, for a program that wants the link while it runs without blocking:
  the port on interrupts, a link thread, console lines, screenshots, and the PC's requests to stop or reboot.
- **The link** (`include/lucid/core.h`, `src/core/`): what both ends share. CRC-checked frames, delivered once and in order on numbered
  channels, with sessions that restart when either end does. Freestanding C: no allocation, no OS. The channels' formats are in
  `include/lucid/messages.h`.

## Build

    git submodule update --init                                 # deps/lz4, deps/xz: uploads packed (without them, they go as they are)
    cmake -S . -B build && cmake --build build                  # the PC's: lucid and the tests

    source $KOS_BASE/environ.sh                                 # the console's: the loader, liblucid and the test programs
    cmake -S . -B build_dc -DCMAKE_TOOLCHAIN_FILE=$KOS_CMAKE_TOOLCHAIN -DLUCID_BAUD=781250 && cmake --build build_dc
    $KOS_BASE/utils/gd-rom/bin/gd-rom --elf build_dc/lucid-loader.elf --output lucid.cdi -g LUCID data/   # the disc (data/ is its /cd)

`cmake --install build_dc` puts liblucid in KallistiOS's addons. The test programs: `lucid-hello` (knows nothing of lucid),
`lucid-program` (uses liblucid), `lucid-gdb` (waits in GDB's stub), `lucid-maple` (what is on the controller ports, and what comes from it),
`lucid-socket` (an echo on port 9000).

## Use

    lucid serve /dev/ttyUSB0 --baud 781250 --root ~/dc/files    # COM5 on Windows; --listen 0.0.0.0 to be driven from another PC
    lucid push program.elf                                      # a running program is asked to exit first (or the console rebooted)
    lucid run program.elf --timeout 60                          # pushed, its log until it ends, its exit code as lucid's (for scripts)
    lucid log | console | shot screen.png | status | ping | reboot | exit
    lucid profile 10                                            # where a liblucid program spends its time, by function
    lucid read 0x8c010000 4096 > dump.bin                       # memory (main RAM, video memory), the stub's or a liblucid program's
    lucid write 0x8c100000 < data.bin
    sh-elf-gdb program.elf -ex "target remote 127.0.0.1:7772"

When a pushed program crashes, the daemon names the addresses in KallistiOS's report of it (its PC, PR and stack trace) from the
program's symbols, in `lucid:` lines after them. The commands reach the daemon at `--at host:port` (or `LUCID_AT`; 127.0.0.1:7770 by
default). The console's lines are the control port +1.
On Linux the daemon sets an FTDI cable's latency timer to 1 ms (root may be needed); on Windows set it in the port's advanced settings.

## In a program

A program's ports: `lucid_listen( 9000 )`, and `lucid serve` listens on 9000 (on its `--listen` address) for as long as the program
runs; each client is a connection in the program (`lucid_socket_next`, `_read`, `_write`, `_close`), its bytes as they are both ways.

```c
#include <lucid/lucid.h>

lucid_init( "my program" );          // early in main; -1 if not started by lucid's stub
lucid_on_exit( stopTheMainLoop );    // (else the PC's push ends the program for it)
for ( ;; ) {
	lucid_poll();
	char line[256];
	if ( lucid_console_read( line, sizeof( line ) ) ) lucid_console_write( "ok\n", 3 );
	...
}
```

## Flycast

`flycast -config config:Debug.SerialConsoleEnabled=yes,config:Debug.SerialPTY=yes lucid.cdi` puts the serial port on a pty (its log says
which); give that to `lucid serve`. Screenshots of what the PVR draws also need `config:rend.EmulateFramebuffer=yes`.

## Tests

- `test_core`: the link over simulated pipes that drop, corrupt, duplicate, delay and split, both ways on several channels, with a receiver
  that sometimes refuses, an end that restarts mid-stream, and a handshake that arrives twice.
- `test_host`: the daemon against a fake console over a pty pair: dcload's file calls (and paths that try to leave the root), output,
  pushes to the stub and through a running program, a screenshot, console lines and GDB bytes.
