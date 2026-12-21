#include <lucid/core.h>
#include <string.h>

// (how often a HELLO goes out while there is no session, and how many acks of the same frame send the window again before its timeout)
#define HELLO_EVERY 200
#define DUPLICATES_RESEND 2

static void put16( uint8_t* p, uint16_t v ) { p[0] = (uint8_t) v; p[1] = (uint8_t) ( v >> 8 ); }
static void put32( uint8_t* p, uint32_t v ) { put16( p, (uint16_t) v ); put16( p + 2, (uint16_t) ( v >> 16 ) ); }
static uint16_t get16( const uint8_t* p ) { return (uint16_t) ( p[0] | ( p[1] << 8 ) ); }
static uint32_t get32( const uint8_t* p ) { return (uint32_t) get16( p ) | ( (uint32_t) get16( p + 2 ) << 16 ); }
// (a is after b, sequence numbers and times both wrapping)
static int after16( uint16_t a, uint16_t b ) { return (int16_t) ( a - b ) > 0; }
static int reached( uint32_t now, uint32_t at ) { return (int32_t) ( now - at ) >= 0; }

static void emit( lucid_link* link, uint8_t channel, uint8_t kind, uint8_t flags, uint16_t seq, const uint8_t* data, size_t size, uint32_t now ) {
	uint8_t* f = link->tx_frame;
	f[0] = LUCID_VERSION;
	f[1] = channel;
	f[2] = kind;
	f[3] = flags;
	put16( f + 4, seq );
	put16( f + 6, link->rx_expected );
	put16( f + 8, (uint16_t) size );
	if ( size ) memcpy( f + LUCID_HEADER, data, size );
	put32( f + LUCID_HEADER + size, lucid_crc32( 0, f, LUCID_HEADER + size ) );
	uint8_t* e = link->tx_encoded;
	e[0] = 0;
	const size_t n = lucid_cobs_encode( f, LUCID_HEADER + size + LUCID_TRAILER, e + 1 );
	e[1 + n] = 0;
	link->callbacks.write( link->callbacks.user, e, n + 2 );
	link->ack_due = 0; // (every frame carries the ack)
}

static void sendHello( lucid_link* link, uint8_t flags, uint32_t now ) {
	uint8_t p[4 + 2 + 4 + 4 + sizeof( link->self.name )];
	put16( p, link->self.version );
	put16( p + 2, link->self.max_payload );
	p[4] = link->self.window;
	p[5] = link->self.role;
	put32( p + 6, link->self.session );
	put32( p + 10, link->self.capabilities );
	size_t name = strnlen( link->self.name, sizeof( link->self.name ) );
	memcpy( p + 14, link->self.name, name );
	emit( link, LUCID_CHANNEL_CONTROL, LUCID_HELLO, flags, 0, p, 14 + name, now );
}

static void sendSlot( lucid_link* link, uint16_t seq, uint32_t now ) {
	const size_t i = seq % LUCID_MAX_WINDOW;
	emit( link, link->slots[i].channel, LUCID_DATA, link->slots[i].flags, seq, link->slots[i].data, link->slots[i].size, now );
}

// all that is out, again: the acks its copies bring are not counted as duplicates until all of it is acknowledged (each copy the peer had
// already is acknowledged again, and counting those would send the window again, and again, twice as often each time)
static void resendWindow( lucid_link* link, uint32_t now ) {
	for ( uint16_t s = link->tx_base; s != link->tx_next; ++s ) sendSlot( link, s, now );
	link->duplicates = 0;
	link->recovering = 1;
	link->recover = link->tx_next;
	link->sent_at = now;
}

// a session from nothing: nothing in flight either way
static void start( lucid_link* link, const lucid_hello* peer ) {
	link->peer = *peer;
	link->ready = 1;
	link->tx_base = link->tx_next = 0;
	link->rx_expected = 0;
	link->duplicates = 0;
	link->recovering = 0;
	link->ack_due = 0;
	link->window = link->self.window < peer->window ? link->self.window : peer->window;
	if ( link->window > LUCID_MAX_WINDOW ) link->window = LUCID_MAX_WINDOW;
	if ( link->window == 0 ) link->window = 1;
	link->max_payload = link->self.max_payload < peer->max_payload ? link->self.max_payload : peer->max_payload;
	if ( link->max_payload > LUCID_MAX_PAYLOAD ) link->max_payload = LUCID_MAX_PAYLOAD;
	if ( link->callbacks.session ) link->callbacks.session( link->callbacks.user, peer );
}

