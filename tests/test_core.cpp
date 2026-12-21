// the link's core: COBS and CRC32 against known values, and two links over simulated pipes that drop, corrupt, duplicate, delay and split what
// they carry, sending both ways on several channels, a receiver that sometimes refuses, and an end that starts again in the middle
#include <lucid/core.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK( x ) do { if ( !( x ) ) { std::printf( "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x ); ++failures; } } while ( 0 )

static void testCrc() {
	CHECK( lucid_crc32( 0, "123456789", 9 ) == 0xCBF43926u );
	CHECK( lucid_crc32( 0, "", 0 ) == 0u );
	// (continued over pieces: the same)
	CHECK( lucid_crc32( lucid_crc32( 0, "1234", 4 ), "56789", 5 ) == 0xCBF43926u );
}

static void roundTrip( const std::vector<uint8_t>& in ) {
	std::vector<uint8_t> encoded( in.size() + in.size() / 254 + 2 ), decoded( in.size() + 1 );
	const size_t n = lucid_cobs_encode( in.data(), in.size(), encoded.data() );
	CHECK( n <= in.size() + in.size() / 254 + 1 );
	for ( size_t i = 0; i < n; ++i ) CHECK( encoded[i] != 0 );
	const long m = lucid_cobs_decode( encoded.data(), n, decoded.data() );
	CHECK( m == (long) in.size() );
	CHECK( m >= 0 && std::memcmp( decoded.data(), in.data(), in.size() ) == 0 );
}

static void testCobs() {
	// the cases of the COBS paper and its runs of 254
	roundTrip( {} );
	roundTrip( { 0 } );
	roundTrip( { 0, 0 } );
	roundTrip( { 0x11, 0x22, 0x00, 0x33 } );
	roundTrip( { 0x11, 0x00, 0x00, 0x00 } );
	for ( size_t size : { 253, 254, 255, 508, 509, 1100 } ) {
		std::vector<uint8_t> v( size );
		for ( size_t i = 0; i < size; ++i ) v[i] = (uint8_t) ( i % 255 + 1 );
		roundTrip( v );
		v[size / 2] = 0;
		roundTrip( v );
	}
	std::mt19937 random( 7 );
	for ( int i = 0; i < 2000; ++i ) {
		std::vector<uint8_t> v( random() % 1200 );
		for ( auto& b : v ) b = random() % 4 == 0 ? 0 : (uint8_t) random();
		roundTrip( v );
	}
	// what no encoding makes
	uint8_t out[16];
	const uint8_t zero[] = { 0x02, 0x00 }, short_[] = { 0x05, 0x11 };
	CHECK( lucid_cobs_decode( zero, sizeof( zero ), out ) < 0 );
	CHECK( lucid_cobs_decode( short_, sizeof( short_ ), out ) < 0 );
	const uint8_t known[] = { 0x03, 0x11, 0x22, 0x02, 0x33 };
	CHECK( lucid_cobs_decode( known, sizeof( known ), out ) == 4 && out[0] == 0x11 && out[1] == 0x22 && out[2] == 0 && out[3] == 0x33 );
}

// one direction of a simulated transport: bytes written arrive later, in pieces, some frames lost, damaged or twice
struct Pipe {
	struct Chunk { uint32_t at; std::vector<uint8_t> bytes; };
	std::deque<Chunk> queue;
	std::mt19937* random;
	double drop = 0, corrupt = 0, duplicate = 0;
	uint32_t delay = 1, jitter = 0;
	uint32_t* clock;
	bool cut = false;

	void write( const uint8_t* bytes, size_t size ) {
		if ( cut ) return;
		std::uniform_real_distribution<double> u( 0, 1 );
		if ( u( *random ) < drop ) return;
		std::vector<uint8_t> v( bytes, bytes + size );
		if ( u( *random ) < corrupt && size > 2 ) v[1 + ( *random )() % ( size - 2 )] ^= (uint8_t) ( 1 << ( ( *random )() % 8 ) );
		// (in order: a byte stream does not reorder, a late one waits for those before it)
		uint32_t at = *clock + delay + ( jitter ? ( *random )() % jitter : 0 );
		if ( !queue.empty() && queue.back().at > at ) at = queue.back().at;
		queue.push_back( { at, v } );
		if ( u( *random ) < duplicate ) queue.push_back( { at, v } );
	}
	// what has arrived, given in pieces of any size
	void deliver( lucid_link* to ) {
		while ( !queue.empty() && queue.front().at <= *clock ) {
			auto& b = queue.front().bytes;
			size_t at = 0;
			while ( at < b.size() ) {
				const size_t n = 1 + ( *random )() % ( b.size() - at );
				lucid_link_input( to, b.data() + at, n, *clock );
				at += n;
			}
			queue.pop_front();
		}
	}
};

// an end: what it sends (per channel, in order) and what it was given
struct End {
	lucid_link link;
	Pipe* out = nullptr;
	std::mt19937* random;
	double refuse = 0;
	std::vector<std::string> received[4];
	std::string partial[4];
	int sessions = 0;
	lucid_hello peer{};

