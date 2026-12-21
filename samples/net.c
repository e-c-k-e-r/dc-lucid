// a program with networking of its own (KallistiOS's, INIT_NET) beside lucid's: when the stub is on the network, lucid's datagrams go through
// KallistiOS's driver while the program runs. Its own: a UDP echo on 9001, and until something comes to it, a datagram broadcast to 9002
// each second (so a PC behind an address translation, as Flycast's network is, can answer). The PC's stop ends it
#include <lucid/lucid.h>

#include <arch/timer.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <kos/init.h>
#include <kos/net.h>
#include <kos/thread.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

KOS_INIT_FLAGS( INIT_DEFAULT | INIT_NET );
LUCID_KOS_NET;

static volatile int asked = 0;
static void onExit( void ) { asked = 1; }

int main( int argc, char** argv ) {
	const int lucid = lucid_init( "lucid-net" );
	lucid_on_exit( onExit );
	const uint8_t* ip = net_default_dev ? net_default_dev->ip_addr : (const uint8_t*) "\0\0\0\0";
	printf( "net: lucid %s; KallistiOS's address %d.%d.%d.%d\n", lucid == 0 ? "up" : "not up", ip[0], ip[1], ip[2], ip[3] );

	const int s = socket( AF_INET, SOCK_DGRAM, 0 );
	struct sockaddr_in here = { 0 };
	here.sin_family = AF_INET;
	here.sin_port = htons( 9001 );
	here.sin_addr.s_addr = htonl( INADDR_ANY );
	if ( s < 0 || bind( s, (struct sockaddr*) &here, sizeof( here ) ) != 0 ) printf( "net: no socket on 9001\n" );
	fcntl( s, F_SETFL, O_NONBLOCK );
	int heard = 0;
	uint64_t saidAt = 0;
	while ( !asked ) {
		lucid_poll();
		char bytes[512];
		struct sockaddr_in from;
		socklen_t size = sizeof( from );
		const ssize_t n = recvfrom( s, bytes, sizeof( bytes ), 0, (struct sockaddr*) &from, &size );
		if ( n > 0 ) {
			heard = 1;
			sendto( s, bytes, (size_t) n, 0, (struct sockaddr*) &from, size );
			printf( "net: echoed %d bytes\n", (int) n );
		}
		if ( !heard && timer_ms_gettime64() - saidAt >= 1000 ) {
			saidAt = timer_ms_gettime64();
			struct sockaddr_in everyone = { 0 };
			everyone.sin_family = AF_INET;
			everyone.sin_port = htons( 9002 );
			everyone.sin_addr.s_addr = htonl( INADDR_BROADCAST );
			sendto( s, "lucid-net", 9, 0, (struct sockaddr*) &everyone, sizeof( everyone ) );
		}
		thd_sleep( 10 );
	}
	close( s );
	printf( "net: stopping\n" );
	return 0;
}
