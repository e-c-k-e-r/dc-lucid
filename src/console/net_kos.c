// lucid's frames on KallistiOS's networking (net.h), for a program that starts it: its driver carries them, and its input is looked at
// before its stack. Linked in only when the program asks (LUCID_KOS_NET in lucid.h): its input hook keeps KallistiOS's whole network stack
// in a program, which one without networking shouldn't pay for
#include "net.h"

#include <arch/irq.h>
#include <kos/net.h>
#include <string.h>

// (what LUCID_KOS_NET refers to, so that this is linked in)
const int lucid_kos_net = 1;

static int on = 0;
static net_input_func before = NULL;
static void ( *taken )( const uint8_t*, size_t ) = NULL;
static uint8_t frame[1536] __attribute__( ( aligned( 32 ) ) ); // (KallistiOS's driver wants it aligned)

// what its driver received: lucid's, or its stack's
static int input( netif_t* dev, const uint8_t* data, int len ) {
	if ( len > 0 && net_frame( data, (size_t) len, taken ) ) return 0;
	return before ? before( dev, data, len ) : 0;
}

static void carry( const uint8_t* a, size_t an, const uint8_t* b, size_t bn ) {
	netif_t* dev = net_default_dev;
	if ( !dev || !dev->if_tx || an + bn > sizeof( frame ) ) return;
	memcpy( frame, a, an );
	if ( bn ) memcpy( frame + an, b, bn );
	size_t total = an + bn;
	if ( total < 60 ) {
		memset( frame + total, 0, 60 - total );
		total = 60;
	}
	dev->if_tx( dev, frame, (int) total, irq_inside_int() ? NETIF_NOBLOCK : NETIF_BLOCK );
}

static uint32_t addressOf( void ) {
	const netif_t* dev = net_default_dev;
	return dev ? (uint32_t) dev->ip_addr[0] << 24 | (uint32_t) dev->ip_addr[1] << 16 | (uint32_t) dev->ip_addr[2] << 8 | dev->ip_addr[3] : 0;
}

int net_kos_start( void ( *bytes )( const uint8_t* data, size_t size ) ) {
	if ( on ) return 0;
	if ( !net_default_dev || net_carrier( carry, addressOf ) != 0 ) return -1;
	taken = bytes;
	on = 1;
	before = net_input_set_target( input );
	return 0;
}

void net_kos_stop( void ) {
	if ( !on ) return;
	net_input_set_target( before );
	net_carrier( NULL, NULL );
	on = 0;
}

void net_kos_poll( void ) {
	netif_t* dev = on ? net_default_dev : NULL;
	if ( dev && dev->if_rx_poll ) dev->if_rx_poll( dev );
}
