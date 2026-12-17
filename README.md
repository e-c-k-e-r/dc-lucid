# lucid

Lucid dreaming, for a Dreamcast: a suite for driving a running console from a PC. Push a program and run it, read its log as it runs, send it
commands and get replies, give it the PC's files, take screenshots, debug it with GDB, reboot it, all without swapping a disc. Over the serial
port (a coder cable) for now; the transport is a layer of its own, so a Broadband Adapter can be another.

AGPL-3.0 (`LICENSE`).

What is here so far: the link (`include/lucid/core.h`, `src/core/`), the part both ends share. Frames over a byte stream (COBS, CRC32),
delivered once and in order (sequence numbers, cumulative acknowledgements, a window of resends), on numbered channels (control, log, console
lines, files, uploads, screenshots, GDB, a program's own), and a session that starts again when either end does. It is freestanding C11:
no allocation and no OS, fed bytes and the time by its caller, so the same code runs in the PC's tools, in a KallistiOS program, while GDB
has the console stopped with interrupts off, and in a loader with no OS at all.

## Build

The PC's (the tools and the tests):

    cmake -S . -B build && cmake --build build -j4 && ./build/test_core

The console's (KallistiOS's toolchain, its `environ.sh` sourced):

    cmake -S . -B build_dc -DCMAKE_TOOLCHAIN_FILE=$KOS_CMAKE_TOOLCHAIN && cmake --build build_dc -j4

The code style is in `.clang-format` (tabs, `f( x )`, attached braces).

## Tests

`tests/test_core.cpp`: COBS and CRC32 against known values, then two links over simulated pipes that drop, corrupt, duplicate, delay and split
what they carry, sending messages of up to 5 KB both ways on four channels with a receiver that sometimes refuses: everything arrives, once,
in order. An end that starts again mid-stream (its peer is told, and what follows arrives from the start), and a HELLO that arrives twice
(it does not start the session again).
