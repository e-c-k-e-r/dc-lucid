# `samples/*`

Programs to push, each showing a part of lucid. `build_dc` builds them as `build_dc/lucid-<name>.elf`: push one with `lucid push`, or use
`lucid run` to see its exit code too.

Some read `/pc/hello.txt`, so put one in `lucid serve`'s `--root`.

## `hello.c`

A KallistiOS program that doesn't know about lucid. It reads `/pc/hello.txt`, lists `/pc`, writes `/pc/out.txt`, stats a file, and exits
with 7. Everything goes through dcload's calls, which the stub answers, as dcload-serial would.

## `loop.c`

Another program without `liblucid`, which never ends. It reads a line typed into `lucid console` (its stdin, through dcload), then prints
a line every second. Pushing another program while it runs has the stub reboot the console, since nothing else can stop it.

## `gdb.c`

Waits in `gdb_init()` for GDB to attach through `lucid serve`'s port 7772, then runs a loop calling `step()`, a place for a breakpoint.
Built with `-O0 -g`.

## `program.c`

A `liblucid` program, covering most of it:
* `lucid_init`, `lucid_on_exit` and `lucid_poll`, exiting with 5 when the PC asks and 3 when typed `quit`
* console lines: each line typed into `lucid console` comes back as `echo: <line>`
* `/pc/hello.txt` read through `liblucid` instead of the stub
* coloured bands on the screen, for `lucid shot`
* typing `gdb` calls `gdb_init()`, though GDB can also attach without it

## `maple.c`

A `liblucid` program showing what's on the controller ports: each device's name and what it can do, a controller's buttons, sticks and
triggers, a keyboard's keys, a mouse's movement and buttons. They're drawn on the screen as they are, and logged as they change. It also
shows the maple bus's own counts (vblanks, transfers, the ports scanned), and devices that are plugged in late or unplugged.

## `net.c`

A `liblucid` program with networking of its own: `INIT_NET` and `LUCID_KOS_NET`, so lucid carries on through KallistiOS's driver when the
stub is on the network. It runs a UDP echo on port 9001 with KallistiOS's sockets, and broadcasts a datagram to port 9002 each second until
something reaches it (so a PC behind an address translation, as Flycast's network is, can answer).

## `socket.c`

A `liblucid` program with a port: an echo on 9000. Whatever a client sends comes back unchanged, and connections opening and closing are
logged. With it running, `nc 127.0.0.1 9000` on the PC talks to it.

It shows how to handle a write that doesn't all go at once: what's left is kept and written first, and the connection isn't read again until
it has gone. `liblucid` repeats `LUCID_SOCKET_READABLE` for unread bytes, so nothing is missed by waiting.