	static void onWrite( void* user, const uint8_t* bytes, size_t size ) { ( (End*) user )->out->write( bytes, size ); }
	static int onReceive( void* user, uint8_t channel, uint8_t flags, const uint8_t* data, size_t size ) {
		auto* e = (End*) user;
		if ( std::uniform_real_distribution<double>( 0, 1 )( *e->random ) < e->refuse ) return 1;
		if ( channel >= 4 ) return 0;
		e->partial[channel].append( (const char*) data, size );
		if ( flags & LUCID_END ) { e->received[channel].push_back( e->partial[channel] ); e->partial[channel].clear(); }
		return 0;
	}
	static void onSession( void* user, const lucid_hello* peer ) {
		auto* e = (End*) user;
		++e->sessions;
		e->peer = *peer;
		for ( auto& p : e->partial ) p.clear(); // (a message cut by the restart is gone)
	}
	void start( uint8_t role, uint32_t session, const char* name, uint8_t window, uint16_t payload, uint32_t now ) {
		lucid_callbacks c{ this, onWrite, onReceive, onSession };
		lucid_hello self{};
		self.role = role;
		self.session = session;
		self.window = window;
		self.max_payload = payload;
		std::snprintf( self.name, sizeof( self.name ), "%s", name );
		lucid_link_init( &link, &c, &self, 40, now );
	}
};

// messages queued on an end, sent a piece at a time as the window has room
struct Sender {
	struct Message { uint8_t channel; std::string text; size_t at = 0; };
	std::deque<Message> queue;
	std::vector<std::string> sent[4];
	void push( uint8_t channel, std::string text ) { sent[channel].push_back( text ); queue.push_back( { channel, std::move( text ) } ); }
	void pump( lucid_link* link, uint32_t now ) {
		while ( !queue.empty() && lucid_link_space( link ) ) {
			auto& m = queue.front();
			const size_t n = std::min<size_t>( lucid_link_payload( link ), m.text.size() - m.at );
			const bool last = m.at + n == m.text.size();
			if ( lucid_link_send( link, m.channel, last ? LUCID_END : 0, m.text.data() + m.at, n, now ) != 0 ) break;
			m.at += n;
			if ( last ) queue.pop_front();
		}
	}
};

static std::string randomText( std::mt19937& random ) {
	const size_t size = random() % 4 == 0 ? random() % 5000 : random() % 200;
	std::string s( size, '\0' );
	for ( auto& c : s ) c = (char) ( random() % 3 == 0 ? 0 : random() );
	return s;
}

// both ends send `count` messages each over pipes with these faults; everything arrives once, in order, per channel
static void exchange( double drop, double corrupt, double duplicate, uint32_t jitter, double refuse, int count, unsigned seed ) {
	std::mt19937 random( seed );
	uint32_t clock = 1000;
	Pipe ab, ba;
	for ( Pipe* p : { &ab, &ba } ) { p->random = &random; p->clock = &clock; p->drop = drop; p->corrupt = corrupt; p->duplicate = duplicate; p->jitter = jitter; }
	End a, b;
	a.out = &ab; b.out = &ba;
	a.random = b.random = &random;
	a.refuse = b.refuse = refuse;
	a.start( LUCID_ROLE_HOST, 0xA1, "host", 8, 1024, clock );
	b.start( LUCID_ROLE_PROGRAM, 0xB1, "program", 4, 512, clock );
	Sender sa, sb;
	for ( int i = 0; i < count; ++i ) { sa.push( random() % 4, randomText( random ) ); sb.push( random() % 4, randomText( random ) ); }
	for ( int step = 0; step < 400000; ++step ) {
		++clock;
		ab.deliver( &b.link ); ba.deliver( &a.link );
		lucid_link_poll( &a.link, clock ); lucid_link_poll( &b.link, clock );
		sa.pump( &a.link, clock ); sb.pump( &b.link, clock );
		if ( sa.queue.empty() && sb.queue.empty() && lucid_link_idle( &a.link ) && lucid_link_idle( &b.link ) && ab.queue.empty() && ba.queue.empty() ) break;
	}
	CHECK( a.sessions == 1 && b.sessions == 1 );
	CHECK( a.peer.role == LUCID_ROLE_PROGRAM && std::string( a.peer.name ) == "program" && b.peer.session == 0xA1 );
	CHECK( lucid_link_payload( &a.link ) == 512 && lucid_link_payload( &b.link ) == 512 );
	for ( int c = 0; c < 4; ++c ) {
		CHECK( b.received[c] == sa.sent[c] );
		CHECK( a.received[c] == sb.sent[c] );
	}
	if ( drop == 0 && corrupt == 0 ) CHECK( a.link.errors == 0 && b.link.errors == 0 );
	std::printf( "  drop %.2f corrupt %.2f dup %.2f jitter %u refuse %.2f: done by %u ms, errors %u/%u\n", drop, corrupt, duplicate, jitter, refuse,
		clock - 1000, a.link.errors, b.link.errors );
}

