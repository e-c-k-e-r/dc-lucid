// the console's network: the Broadband Adapter (HIT-0400: an RTL8139C behind Sega's GAPS PCI bridge), polled, with no interrupts and no
// DMA. Its receive ring and transmit buffers are the adapter's own memory. Ethernet, ARP (answered), IPv4 and UDP only as far as the link
// needs, and DHCP: the console's address leased, or built in (LUCID_IP), or link-local while no DHCP server answers. The start-up sequence
// is KallistiOS's (hardware/network/broadband_adapter.c). Built twice: into the stub, and into a program's lucid (LUCID_NET_KOS), which
// carries on with the stub's state; or, when the program's own networking (KallistiOS's) has the adapter, has another driver carry its
// frames (net_kos.c)
#include "net.h"

#include <lucid/core.h>

#include <string.h>

// --- the G2 bus: its FIFOs empty before each access, and DMA on it (a program's sound) suspended while it is used. In a program, as
// KallistiOS has it: each access with interrupts off too

#ifdef LUCID_NET_KOS
#include <dc/g2bus.h>
#define r8( a ) g2_read_8( a )
#define r16( a ) g2_read_16( a )
#define r32( a ) g2_read_32( a )
#define w8( a, v ) g2_write_8( a, v )
#define w16( a, v ) g2_write_16( a, v )
#define w32( a, v ) g2_write_32( a, v )
#define suspendDma( on ) ( (void) ( on ) )
#else
#define G2_FIFO ( *(volatile uint32_t*) 0xA05F688Cu )
#define G2_SUSPEND( channel ) ( *(volatile uint32_t*) ( 0xA05F781Cu + 0x20u * ( channel ) ) )
static inline void g2Wait( void ) {
	while ( G2_FIFO & 0x30 ) {}
}
static uint8_t r8( uint32_t a ) { g2Wait(); return *(volatile uint8_t*) a; }
static uint16_t r16( uint32_t a ) { g2Wait(); return *(volatile uint16_t*) a; }
static uint32_t r32( uint32_t a ) { g2Wait(); return *(volatile uint32_t*) a; }
static void w8( uint32_t a, uint8_t v ) { g2Wait(); *(volatile uint8_t*) a = v; }
static void w16( uint32_t a, uint16_t v ) { g2Wait(); *(volatile uint16_t*) a = v; }
static void w32( uint32_t a, uint32_t v ) { g2Wait(); *(volatile uint32_t*) a = v; }
static void suspendDma( uint32_t on ) {
	for ( int i = 0; i < 3; ++i ) G2_SUSPEND( i ) = on;
}
#endif

// --- the bridge and the chip

#define GAPS 0xA1000000u
#define NIC( r ) ( GAPS + 0x1700u + ( r ) )
enum {
	IDR0 = 0x00, MAR0 = 0x08, MAR4 = 0x0C, TXSTATUS0 = 0x10, TXADDR0 = 0x20, RXBUF = 0x30, CHIPCMD = 0x37, RXBUFTAIL = 0x38,
	RXBUFHEAD = 0x3A, INTRMASK = 0x3C, INTRSTATUS = 0x3E, TXCONFIG = 0x40, RXCONFIG = 0x44, RXMISSED = 0x4C, CFG9346 = 0x50,
	CONFIG1 = 0x52, CONFIG4 = 0x5A, MULTIINTR = 0x5C, BMCR = 0x62, CONFIG5 = 0xD8,
};
enum { CMD_RESET = 0x10, CMD_RX = 0x08, CMD_TX = 0x04, CMD_RX_EMPTY = 0x01 };
// the adapter's 32 KB, as the chip sees it and as the SH4 does (P2): a 16 KB receive ring, not wrapped (a frame runs on past its end), then
// four 2 KB transmit buffers
#define RTL_MEM 0x01840000u
#define MEM( at ) ( 0xA0000000u | ( RTL_MEM + ( at ) ) )
#define RX_LEN 0x4000u
#define TX_AT 0x6000u
#define TX_LEN 0x800u
// (16 KB ring, no wrap, DMA bursts of 1 KB; frames to the console's address and broadcasts)
#define RX_CONFIG ( ( 1u << 11 ) | ( 6u << 8 ) | 0x80u | 0x02u | 0x08u )