static void onHello( lucid_link* link, uint8_t flags, const uint8_t* p, size_t size, uint32_t now ) {
	if ( size < 14 ) { ++link->errors; return; }
	lucid_hello peer;
	memset( &peer, 0, sizeof( peer ) );
	peer.version = get16( p );
	peer.max_payload = get16( p + 2 );
	peer.window = p[4];
	peer.role = p[5];
	peer.session = get32( p + 6 );
	peer.capabilities = get32( p + 10 );
	size_t name = size - 14 < sizeof( peer.name ) - 1 ? size - 14 : sizeof( peer.name ) - 1;
	memcpy( peer.name, p + 14, name );
	// (its own, come back: a line that echoes, as a pty does with no one on it)
	if ( peer.role == link->self.role && peer.session == link->self.session ) return;
	// (another session than the one known, or none yet: from nothing; the same one again: a HELLO sent twice)
	if ( !link->ready || peer.session != link->peer.session ) start( link, &peer );
	if ( !( flags & LUCID_REPLY ) ) sendHello( link, LUCID_REPLY, now );
}

// (within what was sent: it moves the window; the same again in an ack of its own, with frames out: the peer has a gap, one was lost. The ack
// a DATA frame carries is not counted: a peer sending while ours are on their way repeats it. But data from a peer that still has not got
// what went out half a timeout ago: it is listening now, it may not be later (a stub reads its port only while a program calls it), so
// it is sent again now)
static void onAck( lucid_link* link, uint16_t ack, int pure, uint32_t now ) {
	if ( after16( ack, link->tx_base ) && !after16( ack, link->tx_next ) ) {
		link->tx_base = ack;
		link->duplicates = 0;
		link->sent_at = now; // (the rest are given their time again)
		if ( link->recovering && !after16( link->recover, ack ) ) link->recovering = 0;
	} else if ( pure && !link->recovering && ack == link->tx_base && link->tx_next != link->tx_base && ++link->duplicates >= DUPLICATES_RESEND ) {
		++link->fastResends;
		resendWindow( link, now );
	} else if ( !pure && ack == link->tx_base && link->tx_next != link->tx_base && reached( now, link->sent_at + link->rto / 2 ) ) {
		++link->fastResends;
		resendWindow( link, now );
	}
}

static void restartFrame( lucid_link* link ) {
	link->rx_size = 0;
	link->rx_length = 0;
	link->rx_left = link->rx_code = link->rx_started = link->rx_bad = 0;
	link->rx_crc = 0xFFFFFFFFu;
}

// a frame whose CRC was checked as it came
static void onFrame( lucid_link* link, const uint8_t* f, size_t size, uint32_t now ) {
	(void) size;
	const size_t length = get16( f + 8 );
	if ( f[0] != LUCID_VERSION ) { ++link->errors; return; }
	const uint8_t channel = f[1], kind = f[2], flags = f[3];
	const uint16_t seq = get16( f + 4 ), ack = get16( f + 6 );
	const uint8_t* data = f + LUCID_HEADER;
	if ( kind == LUCID_HELLO ) { onHello( link, flags, data, length, now ); return; }
	if ( !link->ready ) return;
	onAck( link, ack, kind == LUCID_ACK, now );
	if ( kind != LUCID_DATA ) return;
	// the next one: given up; one not wanted now is not acknowledged (it comes again after the sender's timeout); any other: the ack says
	// what is wanted
	if ( seq == link->rx_expected ) {
		if ( link->callbacks.receive( link->callbacks.user, channel, flags, data, length ) != 0 ) return;
		++link->rx_expected;
	}
	link->ack_due = 1;
}

