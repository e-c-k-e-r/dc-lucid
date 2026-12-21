# `lucid`

`lucid` (`src/host/`) is the PC's side, for Linux and Windows. `lucid serve` is the daemon that holds the connection to the console; the
other commands talk to a daemon over TCP.

## `lucid serve`

`lucid serve <transport> [options]` opens the transport and runs until it's stopped. The transport is one of:
* a serial device: `/dev/ttyUSB0`, or `COM6` on Windows
* a pty, such as Flycast's serial port
* `udp`, for a console with a Broadband Adapter: lucid listens on UDP port 7779 and takes the console to be wherever its frames come from
  (it broadcasts until the PC answers). Until it has heard from one, it broadcasts too, at most once a second
* `udp:HOST`, the console at that address, for when broadcasts don't reach it
* `tcp:host:port`, a byte stream over TCP

Its options:
* `--baud N`: the serial port's speed, 781,250 by default. It has to match the disc's (see [the stub](stub.md)).
* `--root DIR`: the directory the console sees as `/pc`, the current one by default. Paths can't leave it.
* `--listen HOST`: the address its TCP ports are on, 127.0.0.1 by default. `0.0.0.0` lets other PCs use them, with no authentication.
* `--ports CONTROL,CONSOLE,GDB`: its TCP ports, 7770, 7771 and 7772 by default.
* `--log FILE`: the program's log, written to a file too.
* `--quiet`: the log isn't printed to stdout.

On Linux, `lucid serve` sets an FTDI cable's latency timer to 1 ms, which may need root. On Windows, set it in the COM port's advanced
properties. Left at its default of 16 ms, the link is much slower.

Over the network, Windows asks whether to let `lucid` through its firewall the first time: it needs UDP port 7779 open to the console.

The console can come and go while it runs: a reboot, a program starting its own link, the cable being pulled. The commands don't need to
know about it.

## Commands

The commands reach the daemon at 127.0.0.1:7770, or wherever `--at HOST:PORT` (anywhere on the line) or `LUCID_AT` says.

* `push PROGRAM.elf` uploads a program and runs it. A `liblucid` program that's running is asked to exit first. Any other program is
  rebooted out of, since nothing can interrupt it. When built with `deps/lz4` and `deps/xz`, the upload is compressed, each part with
  whichever packs it smaller. Over the network only LZ4 is used: the console unpacks LZMA slower than the network brings it.
* `run PROGRAM.elf [--timeout S]` pushes the program, prints its log until it ends, and exits with its exit code. It's meant for scripts and
  tests: 124 means it timed out, and 125 that lucid couldn't tell how it ended (the console rebooted, say).
* `log` prints the program's log: the last 16 KB, then as it comes.
* `console` exchanges lines with a `liblucid` program (`lucid_console_read` and `_write`). What's typed is also the program's stdin while
  it waits on it.
* `shot OUT.png` saves a screenshot of a `liblucid` program.
* `profile S [RATE]` samples a `liblucid` program RATE times a second (1,000 by default) for S seconds, and prints the functions it was in
  most, named from the pushed ELF.
* `read ADDRESS SIZE` writes memory to stdout: main RAM, or video memory's 32-bit area (0xa5000000).
* `write ADDRESS` writes stdin to memory: main RAM past the stub (0x8c010000), or video memory.
* `status` says whether the console is there and who answers (the stub, or a program and its name), the link's window, payload size and
  error counts, and the program's ports.
* `ping` prints the round trip, in milliseconds.
* `exit` asks the program to go back to the stub.
* `reboot` reboots the console, which boots lucid's disc again.

`read` and `write` work with the stub or a `liblucid` program, but not while a program without `liblucid` runs: use GDB for that.

GDB connects to port 7772 directly: `sh-elf-gdb program.elf -ex "target remote 127.0.0.1:7772"`.

## Crash names

When a pushed program crashes, KallistiOS prints its registers and a stack trace in the log. `lucid serve` adds `lucid:` lines naming the
addresses, from the pushed ELF's symbols (C++ names demangled):

```
Unhandled exception: PC 8c010104, code 1, evt 0160
lucid: PC 8c010104 step(int)+0x4
 SR 40000000 PR 8c010010
lucid: PR 8c010010 main+0x10
-------- Stack Trace (innermost first) ---------
   8c010008
   8c0200f0
-------------- End Stack Trace -----------------
lucid: the stack trace, named:
lucid:    8c010008 main+0x8
lucid:    8c0200f0 ?
```

Only the program `lucid serve` itself pushed is known. A program pushed by another daemon, or stripped, gets no names.

## The control port

The commands are lines of text to port 7770. The answer is a line starting with `ok` or `error`. A command that sends data (`push`, `run`,
`write`) gives its size at the end of the line and the bytes after it, and an answer with data (`ok <size>`) is followed by that many bytes.
`log` and `run` keep sending after their answer. `main.cpp` is the reference client.

## Files

* `main.cpp`: the command line. Every command but `serve` is a client of the control port.
* `daemon.cpp`: the daemon itself: the transport, the link, the TCP ports, and what's being waited on (a push, a shot, a profile).
* `files.cpp`: dcload's file calls, answered under `--root`.
* `program.cpp`: an ELF read into the records to upload, and its function symbols.
* `pack.cpp`: compression for uploads: LZ4 from `deps/lz4`, LZMA from `deps/xz`.
* `serial.cpp`, `platform.cpp`: serial ports, ptys, sockets and clocks, on Linux and Windows.