// (the state: the stub's, wherever it is running; and whether this driver has the adapter)
static lucid_net* S = NULL;
static int driving = 0;
#ifdef LUCID_NET_KOS
// (another driver carrying lucid's frames: its transmit, and the console's address as it has it; a program's only)
static void ( *carrierSend )( const uint8_t* a, size_t an, const uint8_t* b, size_t bn ) = NULL;
static uint32_t ( *carrierAddress )( void ) = NULL;
#else
#define carrierSend ( (void ( * )( const uint8_t*, size_t, const uint8_t*, size_t )) 0 )
#define carrierAddress ( (uint32_t( * )( void )) 0 )
#endif

static int waitFor( uint32_t address, uint32_t mask, uint32_t value ) {
	for ( int i = 0; i < 100000; ++i )
		if ( ( r32( address ) & mask ) == value ) return 1;
	return 0;
}

static int detect( void ) {
	static const char id[] = "GAPSPCI_BRIDGE_2";
	for ( int i = 0; i < 16; ++i )
		if ( r8( GAPS + 0x1400u + (uint32_t) i ) != (uint8_t) id[i] ) return 0;
	return 1;
}

// the chip as this driver left it: its ring, its receiver as set (bit 6 reads as the EEPROM's type, whatever was written), and its interrupts
// off (KallistiOS's driver turns them on); and the bridge's interrupt on (KallistiOS's detection turns it off first thing)
static int ours( void ) {
	return r16( NIC( INTRMASK ) ) == 0 && r32( NIC( RXBUF ) ) == RTL_MEM && ( r32( NIC( RXCONFIG ) ) & 0xFFBFu ) == RX_CONFIG &&
	       r32( GAPS + 0x1414 ) == 1;
}

static int startBridge( void ) {
	w32( GAPS + 0x1414, 0 );
	w32( GAPS + 0x1418, 0x5A14A501u );
	if ( !waitFor( GAPS + 0x1418, 1, 1 ) ) return -1;
	w32( GAPS + 0x1420, 0x01000000u );
	w32( GAPS + 0x1424, 0x01000000u );
	w32( GAPS + 0x1428, RTL_MEM );
	w32( GAPS + 0x142C, RTL_MEM + 0x8000u );
	w32( GAPS + 0x1414, 1 );
	w32( GAPS + 0x1434, 1 );
	// (the chip's PCI configuration, as the bridge has it)
	w16( GAPS + 0x1606, 0xF900 );
	w32( GAPS + 0x1630, 0 );
	w8( GAPS + 0x163C, 0 );
	w8( GAPS + 0x160D, 0xF0 );
	w16( GAPS + 0x1604, (uint16_t) ( r16( GAPS + 0x1604 ) | 6 ) );
	w32( GAPS + 0x1614, 0x01000000u );
	if ( r8( GAPS + 0x1650 ) & 1 ) w16( GAPS + 0x1654, (uint16_t) ( ( r16( GAPS + 0x1654 ) & 0xFFFC ) | 0x8000 ) );
	w32( GAPS + 0x1414, 1 );
	for ( uint32_t at = 0; at < 0x8000u; at += 4 ) w32( MEM( at ), 0 );
	// (its check, as KallistiOS does it: "SEGA" there, which takes two patterns and gives them back)
	static const uint32_t check[] = { 0x55AAFF00u, 0xAA5500FFu, 0x41474553u };
	if ( r32( GAPS + 0x141C ) != 0x41474553u ) return -1;
	for ( int i = 0; i < 3; ++i ) {
		w32( GAPS + 0x141C, check[i] );
		if ( r32( GAPS + 0x141C ) != check[i] ) return -1;
	}
	return 0;
}

static int resetChip( void ) {
	w8( NIC( CHIPCMD ), CMD_RESET );
	for ( int i = 0; i < 100000; ++i )
		if ( !( r8( NIC( CHIPCMD ) ) & CMD_RESET ) ) return 0;
	return -1;
}

