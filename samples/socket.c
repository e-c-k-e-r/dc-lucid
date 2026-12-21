// a program with a port: lucid's sockets, an echo on 9000 (what a client sends comes back as it is; what can't go yet waits, and the
// connection isn't read until it has gone), connections opened and closed said in the log. The PC's stop ends it
#include <lucid/lucid.h>

#include <kos/thread.h>
#include <stdio.h>
#include <string.h>

#define PORT 9000

static volatile int asked = 0;
static void onExit( void ) { asked = 1; }

// what a connection's echo still has to write
static struct { int connection; size_t at, size; char bytes[2048]; } echoes[4];

static int echoOf( int connection, int make ) {
	for ( int i = 0; i < 4; ++i )
		if ( echoes[i].connection == connection ) return i;
	for ( int i = 0; make && i < 4; ++i )
		if ( !echoes[i].connection ) {
			echoes[i].connection = connection;
			echoes[i].at = echoes[i].size = 0;
			return i;
		}
	return -1;
}

// (what waits, written as far as the connection takes it: whether all of it went)
static int flush( int i ) {
	while ( echoes[i].at < echoes[i].size ) {
		const long n = lucid_socket_write( echoes[i].connection, echoes[i].bytes + echoes[i].at, echoes[i].size - echoes[i].at );
		if ( n <= 0 ) return n == 0 ? 0 : 1; // (closed: nothing to wait for)
		echoes[i].at += (size_t) n;
	}
	return 1;
}

int main( int argc, char** argv ) {
	if ( lucid_init( "lucid-socket" ) != 0 ) return 1;
	lucid_on_exit( onExit );
	if ( lucid_listen( PORT ) != 0 ) printf( "socket: can't listen on %d\n", PORT );
	else printf( "socket: listening on %d\n", PORT );
	while ( !asked ) {
		lucid_poll();
		for ( int i = 0; i < 4; ++i )
			if ( echoes[i].connection ) flush( i );
		int connection, kind;
		uint16_t port;
		while ( ( kind = lucid_socket_next( &connection, &port ) ) ) {
			const int i = echoOf( connection, kind == LUCID_SOCKET_OPENED );
			if ( kind == LUCID_SOCKET_OPENED ) printf( "socket: connection %d on %u\n", connection, port );
			else if ( kind == LUCID_SOCKET_CLOSED ) {
				printf( "socket: connection %d closed\n", connection );
				if ( i >= 0 ) echoes[i].connection = 0;
			} else if ( i >= 0 && flush( i ) ) {
				echoes[i].at = 0;
				echoes[i].size = lucid_socket_read( connection, echoes[i].bytes, sizeof( echoes[i].bytes ) );
				flush( i );
			} else if ( i >= 0 ) break; // (still writing: read later, and it says so again)
		}
		thd_sleep( 1 );
	}
	printf( "socket: stopping\n" );
	return 0;
}
