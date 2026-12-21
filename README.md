# `lucid`

A link between a PC and a running Dreamcast, over serial via a coder cable (BBA soon™).

Boot lucid's disc once, and every program after it is pushed from the PC instead of burned to a disc. Any KallistiOS program works as-is,
since lucid speaks dcload's interface: its output, `/pc` files and GDB all go over the cable, and the console returns to lucid when the
program exits. Programs linked with `liblucid` can also be screenshotted, profiled, read from and written to while they run, and accept
connections from the PC.

## Build

For the PC (Linux or Windows):
* `git submodule update --init` (optional: `deps/lz4` and `deps/xz` let uploads be compressed)
* `cmake -S . -B build && cmake --build build`

For the Dreamcast, with KallistiOS's `environ.sh` sourced:
* `cmake -S . -B build_dc -DCMAKE_TOOLCHAIN_FILE=$KOS_CMAKE_TOOLCHAIN && cmake --build build_dc` (add `-DLUCID_IP=a.b.c.d` to give
  the console a fixed network address instead of asking DHCP for one)
* `$KOS_BASE/utils/gd-rom/bin/gd-rom --elf build_dc/lucid-loader.elf --output lucid.cdi -g LUCID ./path/to/your/files/` makes the disc
* `cmake --install build_dc` installs `liblucid` into KallistiOS's addons

## Run

Boot the disc, then start lucid on the cable's serial port (`COM6` or such on Windows), or on the network for a Broadband Adapter:
* `lucid serve /dev/ttyUSB0 --root ./path/to/your/files/`
* `lucid serve udp --root ./path/to/your/files/` (it finds the console by its broadcasts; `udp:192.168.1.50` names one)

Then, from another terminal:
* `lucid push program.elf` runs a program
* `lucid run program.elf --timeout 60` runs a program, prints its log until it ends, and exits with its exit code
* `lucid log` prints the program's log
* `sh-elf-gdb program.elf -ex "target remote 127.0.0.1:7772"` attaches GDB

Additionally:
* `--root` is the program's `/pc`
* a crash's addresses are named from the program's symbols in its log
* `lucid shot`, `profile` and `console` need a `liblucid` program; `read` and `write` work on one, or with none running
* `lucid serve --listen 0.0.0.0` lets another PC drive it with `--at host:7770`
* on Linux, lucid sets an FTDI cable's latency timer to 1 ms (which may need root); on Windows, set it in the port's advanced settings
* Flycast works too: run it with `-config config:Debug.SerialConsoleEnabled=yes,config:Debug.SerialPTY=yes` and serve the pty it names
  (screenshots also need `config:rend.EmulateFramebuffer=yes`), or with its BBA: `-config network:EmulateBBA=yes,network:DCNet=no`
  (DCNet is on by default, and would route the console's traffic through Flycast's own servers) and `lucid serve udp`

For help, run `lucid --help`.

## liblucid

```c
#include <lucid/lucid.h>

lucid_init( "my program" );          // -1 if not started by lucid
lucid_on_exit( stopTheMainLoop );    // the PC wants another program run (without one, lucid ends this one)
for ( ;; ) {
	lucid_poll();                    // once a frame
	...
}
```

[`docs/liblucid.md`](docs/liblucid.md) has the rest: console lines, sockets, screenshots, and what it takes.

## Samples and tests

* `build_dc` also builds the programs in `samples/`, to push and try: see [`docs/samples.md`](docs/samples.md)
* `ctest --test-dir build` runs the link's tests, and the daemon's against a fake console

## Documentation

[`docs/`](docs/README.md) covers how lucid is put together: the daemon, the stub, the link, and `liblucid`.
