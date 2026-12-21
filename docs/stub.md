# `src/loader`, `src/stub`

The console's side when no program runs: what boots from the disc, and what waits for the PC.

## `src/loader`

The disc's program (`1ST_READ.BIN`), which the BIOS runs at 0x8c010000. It copies the stub it carries to 0x8c004000, where dcload lives,
and starts it there. The disc needs nothing else; files put on it are a program's `/cd`.

The baud is built into the stub (`-DLUCID_BAUD=`, 781,250 by default), so a disc only talks at one speed. The SH4 can also do 1,562,500
exactly, but the FT232R in most coder cables can't. So is a fixed network address, if one is given (`-DLUCID_IP=a.b.c.d`); without one,
the stub asks DHCP.

## `src/stub`

The stub runs with no OS and interrupts masked, polling the serial port and, if there is one, a Broadband Adapter. It:
* waits for the PC on both, and takes programs from it: records written where they say, checked against a CRC, then run. Records may be compressed
  with LZ4 or LZMA, and are unpacked as they arrive.
* answers a running program's dcload calls over the link. KallistiOS finds dcload's magic at 0x8c004004 and uses it as it would
  dcload-serial: console output goes to the PC's log, `/pc` to `--root`, and GDB's packets to port 7772.
* takes over again when the program exits (dcload's `EXIT` call), tells the PC the exit code, and waits for the next.
* reads and writes memory for the PC while no program runs.

The stub only reads the serial port and the network when it's in charge, or while a program is inside one of its calls. So a program that
doesn't use `liblucid` can't be interrupted: `lucid push` or `lucid exit` while it runs reboots the console instead (once the program next
makes a call), and `lucid read` and `write` are refused.

### The network

With a Broadband Adapter (HIT-0400), the stub also speaks UDP, without interrupts or DMA:
* Its address comes from DHCP, renewed at half the lease. If no DHCP server answers within 10 s, it takes a link-local one (169.254.x.y) in
  the meantime, for a PC on the other end of a cable. A disc built with `-DLUCID_IP` uses that address instead.
* Until a PC answers, its HELLOs are broadcast to UDP port 7779, at most once a second. `lucid serve udp` hears them and answers, and from
  then on the stub sends to wherever that answer came from. So neither end needs the other's address.
* Frames go out on both serial and the network until a PC answers on one. Then they go only there, until a PC says HELLO on the other.
* It answers ARP for its own address, and nothing else: no ping, no TCP.
* A program linked with `liblucid` carries the stub's driver on while it runs (the same ring, address and PC: the header points to its
  state), and hands it back as it was.
* A program that starts KallistiOS's own networking (`INIT_NET`) resets the adapter, and the stub starts it again when the program exits.
  With `liblucid` and `LUCID_KOS_NET`, lucid carries on through KallistiOS's driver meanwhile. Without them, the program's dcload calls
  are answered at once (its output dropped, the rest failed), as nothing reaches the PC until it ends. Ordinary programs leave the adapter
  alone.

### The screen

The stub draws a few lines in the BIOS's font on whatever is displayed: the baud, the network address (or that it's asking for one, or that
there's no adapter), whether the PC is there and by which, then the last program (being received and how far along, loaded, running,
exited and its code, or why it failed).

### Memory

* 0x8c004000 to 0x8c00f000: the stub (about 3 KB of it free)
* 0x8c00f000 to 0x8c010000: its stack
* from 0x8c010000: the program, whose uploaded image has to end below 0x8cffe000
* 0x8cffe000 to 0x8d000000: the unpacker's state while an upload comes in, and the program's (its stack) once it runs

### Differences from dcload

* `ASSIGNWRKMEM` is accepted, as dcload-serial does, and the memory left unused. Refusing it has KallistiOS free that memory twice
  (`fs_dcload.c` frees it without clearing its pointer, then frees it again at exit).
* `GETHOSTINFO` returns -1, and `ASSIGNWRKMEM` 0, even on the network: KallistiOS takes the stub for dcload-serial, and doesn't try to
  speak dcload-ip's own protocol.
* "LUCD" at 0x8c00400c marks lucid's stub, so `liblucid` only takes over from it. At 0x8c004010 is how the PC is reached (1 serial,
  2 network), and at 0x8c004014 the network driver's state, if there's an adapter.

### The rest

* The caches are on while the stub runs (the BIOS hands over with them off), and written back before a program starts.
* Its clock is TMU2, which KallistiOS also uses: the stub only reads it while a program runs.

## Files

* `src/loader/loader.S`: copies the stub into place and starts it.
* `src/stub/start.S`: the entry point, dcload's header, the cache purge, and the call into the BIOS's font.
* `src/stub/stub.c`: the loop, uploads, dcload's calls, memory, and the screen's text.
* `src/stub/screen.c`: lines in the BIOS's font, drawn into the current framebuffer.
* `src/console/net.c`: the Broadband Adapter, Ethernet, ARP, IPv4, UDP and DHCP; built into both the stub and `liblucid`.
  `src/console/net_kos.c`, in `liblucid` only, carries lucid's frames on KallistiOS's networking.
* `src/stub/stub.ld`, `src/loader/loader.ld`: where each goes in memory.
