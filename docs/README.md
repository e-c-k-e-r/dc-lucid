# lucid's documentation

These pages cover how lucid is put together, and how to use it from a program. The [README](../README.md) covers building it and running it.

## How it fits together

* **The disc** boots lucid's loader, which puts lucid's stub in memory and starts it. The disc only has to be made once: every program
  after it comes over the cable.
* **The stub** waits for the PC, takes programs from it, and runs them. It sits where dcload does and answers dcload's calls, so any
  KallistiOS program it runs sends its output and `/pc` file access to the PC, and returns to the stub when it exits.
* **`lucid serve`**, on the PC, holds the connection to the console: the serial port, or UDP for a Broadband Adapter. It answers the
  console's file requests from its `--root`, keeps the program's log, and offers TCP ports for the `lucid` commands, the program's console
  and GDB.
* **`liblucid`** is optional, for programs that want more than dcload's calls give. It takes over the serial port (or the network adapter)
  while the program runs, without blocking it, and adds screenshots, profiling, memory access, console lines and sockets.
* **The link** is the protocol both ends speak: checked frames, delivered once and in order, on numbered channels.

A typical session:
1. The console boots the disc. The stub's screen says it's waiting for the PC.
2. `lucid serve` opens the serial port (or listens on the network), and the screen says the PC is there.
3. `lucid push program.elf` uploads the program. The stub checks it and runs it.
4. The program's output goes to `lucid log`, and its `/pc` is the PC's `--root`.
5. The program exits (or the PC asks it to). The console goes back to the stub, the PC gets the exit code, and the next push can follow.

## Pages

* [`liblucid`](liblucid.md): lucid from inside a program
* [`samples/*`](samples.md): programs to push, each showing a part of lucid
* [`lucid`](lucid.md): the PC's daemon and its commands
* [`src/loader`, `src/stub`](stub.md): the disc and the stub
* [`src/core`](link.md): the link, its channels and messages