static int startChip( void ) {
	if ( startBridge() != 0 ) return -1;
	const uint32_t a = r32( NIC( IDR0 ) ), b = r32( NIC( IDR0 + 4 ) );
	for ( int i = 0; i < 6; ++i ) S->mac[i] = (uint8_t) ( ( i < 4 ? a : b ) >> ( 8 * ( i & 3 ) ) );
	if ( resetChip() != 0 ) return -1;
	w32( NIC( RXBUF ), RTL_MEM );
	for ( uint32_t i = 0; i < 4; ++i ) w32( NIC( TXADDR0 + 4 * i ), RTL_MEM + TX_AT + i * TX_LEN );
	if ( resetChip() != 0 ) return -1;
	w32( NIC( RXBUF ), RTL_MEM ); // (again: a reset may clear it, as Flycast's chip does)
	// (KallistiOS's dance: receive, then transmit, alone; then the multicast filter written and read back before both are on)
	w8( NIC( CHIPCMD ), CMD_RX );
	if ( r8( NIC( CHIPCMD ) ) == CMD_RX ) {
		w8( NIC( CHIPCMD ), CMD_TX );
		if ( r8( NIC( CHIPCMD ) ) == CMD_TX ) w8( NIC( CHIPCMD ), 0 );
	}
	w32( NIC( MAR0 ), 0x55AAFF00u );
	w32( NIC( MAR4 ), 0xAA5500FFu );
	if ( r32( NIC( MAR0 ) ) == 0x55AAFF00u && r32( NIC( MAR4 ) ) == 0xAA5500FFu ) w8( NIC( CHIPCMD ), CMD_RX | CMD_TX );
	w16( NIC( INTRMASK ), 0 ); // (polled: its status is read, and never raises an interrupt)
	w8( NIC( CHIPCMD ), CMD_RX | CMD_TX );
	w32( NIC( RXCONFIG ), RX_CONFIG );
	w32( NIC( TXCONFIG ), 6u << 8 );
	w8( NIC( CFG9346 ), 0xC0 );
	w8( NIC( CONFIG1 ), (uint8_t) ( ( r8( NIC( CONFIG1 ) ) & ~( 0x10 | 0x40 ) ) | 0x20 | 0x80 ) );
	w8( NIC( CONFIG4 ), (uint8_t) ( r8( NIC( CONFIG4 ) ) | 0x80 ) ); // (the receive FIFO cleared on its overflow)
	w8( NIC( CONFIG5 ), (uint8_t) ( r8( NIC( CONFIG5 ) ) | 0x04 ) ); // (no power saving when the link is down)
	w8( NIC( CFG9346 ), 0 );
	w32( NIC( MAR0 ), 0 );
	w32( NIC( MAR4 ), 0 );
	w16( NIC( MULTIINTR ), 0 );
	w16( NIC( INTRSTATUS ), 0xFFFF );
	w32( NIC( RXMISSED ), 0 );
	w8( NIC( CHIPCMD ), CMD_RX | CMD_TX );
	w16( NIC( BMCR ), 0x8000 | 0x1000 | 0x0200 ); // (the PHY reset, auto-negotiating)
	S->curRx = 0;
	S->curTx = 0;
	return 0;
}

// (after an overflow, or a frame that makes no sense: the ring from nothing)
static void restartReceive( void ) {
	w16( NIC( RXBUFTAIL ), (uint16_t) ( r16( NIC( RXBUFHEAD ) ) - 16 ) );
	S->curRx = 0;
	w8( NIC( CHIPCMD ), CMD_TX );
	w32( NIC( RXCONFIG ), RX_CONFIG );
	for ( int i = 0; i < 1000 && !( r8( NIC( CHIPCMD ) ) & CMD_RX ); ++i ) w8( NIC( CHIPCMD ), CMD_TX | CMD_RX );
	w32( NIC( RXCONFIG ), RX_CONFIG );
	w16( NIC( INTRSTATUS ), 0xFFFF );
}

