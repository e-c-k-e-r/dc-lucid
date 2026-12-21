// lucid in a KallistiOS program run by lucid's stub: the serial port with its interrupts (or the stub's network adapter, polled, as the stub
// left it), a thread for the link, and dcload's transport, so
// KallistiOS's /pc, console output and GDB stub go over it without blocking the program. Its console's lines, a screenshot of what is
// displayed, and the PC's requests to stop (to take another program) or reboot, all while it runs. GDB can attach to it running: its
// stub is installed then if the program has not (and from then on a crash waits for GDB). A profile (`lucid profile`) samples where it
// is with TMU1, the timer KallistiOS leaves to programs: one that uses TMU1 itself shouldn't be profiled
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// from main, early: 0 when the link is up (the PC answers later; nothing waits for it), -1 when the program was not started by lucid's stub
// (booted from a disc, or under dcload: the port is left as it was), or the stub's network adapter has been taken by the program's own
// networking (KallistiOS's) without LUCID_KOS_NET. `name` is what the PC is told
int lucid_init( const char* name );
// a program that starts KallistiOS's own networking (INIT_NET, or net_init()), once at file scope: when the stub reaches the PC by network,
// lucid's frames go through KallistiOS's driver while it has the adapter. Without it such a program loses lucid there (a program without
// networking shouldn't have it: it keeps KallistiOS's network stack in)
#define LUCID_KOS_NET \
	extern const int lucid_kos_net; \
	__attribute__( ( used ) ) static const int* const lucid_kos_net_used = &lucid_kos_net

// whether lucid's stub started the program
int lucid_present( void );
// (at exit by itself: the port and dcload's transport given back to the stub)
void lucid_shutdown( void );
// whether the PC is there
int lucid_connected( void );

// a whole line from the PC's console (no newline; lines up to 8 KB), or 0; and text for it (as the link takes it)
size_t lucid_console_read( char* line, size_t size );
void lucid_console_write( const char* text, size_t size );

// what to do when the PC asks the program to stop so another can run: the handler is called from lucid_poll(), in the program's thread,
// and should end the program (return from main or exit()). With none, the program is ended for it (exit from lucid's thread)
void lucid_on_exit( void ( *handler )( void ) );
// once a frame (or so): what was asked of the program, in its thread
void lucid_poll( void );

// sockets: ports the PC can connect to (`lucid serve` listens on the same numbers, on its --listen address), each client a connection
// here, its bytes as they are both ways. Up to 4 ports, and 4 connections at once (8 KB a way each: 64 KB, had at the first lucid_listen)
#define LUCID_SOCKET_OPENED 1   // a client connected to `port`
#define LUCID_SOCKET_READABLE 2 // bytes have come on it: read them (or this comes again)
#define LUCID_SOCKET_CLOSED 3   // the client went, and all it sent was read: the connection is no more

// a port the PC can connect to, for as long as the program runs (said again if the PC starts again): 0, or -1 (too many, or no memory)
int lucid_listen( uint16_t port );
// what is new on the connections, one thing a call (LUCID_SOCKET_), or 0 for nothing: its connection, and the port of one opened
int lucid_socket_next( int* connection, uint16_t* port );
// what has come on a connection, up to `size` bytes
size_t lucid_socket_read( int connection, void* data, size_t size );
// bytes to send on it: how many it took (the rest, later), -1 if it is closed
long lucid_socket_write( int connection, const void* data, size_t size );
// a connection closed from this side, after what was written to it
void lucid_socket_close( int connection );

#ifdef __cplusplus
}
#endif