// the program starts again in the middle: the host is told, and what is sent after arrives from the start
static void testRestart() {
	std::mt19937 random( 11 );
	uint32_t clock = 1000;
	Pipe ab, ba;
	for ( Pipe* p : { &ab, &ba } ) { p->random = &random; p->clock = &clock; }
	End a, b;
	a.out = &ab; b.out = &ba;
	a.random = b.random = &random;
	a.start( LUCID_ROLE_HOST, 0xA1, "host", 8, 1024, clock );
	b.start( LUCID_ROLE_PROGRAM, 0xB1, "program", 8, 1024, clock );
	Sender sa, sb;
	for ( int i = 0; i < 20; ++i ) sa.push( 1, std::string( 3000, 'x' ) );
	for ( int step = 0; step < 30; ++step ) {
		++clock;
		ab.deliver( &b.link ); ba.deliver( &a.link );
		lucid_link_poll( &a.link, clock ); lucid_link_poll( &b.link, clock );
		sa.pump( &a.link, clock );
	}
	CHECK( lucid_link_ready( &a.link ) && lucid_link_ready( &b.link ) );
	// (it reboots: what was on the wire is gone, and it says HELLO as another session)
	ab.queue.clear(); ba.queue.clear();
	b = End{};
	b.out = &ba; b.random = &random;
	b.start( LUCID_ROLE_PROGRAM, 0xB2, "program", 8, 1024, clock );
	sa = Sender{};
	sa.push( 2, "after" );
	sb.push( 2, "hello again" );
	for ( int step = 0; step < 20000; ++step ) {
		++clock;
		ab.deliver( &b.link ); ba.deliver( &a.link );
		lucid_link_poll( &a.link, clock ); lucid_link_poll( &b.link, clock );
		if ( lucid_link_ready( &a.link ) && a.peer.session == 0xB2 ) sa.pump( &a.link, clock );
		sb.pump( &b.link, clock );
		if ( sa.queue.empty() && sb.queue.empty() && lucid_link_idle( &a.link ) && lucid_link_idle( &b.link ) && ab.queue.empty() && ba.queue.empty() ) break;
	}
	CHECK( a.sessions == 2 && a.peer.session == 0xB2 );
	CHECK( b.received[2] == std::vector<std::string>{ "after" } );
	CHECK( a.received[2] == std::vector<std::string>{ "hello again" } );
}

// a HELLO repeated during the handshake does not start the session again (what was sent since would be given twice)
static void testHelloTwice() {
	std::mt19937 random( 3 );
	uint32_t clock = 1000;
	Pipe ab, ba;
	for ( Pipe* p : { &ab, &ba } ) { p->random = &random; p->clock = &clock; p->delay = 300; } // (longer than HELLO's repeat)
	End a, b;
	a.out = &ab; b.out = &ba;
	a.random = b.random = &random;
	a.start( LUCID_ROLE_HOST, 0xA1, "host", 8, 1024, clock );
	b.start( LUCID_ROLE_PROGRAM, 0xB1, "program", 8, 1024, clock );
	Sender sa, sb;
	for ( int i = 0; i < 30; ++i ) sb.push( 1, "line " + std::to_string( i ) );
	for ( int step = 0; step < 20000; ++step ) {
		++clock;
		ab.deliver( &b.link ); ba.deliver( &a.link );
		lucid_link_poll( &a.link, clock ); lucid_link_poll( &b.link, clock );
		sb.pump( &b.link, clock );
		if ( sb.queue.empty() && lucid_link_idle( &b.link ) && ab.queue.empty() && ba.queue.empty() ) break;
	}
	CHECK( a.sessions == 1 && b.sessions == 1 );
	CHECK( a.received[1] == sb.sent[1] );
}

// an end on a line that echoes (a pty with no one on it): its own HELLOs come back, and are not a peer
static void testEcho() {
	std::mt19937 random( 4 );
	uint32_t clock = 1000;
	Pipe loop;
	loop.random = &random;
	loop.clock = &clock;
	End a;
	a.out = &loop;
	a.random = &random;
	a.start( LUCID_ROLE_STUB, 0xC1, "stub", 4, 1024, clock );
	for ( int step = 0; step < 3000; ++step ) {
		++clock;
		loop.deliver( &a.link );
		lucid_link_poll( &a.link, clock );
	}
	CHECK( a.sessions == 0 && !lucid_link_ready( &a.link ) );
}

int main() {
	testCrc();
	testCobs();
	std::printf( "exchanges:\n" );
	exchange( 0, 0, 0, 0, 0, 200, 1 );
	exchange( 0.05, 0, 0, 0, 0, 200, 2 );
	exchange( 0, 0.05, 0, 0, 0, 200, 3 );
	exchange( 0, 0, 0.05, 0, 0, 200, 4 );
	exchange( 0, 0, 0, 30, 0, 200, 5 );
	exchange( 0, 0, 0, 0, 0.2, 200, 6 );
	exchange( 0.1, 0.1, 0.1, 20, 0.1, 300, 7 );
	testRestart();
	testHelloTwice();
	testEcho();
	std::printf( failures ? "%d FAILED\n" : "all passed\n", failures );
	return failures ? 1 : 0;
}