// a frame of two parts (headers, then a payload), packed into the next transmit buffer a word at a time, and sent; dropped if the buffer is
// still the chip's after a while (the link sends it again)
static void transmit( const uint8_t* a, size_t an, const uint8_t* b, size_t bn ) {
	if ( carrierSend ) {
		carrierSend( a, an, b, bn );
		return;
	}
	const uint32_t status = NIC( TXSTATUS0 + 4u * S->curTx );
	if ( !waitFor( status, 0x2000, 0x2000 ) ) return;
	const uint32_t to = MEM( TX_AT + S->curTx * TX_LEN );
	size_t total = an + bn;
	if ( total < 60 ) total = 60;
	uint32_t word = 0;
	for ( size_t i = 0; i < total || ( i & 3 ); ++i ) {
		const uint8_t byte = i < an ? a[i] : i < an + bn ? b[i - an] : 0;
		word |= (uint32_t) byte << ( 8 * ( i & 3 ) );
		if ( ( i & 3 ) == 3 ) {
			w32( to + i - 3, word );
			word = 0;
		}
	}
	w32( status, (uint32_t) total );
	S->curTx = (uint8_t) ( ( S->curTx + 1 ) & 3 );
}

// --- Ethernet, ARP, IPv4, UDP

static uint16_t get16( const uint8_t* p ) { return (uint16_t) ( p[0] << 8 | p[1] ); }
static uint32_t get32( const uint8_t* p ) { return (uint32_t) get16( p ) << 16 | get16( p + 2 ); }
static uint8_t* put16( uint8_t* p, uint32_t v ) { p[0] = (uint8_t) ( v >> 8 ); p[1] = (uint8_t) v; return p + 2; }
static uint8_t* put32( uint8_t* p, uint32_t v ) { return put16( put16( p, v >> 16 ), v ); }

