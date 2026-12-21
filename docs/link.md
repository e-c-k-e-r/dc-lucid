# `src/core`

The link (`include/lucid/core.h`, `src/core/link.c`, `src/core/framing.c`) is the protocol both ends speak, over any byte stream. It's
freestanding C, with no allocation and no OS: the caller feeds it bytes and the time, and it calls back with frames to send and payloads
received. The stub, `liblucid` and `lucid serve` all use the same code.

A transport only has to carry bytes both ways; everything above it stays the same. Over UDP (a Broadband Adapter), each datagram is one
frame as encoded, its delimiters too, between the PC's port 7779 and the console's 7780.

## Frames

Each frame is COBS-encoded between two zero bytes, so a lost or corrupted byte loses only its own frame. Inside:
* a 10-byte header: version, channel, kind (`DATA`, `ACK` or `HELLO`), flags (`END` on a message's last frame), a u16 sequence number, a
  u16 ack (the next sequence number expected), and the u16 payload size
* the payload, up to 1,024 bytes
* a CRC32 (zlib's) of the header and payload

All fields are little-endian.

## Delivery

`DATA` frames are numbered, and delivered once and in order. Each end has a window of frames it can send before they're acknowledged (8 on
the PC and in `liblucid`, 4 in the stub, which has little memory; the smaller of the two is used). Every frame carries an ack. What isn't acknowledged within the timeout (250 ms on the PC
and in `liblucid`, 300 ms in the stub) is sent again with everything after it, or sooner after two duplicate acks.

A receiver can refuse a payload when it has no room yet: it's not acknowledged, and comes again after the timeout.

## Sessions

Until it has a session, each end sends `HELLO`: its version, the largest payload and window it takes (the smaller of the two ends' is
used), its role (PC, stub or program), a session number that changes each time it starts, the compression it can unpack, and a name.

A `HELLO` with a new session number means the other end restarted. What was in flight either way is dropped, and both start from nothing.
That's how lucid handles a program taking over from the stub, the stub taking back over, a reboot, or `lucid serve` restarting.

## Channels

A message is one or more payloads on a channel, the last flagged `END`. `include/lucid/messages.h` has each channel's formats.

* 0, control: requests and replies (exit, reboot, ping, screenshot, profile, memory reads), and what the console says about itself
* 1, log: the program's output
* 2, console: lines both ways (`lucid console`)
* 3, file: dcload's calls, and the PC's replies
* 4, upload: a program, as records written where they say, then run
* 5, shot: a screenshot's header, then its rows
* 6, GDB: the remote protocol's bytes, both ways
* 7, profile: the program counters sampled
* 8, memory: writes from the PC, and how reads and writes went
* 9, socket: a program's ports, their connections and bytes, and the credit that paces the PC
* 16 and up: free for a program's own use

## Compression

`include/lucid/unpack.h` unpacks LZ4 blocks and raw LZMA1 as their bytes arrive, a bounded amount of work at a time, so the stub can keep
the serial port read while it unpacks. `include/lucid/pack.h` is a small LZ4 packer for the console's side, which `liblucid` uses for
screenshots. The PC uses liblz4 and liblzma (`deps/`) for uploads, and picks whichever packs each record smaller.

## Files

* `framing.c`: CRC32 and COBS.
* `link.c`: the link: windows, acks, resends and sessions.
* `unpack.c`: the LZ4 and LZMA unpackers.
* `pack.c`: the LZ4 packer.
