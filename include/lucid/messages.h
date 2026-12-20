// What the channels carry (little-endian throughout). A message is the pieces of a channel up to one with LUCID_END.
//
// - control: a type byte, then the type's fields
// - log: text from the console
// - console: lines both ways, the program's own protocol
// - file: dcload's syscalls, as requests from the console and replies from the PC
// - upload: a program, as records written where they say, then run
// - shot: a header, then the pixels
// - profile: where a profiled program was at each sample: u32 program counters, as many as a message holds
// - memory: from the PC, a write (u32 address, then the bytes); from the console, how a read or a write went (u32 address, i32 0 or
//   refused: not memory to be read or written there, or nothing to do it; then a read's bytes). Main RAM (written past the stub's
//   64 KB) and video memory's 32-bit area
// - socket: a program's ports, which the PC's clients connect to (the daemon listens on the same numbers), and their bytes as they are
// - GDB: the remote protocol's bytes as they are, both ways (KallistiOS's stub frames and acknowledges its own packets). From the PC while
//   a program runs, a packet or 0x03 stops it; an empty message says the debugger went away (a wait for its bytes ends with none, or the
//   stub would wait for ever after a detach)
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// control
enum {
	LUCID_CONTROL_INFO = 1,    // console -> PC: text, "key=value" lines (what runs, its memory, ...)
	LUCID_CONTROL_REBOOT = 2,  // PC -> console: reboot (the BIOS boots the disc again: its loader)
	LUCID_CONTROL_EXIT = 3,    // PC -> program: return to the stub, when it next can
	LUCID_CONTROL_SHOT = 4,    // PC -> program: a screenshot (u8 format wanted: 0 as displayed; u8 1 << method each the PC unpacks)
	LUCID_CONTROL_PING = 5,    // either way: u32 cookie; answered with PONG and the same cookie
	LUCID_CONTROL_PONG = 6,
	LUCID_CONTROL_RESULT = 7,  // console -> PC: i32 code (0 good), then text: how an upload or a request ended
	LUCID_CONTROL_EXITED = 8,  // stub -> PC: i32 the program's exit code
	LUCID_CONTROL_RUNNING = 9, // stub -> PC: u32 entry: a program was started
	LUCID_CONTROL_PROFILE = 10, // PC -> program: u32 samples a second (0: stop; its last samples, then PROFILED)
	LUCID_CONTROL_PROFILED = 11, // program -> PC: u32 samples taken, u32 lost (no room for them before they were sent)
	LUCID_CONTROL_PEEK = 12,     // PC -> console: u32 address, u32 size: memory read (answered on the memory channel)
};

// file: a request is u32 id, u8 command (dcload's, below), then its arguments; a reply is u32 id, i32 result, then its data
enum {
	LUCID_DCLOAD_READ = 0,        // i32 handle, u32 size -> data (result bytes)
	LUCID_DCLOAD_WRITE = 1,       // i32 handle, data -> result
	LUCID_DCLOAD_OPEN = 2,        // i32 flags (newlib's), i32 mode, path -> handle or -1
	LUCID_DCLOAD_CLOSE = 3,       // i32 handle
	LUCID_DCLOAD_CREAT = 4,       // i32 mode, path
	LUCID_DCLOAD_LINK = 5,        // path, 0, path
	LUCID_DCLOAD_UNLINK = 6,      // path
	LUCID_DCLOAD_CHDIR = 7,       // path
	LUCID_DCLOAD_CHMOD = 8,       // i32 mode, path
	LUCID_DCLOAD_LSEEK = 9,       // i32 handle, i32 offset, i32 whence -> offset
	LUCID_DCLOAD_FSTAT = 10,      // i32 handle -> a lucid_stat
	LUCID_DCLOAD_TIME = 11,       // -> seconds since 1970
	LUCID_DCLOAD_STAT = 12,       // path -> a lucid_stat
	LUCID_DCLOAD_UTIME = 13,      // i32 has times, i32 access, i32 modified, path
	LUCID_DCLOAD_ASSIGNWRKMEM = 14,
	LUCID_DCLOAD_EXIT = 15,
	LUCID_DCLOAD_OPENDIR = 16,    // path -> handle, 0 for none
	LUCID_DCLOAD_CLOSEDIR = 17,   // i32 handle
	LUCID_DCLOAD_READDIR = 18,    // i32 handle -> 1 and a name, 0 at the end
	LUCID_DCLOAD_GETHOSTINFO = 19,
	LUCID_DCLOAD_GDBPACKET = 20,
	LUCID_DCLOAD_REWINDDIR = 21,  // i32 handle
};
// newlib's open flags, as the console's programs give them
enum {
	LUCID_O_RDONLY = 0x0000,
	LUCID_O_WRONLY = 0x0001,
	LUCID_O_RDWR = 0x0002,
	LUCID_O_APPEND = 0x0008,
	LUCID_O_CREAT = 0x0200,
	LUCID_O_TRUNC = 0x0400,
	LUCID_O_EXCL = 0x0800,
};
// a stat as sent: 13 i32s (dev, ino, mode, nlink, uid, gid, rdev, size, atime, mtime, ctime, blksize, blocks)
#define LUCID_STAT_WORDS 13

// upload: a type byte, then its fields
enum {
	LUCID_UPLOAD_BEGIN = 1,  // u32 entry, u32 bytes, u32 crc32 (of all bytes written, in order), u32 flags (LUCID_UPLOAD_RUN), name
	LUCID_UPLOAD_DATA = 2,   // u32 address, bytes
	LUCID_UPLOAD_ZERO = 3,   // u32 address, u32 size
	LUCID_UPLOAD_END = 4,    // checked; RESULT says how it went, and it runs if BEGIN said so
	LUCID_UPLOAD_PACKED = 5, // u8 method (LUCID_PACK_), u32 address, u32 bytes, u32 packed bytes: a run packed, its packed bytes the MOREs
	LUCID_UPLOAD_MORE = 6,   // packed bytes, in order
};
enum { LUCID_UPLOAD_RUN = 1 };

// socket: u8 kind, u16 connection (the PC's number for it; 0 for LISTEN), then the kind's
enum {
	LUCID_SOCKET_LISTEN = 1, // program -> PC: u16 port: listen there for it (for as long as it runs)
	LUCID_SOCKET_OPEN = 2,   // PC -> program: u16 port: a client connected (answered with CREDIT, or CLOSE: no room for it)
	LUCID_SOCKET_DATA = 3,   // either way: bytes (from the PC: no more than CREDIT has allowed)
	LUCID_SOCKET_CLOSE = 4,  // either way: the connection is over (what was sent before it still counts)
	LUCID_SOCKET_CREDIT = 5, // program -> PC: u32 bytes more it may be sent
};

// how a run of bytes may be packed; an end's HELLO says what it unpacks, 1 << method each in its capabilities
enum {
	LUCID_PACK_LZ4 = 1,  // (LZ4's block format: the run one block)
	LUCID_PACK_LZMA = 2, // (LZMA1: its properties' byte ((pb * 5 + lp) * 9 + lc), u32 dictionary size, then the range coder's; no end marker)
};

// shot: u16 width, u16 height, u16 stride (bytes a row), u8 format, u8 packing (0: the rows as they are; LUCID_PACK_LZ4: the rows in
// blocks, each u32 bytes, u32 packed bytes (0: as they are), then those), then the rows
enum { LUCID_SHOT_RGB565 = 1, LUCID_SHOT_RGB555 = 2, LUCID_SHOT_RGB888 = 3, LUCID_SHOT_XRGB8888 = 4 };

#ifdef __cplusplus
}
#endif