static const uint8_t everyone[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// (the PC follows the console to another address: it takes the console to be wherever its frames come from)
static void setAddress( uint32_t a, uint32_t m ) {
	S->address = a;
	S->mask = m;
}

// a UDP datagram (its IPv4 checksum made; none of UDP's, which IPv4 allows: the link checks its frames)
static void sendUdp( const uint8_t* to, uint32_t toIp, uint32_t fromIp, uint16_t fromPort, uint16_t toPort, const uint8_t* data, size_t size ) {
	uint8_t h[42];
	memcpy( h, to, 6 );
	memcpy( h + 6, S->mac, 6 );
	put16( h + 12, 0x0800 );
	uint8_t* ip = h + 14;
	put16( ip, 0x4500 );
	put16( ip + 2, 28 + size );
	put32( ip + 4, 0x00004000 ); // (no id; don't fragment)
	put16( ip + 8, 0x4011 );     // (64 hops; UDP)
	put16( ip + 10, 0 );
	put32( ip + 12, fromIp );
	put32( ip + 16, toIp );
	uint32_t sum = 0;
	for ( int i = 0; i < 20; i += 2 ) sum += get16( ip + i );
	while ( sum >> 16 ) sum = ( sum & 0xFFFF ) + ( sum >> 16 );
	put16( ip + 10, ~sum );
	put16( put16( put16( put16( h + 34, fromPort ), toPort ), 8 + size ), 0 );
	transmit( h, sizeof( h ), data, size );
}

// --- DHCP: DISCOVER, OFFER, REQUEST, ACK; tried again every 2 s; renewed at half the lease; after 10 s with no answer, a link-local address
// meanwhile (a PC on the other end of the cable has one too)

#ifdef LUCID_IP
#define BUILT_IN ( LUCID_IP )
#else
#define BUILT_IN 0u
#endif

enum { DHCP_OFF, DHCP_DISCOVER, DHCP_REQUEST, DHCP_BOUND };

static void dhcpSend( uint8_t type, uint32_t now ) {
	uint8_t p[300];
	const int renewing = S->dhcp.state == DHCP_BOUND;
	memset( p, 0, 240 );
	put32( p, 0x01010600 ); // (a request, from Ethernet: 6 bytes of address)
	put32( p + 4, S->dhcp.xid );
	put16( p + 10, 0x8000 ); // (answer by broadcast: there is no address to answer to yet)
	if ( renewing ) put32( p + 12, S->address );
	memcpy( p + 28, S->mac, 6 );
	uint8_t* o = put32( p + 236, 0x63825363 );
	*o++ = 53, *o++ = 1, *o++ = type;
	if ( type == 3 && !renewing ) {
		*o++ = 50, *o++ = 4, o = put32( o, S->dhcp.offered );
		*o++ = 54, *o++ = 4, o = put32( o, S->dhcp.server );
	}
	*o++ = 55, *o++ = 1, *o++ = 1; // (the subnet's mask wanted)
	*o++ = 255;
	sendUdp( everyone, 0xFFFFFFFFu, renewing ? S->address : 0, 68, 67, p, (size_t) ( o - p ) );
	S->dhcp.retryAt = now + 2000;
}

static void dhcpStart( uint32_t now ) {
	S->dhcp.xid = now ^ get32( S->mac + 2 );
	S->dhcp.state = DHCP_DISCOVER;
	dhcpSend( 1, now );
}

static void dhcpPoll( uint32_t now ) {
	if ( S->dhcp.state == DHCP_OFF ) return;
	if ( S->dhcp.state == DHCP_BOUND ) {
		if ( (int32_t) ( now - S->dhcp.renewAt ) >= 0 ) {
			dhcpSend( 3, now );
			S->dhcp.renewAt = now + 60000;
		}
		return;
	}
	if ( (int32_t) ( now - S->dhcp.retryAt ) >= 0 ) dhcpSend( S->dhcp.state == DHCP_DISCOVER ? 1 : 3, now );
	// (link-local meanwhile: 169.254.1.0 to 169.254.254.255, from the adapter's address)
	if ( !S->address && now - S->dhcp.startedAt >= 10000 ) setAddress( 0xA9FE0000u | ( 1u + S->mac[4] % 254u ) << 8 | S->mac[5], 0xFFFF0000u );
}

static void dhcpInput( const uint8_t* p, size_t size, uint32_t now ) {
	if ( size < 240 || p[0] != 2 || get32( p + 4 ) != S->dhcp.xid || memcmp( p + 28, S->mac, 6 ) != 0 || get32( p + 236 ) != 0x63825363 ) return;
	uint8_t type = 0;
	uint32_t server = 0, m = 0, lease = 3600;
	for ( size_t at = 240; at + 1 < size && p[at] != 255; ) {
		if ( p[at] == 0 ) { ++at; continue; }
		const uint8_t code = p[at], n = p[at + 1];
		const uint8_t* v = p + at + 2;
		if ( at + 2 + n > size ) return;
		if ( code == 53 && n >= 1 ) type = v[0];
		else if ( code == 54 && n >= 4 ) server = get32( v );
		else if ( code == 1 && n >= 4 ) m = get32( v );
		else if ( code == 51 && n >= 4 ) lease = get32( v );
		at += 2 + n;
	}
	if ( type == 2 && S->dhcp.state == DHCP_DISCOVER ) { // OFFER
		S->dhcp.offered = get32( p + 16 );
		S->dhcp.server = server;
		S->dhcp.state = DHCP_REQUEST;
		dhcpSend( 3, now );
	} else if ( type == 5 && S->dhcp.state >= DHCP_REQUEST ) { // ACK
		setAddress( get32( p + 16 ), m ? m : 0xFFFFFF00u );
		S->dhcp.state = DHCP_BOUND;
		S->dhcp.renewAt = now + ( lease > 0x3FFFFFu ? 0x3FFFFFu : lease ) * 500u;
	} else if ( type == 6 ) dhcpStart( now ); // (NAK: from the start)
}

// --- what comes in

static uint32_t packet[1536 / 4];
// (where the datagram being handed on came from)
static struct { uint8_t mac[6]; uint16_t port; uint32_t ip; } from;

static void onArp( const uint8_t* p, size_t size ) {
	// (a request for the console's address: answered)
	if ( size < 42 || get16( p + 14 ) != 1 || get16( p + 16 ) != 0x0800 || get16( p + 20 ) != 1 || !S->address || get32( p + 38 ) != S->address ) return;
	uint8_t r[42];
	memcpy( r, p + 6, 6 );
	memcpy( r + 6, S->mac, 6 );
	put32( put32( r + 12, 0x08060001 ), 0x08000604 );
	put16( r + 20, 2 );
	memcpy( r + 22, S->mac, 6 );
	put32( r + 28, S->address );
	memcpy( r + 32, p + 22, 10 ); // (the asker's hardware and protocol addresses)
	transmit( r, sizeof( r ), NULL, 0 );
}

// a UDP datagram's header in an Ethernet frame (IPv4, not fragmented, its lengths right), and where it was sent; NULL if not one
static const uint8_t* udpIn( const uint8_t* p, size_t size, uint32_t* to ) {
	const uint8_t* ip = p + 14;
	if ( size < 14 + 28 || get16( p + 12 ) != 0x0800 || ( ip[0] >> 4 ) != 4 || ip[9] != 17 || ( get16( ip + 6 ) & 0x3FFF ) ) return NULL;
	const size_t header = (size_t) ( ip[0] & 15 ) * 4, total = get16( ip + 2 );
	if ( header < 20 || total < header + 8 || 14 + total > size ) return NULL;
	const uint8_t* udp = ip + header;
	const size_t length = get16( udp + 4 );
	if ( length < 8 || header + length > total ) return NULL;
	*to = get32( ip + 16 );
	return udp;
}

// (a datagram for the link: where it came from kept, for the PC to be adopted from)
static void keep( const uint8_t* p, const uint8_t* udp ) {
	memcpy( from.mac, p + 6, 6 );
	from.ip = get32( p + 26 );
	from.port = get16( udp );
}

static void onIp( const uint8_t* p, size_t size, uint32_t now, void ( *datagram )( const uint8_t*, size_t ) ) {
	uint32_t to;
	const uint8_t* udp = udpIn( p, size, &to );
	if ( !udp ) return;
	const uint32_t address = S->address, mask = S->mask;
	const int forUs = to == 0xFFFFFFFFu || ( address && ( to == address || ( mask && ( to & mask ) == ( address & mask ) && ( to | mask ) == 0xFFFFFFFFu ) ) );
	const uint16_t toPort = get16( udp + 2 );
	const size_t length = get16( udp + 4 );
	if ( toPort == 68 && S->dhcp.state != DHCP_OFF ) dhcpInput( udp + 8, length - 8, now ); // (to the address being offered, perhaps)
	else if ( forUs && toPort == LUCID_UDP_CONSOLE ) {
		keep( p, udp );
		datagram( udp + 8, length - 8 );
	}
}

// --- its users'

int net_start( lucid_net* net, uint32_t now ) {
	S = net;
	suspendDma( 1 );
	const int found = detect() && startChip() == 0;
	suspendDma( 0 );
	if ( !found ) {
		S = NULL;
		return -1;
	}
	driving = 1;
	if ( net->magic != LUCID_NET_MAGIC ) {
		// (the first time: an address to get; after another driver had the adapter, the one there is kept)
		const uint8_t mac[6] = { net->mac[0], net->mac[1], net->mac[2], net->mac[3], net->mac[4], net->mac[5] };
		memset( net, 0, sizeof( *net ) );
		memcpy( net->mac, mac, 6 );
		net->magic = LUCID_NET_MAGIC;
		if ( BUILT_IN ) setAddress( BUILT_IN, 0xFFFFFF00u );
		else {
			net->dhcp.startedAt = now;
			dhcpStart( now );
		}
	}
	net->clock = now;
	return 0;
}

int net_attach( lucid_net* net, uint32_t now ) {
	if ( !net || net->magic != LUCID_NET_MAGIC ) return -1;
	S = net; // (the PC kept, whoever drives the adapter)
	suspendDma( 1 );
	driving = ours();
	suspendDma( 0 );
	// (its times, from the last owner's clock to this one's)
	const uint32_t by = now - net->clock;
	net->broadcastAt += by;
	net->dhcp.retryAt += by;
	net->dhcp.renewAt += by;
	net->dhcp.startedAt += by;
	net->clock = now;
	return driving ? 0 : -1;
}

void net_poll( uint32_t now, void ( *datagram )( const uint8_t* data, size_t size ) ) {
	if ( !S || !driving ) return;
	S->clock = now;
	suspendDma( 1 );
	if ( !ours() ) { // (another driver took it: let go, until it is started again)
		suspendDma( 0 );
		driving = 0;
		return;
	}
	const uint16_t status = r16( NIC( INTRSTATUS ) );
	if ( status ) w16( NIC( INTRSTATUS ), status );
	if ( status & ( 0x10 | 0x40 ) ) restartReceive(); // (the ring, or the FIFO, overflowed: what was in it is lost; the link sends it again)
	for ( int frames = 0; frames < 8 && !( r8( NIC( CHIPCMD ) ) & CMD_RX_EMPTY ); ++frames ) {
		const uint32_t at = S->curRx % RX_LEN, head = r32( MEM( at ) ), size = head >> 16;
		if ( size == 0xFFF0 ) break; // (still coming in)
		if ( !( head & 1 ) || size < 4 + 14 || size > 1518 ) {
			restartReceive();
			break;
		}
		const size_t length = size - 4;
		for ( uint32_t i = 0; i < ( length + 3 ) / 4; ++i ) packet[i] = r32( MEM( at + 4 + 4 * i ) );
		S->curRx = (uint16_t) ( ( S->curRx + size + 4 + 3 ) & ~3u );
		w16( NIC( RXBUFTAIL ), (uint16_t) ( ( S->curRx - 16 ) & ( RX_LEN - 1 ) ) );
		const uint8_t* p = (const uint8_t*) packet;
		const uint16_t type = get16( p + 12 );
		suspendDma( 0 ); // (the link may take a while with what it is handed)
		if ( type == 0x0806 ) onArp( p, length );
		else if ( type == 0x0800 ) onIp( p, length, now, datagram );
		if ( !driving ) return;
		suspendDma( 1 );
	}
	dhcpPoll( now );
	suspendDma( 0 );
}

void net_send( const uint8_t* data, size_t size, uint32_t now ) {
	// (another driver's: the address its ARP answers for)
	const uint32_t address = !S ? 0 : carrierAddress ? carrierAddress() : driving ? S->address : 0;
	if ( !address ) return;
	if ( !S->pcKnown && now - S->broadcastAt < 1000 ) return;
	S->broadcastAt = now;
	suspendDma( 1 );
	if ( S->pcKnown ) sendUdp( S->pc.mac, S->pc.ip, address, LUCID_UDP_CONSOLE, S->pc.port, data, size );
	else sendUdp( everyone, 0xFFFFFFFFu, address, LUCID_UDP_CONSOLE, LUCID_UDP_PC, data, size );
	suspendDma( 0 );
}

void net_adopt( void ) {
	if ( !S ) return;
	memcpy( S->pc.mac, from.mac, 6 );
	S->pc.port = from.port;
	S->pc.ip = from.ip;
	S->pcKnown = 1;
}

uint32_t net_address( void ) { return S && driving ? S->address : 0; }

int net_alive( void ) {
	if ( driving ) {
		suspendDma( 1 );
		driving = ours();
		suspendDma( 0 );
	}
	return driving;
}

#ifdef LUCID_NET_KOS
int net_carrier( void ( *send )( const uint8_t* a, size_t an, const uint8_t* b, size_t bn ), uint32_t ( *address )( void ) ) {
	if ( send && !S ) return -1;
	if ( send ) driving = 0;
	carrierSend = send;
	carrierAddress = address;
	return 0;
}

int net_frame( const uint8_t* frame, size_t size, void ( *bytes )( const uint8_t* data, size_t size ) ) {
	uint32_t to;
	const uint8_t* udp = udpIn( frame, size, &to );
	if ( !udp || get16( udp + 2 ) != LUCID_UDP_CONSOLE ) return 0;
	keep( frame, udp );
	bytes( udp + 8, (size_t) get16( udp + 4 ) - 8 );
	return 1;
}
#endif