void lucid_link_init( lucid_link* link, const lucid_callbacks* callbacks, const lucid_hello* self, uint32_t rto, uint32_t now ) {
	memset( link, 0, sizeof( *link ) );
	link->callbacks = *callbacks;
	link->self = *self;
	link->self.version = LUCID_VERSION;
	if ( link->self.max_payload == 0 || link->self.max_payload > LUCID_MAX_PAYLOAD ) link->self.max_payload = LUCID_MAX_PAYLOAD;
	if ( link->self.window == 0 || link->self.window > LUCID_MAX_WINDOW ) link->self.window = LUCID_MAX_WINDOW;
	link->rto = rto ? rto : 250;
	link->hello_at = now;
	(void) lucid_crc32( 0, NULL, 0 ); // (its table, before another thread can ask)
	restartFrame( link );
}

// a decoded byte: kept, and in the CRC while it is the header's or the payload's (the length is known once the header is)
static inline void putByte( lucid_link* link, uint8_t b ) {
	const size_t i = link->rx_size;
	if ( i >= LUCID_MAX_FRAME ) { link->rx_bad = 1; return; }
	link->rx_frame[i] = b;
	link->rx_size = i + 1;
	if ( i < LUCID_HEADER || i < (size_t) LUCID_HEADER + link->rx_length ) link->rx_crc = lucid_crc32_byte( link->rx_crc, b );
	if ( i == 9 ) {
		link->rx_length = get16( link->rx_frame + 8 );
		if ( link->rx_length > LUCID_MAX_PAYLOAD ) link->rx_bad = 1;
	}
}

static void endFrame( lucid_link* link, uint32_t now ) {
	if ( !link->rx_started ) return; // (nothing between two delimiters: the one before a frame)
	const size_t size = link->rx_size;
	const int whole = !link->rx_bad && link->rx_left == 0 && size >= LUCID_HEADER + LUCID_TRAILER && size == (size_t) LUCID_HEADER + link->rx_length + LUCID_TRAILER;
	if ( whole && get32( link->rx_frame + LUCID_HEADER + link->rx_length ) == ~link->rx_crc ) onFrame( link, link->rx_frame, size, now );
	else ++link->errors;
}

void lucid_link_input( lucid_link* link, const uint8_t* bytes, size_t size, uint32_t now ) {
	for ( size_t i = 0; i < size; ++i ) {
		const uint8_t b = bytes[i];
		if ( b == 0 ) {
			endFrame( link, now );
			restartFrame( link );
			continue;
		}
		if ( link->rx_bad ) continue;
		// COBS as it comes: a code (and the zero the last one stood for), or a byte of its run
		if ( link->rx_left == 0 ) {
			if ( link->rx_started && link->rx_code != 0xFF ) putByte( link, 0 );
			link->rx_code = b;
			link->rx_left = (uint8_t) ( b - 1 );
			link->rx_started = 1;
		} else {
			putByte( link, b );
			--link->rx_left;
		}
	}
	if ( link->ack_due ) emit( link, LUCID_CHANNEL_CONTROL, LUCID_ACK, 0, 0, NULL, 0, now );
}

void lucid_link_poll( lucid_link* link, uint32_t now ) {
	if ( !link->ready ) {
		if ( reached( now, link->hello_at ) ) {
			sendHello( link, 0, now );
			link->hello_at = now + HELLO_EVERY;
		}
		return;
	}
	if ( link->tx_next != link->tx_base && reached( now, link->sent_at + link->rto ) ) {
		++link->timeouts;
		resendWindow( link, now );
	}
	if ( link->ack_due ) emit( link, LUCID_CHANNEL_CONTROL, LUCID_ACK, 0, 0, NULL, 0, now );
}

int lucid_link_send( lucid_link* link, uint8_t channel, uint8_t flags, const void* data, size_t size, uint32_t now ) {
	if ( !link->ready || size > link->max_payload || lucid_link_space( link ) == 0 ) return -1;
	const uint16_t seq = link->tx_next++;
	const size_t i = seq % LUCID_MAX_WINDOW;
	link->slots[i].channel = channel;
	link->slots[i].flags = flags & LUCID_END;
	link->slots[i].size = (uint16_t) size;
	if ( size ) memcpy( link->slots[i].data, data, size );
	// (the first of a window starts its timer; the others go with it)
	if ( (uint16_t) ( link->tx_next - link->tx_base ) == 1 ) link->sent_at = now;
	sendSlot( link, seq, now );
	return 0;
}
