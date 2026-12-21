# `liblucid`

`liblucid` (`include/lucid/lucid.h`, `src/console/lucid.c`) is for KallistiOS programs that want more from lucid while they run.

A program doesn't need it. The stub runs any KallistiOS program and gives it what dcload would: its output in the PC's log, `/pc`, and
GDB once it calls `gdb_init()`. But dcload's calls are synchronous: the stub only reads the serial port while the program is inside one of
them, so the program waits on each `printf`, and the PC can't interrupt it. Pushing another program while one of these runs reboots the
console.

With `liblucid`, the program drives the serial port itself, from interrupts and a thread of its own, or the stub's Broadband Adapter when
the PC is on the network (the stub's driver, carried on where the stub left it):
* output and `/pc` hold the program up less: output is queued, and a file call waits only for its own reply
* `lucid push` and `lucid exit` ask the program to exit, rather than rebooting the console
* `lucid shot`, `lucid profile`, `lucid read` and `lucid write` work while it runs
* GDB can attach at any point, not only at `gdb_init()`
* the program can exchange lines with `lucid console`, and accept TCP connections from the PC

## Building with it

`cmake --install build_dc` puts `liblucid.a` in `$KOS_BASE/addons/lib/dreamcast` and `lucid.h` in `$KOS_BASE/addons/include/lucid`. KallistiOS
already searches both, so a program only needs `-llucid` (or `lucid` in its `target_link_libraries`).

## Starting and stopping

```c
#include <lucid/lucid.h>

static volatile int quit = 0;
static void onExit( void ) { quit = 1; }

int main( int argc, char** argv ) {
	lucid_init( "my program" );
	lucid_on_exit( onExit );
	while ( !quit ) {
		lucid_poll();
		...
	}
	return 0;
}
```

* `lucid_init( name )` starts the link and returns right away. The PC is told `name`, which `lucid status` shows. It returns -1, and leaves
  the serial port alone, when lucid's stub didn't start the program (booted from its own disc, or run by dcload), so the same build can ship.
  On the network, it also returns -1 if the adapter isn't as the stub left it: see below.
* `lucid_poll()` should be called once a frame or so. It handles the PC's requests that need the program's own thread: for now, the request
  to exit.
* `lucid_on_exit( handler )` sets what to do when the PC wants the program to stop (`lucid push` of another, or `lucid exit`). The handler
  is called from `lucid_poll()`, and should end the program by returning from `main` or calling `exit()`. Without one, `liblucid` calls
  `exit( 0 )` from its own thread.
* At exit, `liblucid` sends what's still queued and gives the serial port back to the stub. `lucid_shutdown()` does it sooner.
* `lucid_present()` says whether lucid's stub started the program, and `lucid_connected()` whether the PC is there now.

The whole program: [`samples/program.c`](../samples/program.c).

## Console lines

`lucid console` (or any TCP client of the daemon's port 7771) exchanges lines with the program, in a protocol of the program's own:
commands, a REPL, test results.

```c
char line[256];
if ( lucid_console_read( line, sizeof( line ) ) ) { // a whole line, without its newline
	if ( strcmp( line, "reload" ) == 0 ) reload();
	lucid_console_write( "ok\n", 3 );
}
```

* `lucid_console_read` returns 0 until a whole line has come (up to 8 KB). An empty line returns 1.
* `lucid_console_write` sends the text as it is, so add the newlines yourself. It waits for room if the PC is slow, and gives up after about
  a second if the PC isn't there.
* The console is separate from the log: `printf` goes to `lucid log`, these lines to `lucid console`.

## Sockets

A program can listen on ports, and `lucid serve` listens on the same port numbers on the PC (on its `--listen` address) for as long as the
program runs. Each client that connects is a connection in the program, with its bytes passed through unchanged both ways. It's a transport
for the program's own I/O: a remote console, input, streamed assets, and so on. Nothing in the API depends on the serial cable, so a
Broadband Adapter transport would leave it as it is.

```c
lucid_listen( 9000 );
...
int connection, kind;
uint16_t port;
while ( ( kind = lucid_socket_next( &connection, &port ) ) ) {
	if ( kind == LUCID_SOCKET_OPENED ) ...;          // a client connected to `port`
	else if ( kind == LUCID_SOCKET_READABLE ) {      // bytes came
		char bytes[512];
		const size_t n = lucid_socket_read( connection, bytes, sizeof( bytes ) );
		lucid_socket_write( connection, bytes, n ); // returns what it took: the rest, later
	} else if ( kind == LUCID_SOCKET_CLOSED ) ...;   // the client went, and all it sent was read
}
```

* Up to 4 ports, and 4 connections at once. A client past that is closed on the PC.
* Each connection buffers 8 KB each way (64 KB in all, allocated at the first `lucid_listen`). The PC only sends what fits, so a program
  that reads slowly slows its client down rather than losing bytes.
* `lucid_socket_write` returns how many bytes it took (0 when the connection's buffer is full), or -1 once the connection is closed.
  `lucid_socket_close` closes it from the program's side, after what was written.
* If `lucid serve` restarts, the program's ports are listened on again, and connections open at the time are closed.
* Throughput is the link's: about 67 KB/s each way over serial at 781,250 baud, several hundred KB/s over the network.

The whole program, an echo: [`samples/socket.c`](../samples/socket.c).

## What needs nothing from the program

These work as soon as `lucid_init` has returned, with no other code in the program:
* `lucid shot` reads the displayed framebuffer from the video registers (any size, depth or interlace), and the PC saves it as a PNG. The
  program keeps running while it's read, so the image can mix two frames.
* `lucid profile` samples where the program is with TMU1, a timer KallistiOS leaves to programs. A program using TMU1 itself shouldn't be
  profiled.
* `lucid read` and `lucid write` reach main RAM and video memory's 32-bit area (0xa5000000). Writes to main RAM start past the stub, at
  0x8c010000.
* GDB, on attaching, stops the program: `liblucid` calls `gdb_init()` for it if the program hasn't. From then on, a crash waits for GDB too.
* KallistiOS's dcload calls (`printf`, `/pc`) go through `liblucid` instead of the stub. What's typed into `lucid console` while the program
  waits on stdin is its input.

## What it takes

* About 21 KB of code and 70 KB of memory. The first `lucid_listen` allocates 64 KB more, and the first screenshot about 40 KB (to
  compress it).
* The serial port (SCIF) and its interrupts, at priority 14, or the Broadband Adapter, polled; and a thread one above the default priority.
* TMU1, while a profile runs.
* dcload's calls: `liblucid` replaces them with its own (`dcload_syscall_set`), and puts the stub's back at exit.

## With KallistiOS's networking

A program that starts KallistiOS's own networking (`INIT_NET`, or `net_init()`) takes the adapter from lucid's driver. With `LUCID_KOS_NET`
written once at file scope, `liblucid` then carries on through KallistiOS's driver: it sends through it, and takes the frames for lucid's
port from what it receives before KallistiOS's stack sees them. Everything else is the program's.

```c
KOS_INIT_FLAGS( INIT_DEFAULT | INIT_NET );
LUCID_KOS_NET;
```

* It's opt-in because its hook keeps KallistiOS's whole network stack in the program, which one without networking shouldn't carry.
* Without it, such a program gets -1 from `lucid_init` (networking started first), or loses the link when its networking starts.
* Starting KallistiOS's networking resets the adapter and renegotiates the link, so the link pauses for a moment (frames lost meanwhile
  are sent again), and KallistiOS's DHCP may give the console another address; the PC follows it.
* Networking started before `lucid_init` (`INIT_NET`) is the cleaner case: a `net_init()` later races `liblucid`'s own driver for a moment.

The whole program: [`samples/net.c`](../samples/net.c).
